#include "PatternSender.h"

#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>

#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <ctime>

namespace mikantap
{
namespace
{
constexpr int k_wantedBuffers= 4;
constexpr int k_minBuffers= 2;
constexpr int k_maxBuffers= 8;

struct PoolBuffer
{
	pw_buffer* buffer= nullptr;
	void* memory= nullptr;
	size_t size= 0;
	int fd= -1;
};

// One node. Its events run on the loop thread, and everything else touches it
// with the loop's lock held.
struct NodeStream
{
	PatternNode node;
	pw_stream* stream= nullptr;
	spa_hook hook= {};
	pw_stream_events events= {};
	bool isFormatReady= false;
	bool isStreaming= false;
	std::vector<PoolBuffer> pool;
	// Buffers the receiver has handed back, which can be written again
	std::vector<pw_buffer*> freeBuffers;

	static void onStateChanged(void* userData, pw_stream_state, pw_stream_state newState, const char*)
	{
		static_cast<NodeStream*>(userData)->isStreaming= newState == PW_STREAM_STATE_STREAMING;
	}

	static void onParamChanged(void* userData, uint32_t id, const spa_pod* param)
	{
		auto* self= static_cast<NodeStream*>(userData);

		if (id != SPA_PARAM_Format)
		{
			return;
		}

		self->isFormatReady= param != nullptr;

		if (param == nullptr)
		{
			return;
		}

		const int stride= self->node.width * 4;
		uint8_t podBuffer[1024];
		spa_pod_builder builder= SPA_POD_BUILDER_INIT(podBuffer, sizeof(podBuffer));
		const spa_pod* params[2];

		params[0]= static_cast<const spa_pod*>(spa_pod_builder_add_object(
			&builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
			SPA_POD_CHOICE_RANGE_Int(k_wantedBuffers, k_minBuffers, k_maxBuffers), SPA_PARAM_BUFFERS_blocks,
			SPA_POD_Int(1), SPA_PARAM_BUFFERS_size, SPA_POD_Int(stride * self->node.height), SPA_PARAM_BUFFERS_stride,
			SPA_POD_Int(stride), SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemFd)));
		// The header is where each buffer's frame index travels.
		params[1]= static_cast<const spa_pod*>(spa_pod_builder_add_object(
			&builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
			SPA_PARAM_META_size, SPA_POD_Int(int(sizeof(spa_meta_header)))));
		pw_stream_update_params(self->stream, params, 2);
	}

	static void onAddBuffer(void* userData, pw_buffer* buffer)
	{
		auto* self= static_cast<NodeStream*>(userData);
		PoolBuffer pooled;
		const size_t stride= size_t(self->node.width) * 4;

		pooled.buffer= buffer;
		pooled.size= stride * size_t(self->node.height);
		pooled.fd= memfd_create("mikantap-pattern", MFD_CLOEXEC);

		void* mapping= MAP_FAILED;

		if (pooled.fd >= 0 && ftruncate(pooled.fd, off_t(pooled.size)) == 0)
		{
			mapping= mmap(nullptr, pooled.size, PROT_READ | PROT_WRITE, MAP_SHARED, pooled.fd, 0);
		}

		if (mapping != MAP_FAILED)
		{
			spa_data* data= &buffer->buffer->datas[0];

			pooled.memory= mapping;
			data->type= SPA_DATA_MemFd;
			data->flags= SPA_DATA_FLAG_READWRITE;
			data->fd= pooled.fd;
			data->mapoffset= 0;
			data->maxsize= uint32_t(pooled.size);
			data->data= mapping;
			data->chunk->offset= 0;
			data->chunk->stride= int32_t(stride);
			data->chunk->size= uint32_t(pooled.size);
			data->chunk->flags= 0;
		}

		self->pool.push_back(pooled);
	}

	static void onRemoveBuffer(void* userData, pw_buffer* buffer)
	{
		auto* self= static_cast<NodeStream*>(userData);

		for (auto pooled= self->pool.begin(); pooled != self->pool.end(); ++pooled)
		{
			if (pooled->buffer == buffer)
			{
				release(*pooled);
				self->pool.erase(pooled);
				break;
			}
		}

		for (auto free= self->freeBuffers.begin(); free != self->freeBuffers.end(); ++free)
		{
			if (*free == buffer)
			{
				self->freeBuffers.erase(free);
				break;
			}
		}
	}

	static void release(PoolBuffer& pooled)
	{
		if (pooled.memory != nullptr)
		{
			munmap(pooled.memory, pooled.size);
		}

		if (pooled.fd >= 0)
		{
			close(pooled.fd);
		}
	}

	void* findMemory(pw_buffer* buffer) const
	{
		for (const PoolBuffer& pooled : pool)
		{
			if (pooled.buffer == buffer)
			{
				return pooled.memory;
			}
		}

		return nullptr;
	}
};

uint64_t getMonotonicNanoseconds()
{
	timespec now= {};

	clock_gettime(CLOCK_MONOTONIC, &now);
	return uint64_t(now.tv_sec) * 1000000000ull + uint64_t(now.tv_nsec);
}

class PatternSenderImpl final : public PatternSender
{
public:
	PatternSenderImpl() { pw_init(nullptr, nullptr); }

	~PatternSenderImpl() override
	{
		if (m_loop != nullptr)
		{
			pw_thread_loop_lock(m_loop);

			for (const std::unique_ptr<NodeStream>& node : m_nodes)
			{
				if (node->stream != nullptr)
				{
					spa_hook_remove(&node->hook);
					pw_stream_destroy(node->stream);
				}

				for (PoolBuffer& pooled : node->pool)
				{
					NodeStream::release(pooled);
				}
			}

			pw_thread_loop_unlock(m_loop);
			pw_thread_loop_stop(m_loop);

			if (m_core != nullptr)
			{
				pw_core_disconnect(m_core);
			}

			if (m_context != nullptr)
			{
				pw_context_destroy(m_context);
			}

			pw_thread_loop_destroy(m_loop);
		}

		pw_deinit();
	}

	bool open(const std::vector<PatternNode>& nodes, std::string& error)
	{
		m_loop= pw_thread_loop_new("mikantap-pattern", nullptr);
		m_context= m_loop != nullptr ? pw_context_new(pw_thread_loop_get_loop(m_loop), nullptr, 0) : nullptr;

		if (m_context == nullptr || pw_thread_loop_start(m_loop) < 0)
		{
			error= "the PipeWire loop could not be started";
			return false;
		}

		pw_thread_loop_lock(m_loop);
		m_core= pw_context_connect(m_context, nullptr, 0);

		const int connectError= errno;
		bool isOpen= m_core != nullptr;

		if (!isOpen)
		{
			error= std::string("the PipeWire daemon could not be reached: ") + std::strerror(connectError);
		}

		for (size_t index= 0; isOpen && index < nodes.size(); index++)
		{
			isOpen= openNode(nodes[index], error);
		}

		pw_thread_loop_unlock(m_loop);
		return isOpen;
	}

	int publish(const std::vector<const uint8_t*>& pixels, int64_t sequence) override
	{
		int taken= 0;

		pw_thread_loop_lock(m_loop);

		for (size_t index= 0; index < m_nodes.size() && index < pixels.size(); index++)
		{
			taken+= publishOn(*m_nodes[index], pixels[index], sequence) ? 1 : 0;
		}

		pw_thread_loop_unlock(m_loop);
		return taken;
	}

	int countStreaming() override
	{
		int count= 0;

		pw_thread_loop_lock(m_loop);

		for (const std::unique_ptr<NodeStream>& node : m_nodes)
		{
			count+= node->isFormatReady && node->isStreaming ? 1 : 0;
		}

		pw_thread_loop_unlock(m_loop);
		return count;
	}

private:
	// With the lock held
	bool openNode(const PatternNode& description, std::string& error)
	{
		auto node= std::make_unique<NodeStream>();

		node->node= description;

		// The role a client's render targets go out under
		pw_properties* properties= pw_properties_new(
			PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Source", PW_KEY_NODE_NAME, description.name.c_str(),
			PW_KEY_NODE_DESCRIPTION, description.name.c_str(), PW_KEY_MEDIA_ROLE, "Game", nullptr);

		node->stream= pw_stream_new(m_core, description.name.c_str(), properties);

		if (node->stream == nullptr)
		{
			error= "the node " + description.name + " could not be made";
			return false;
		}

		node->events.version= PW_VERSION_STREAM_EVENTS;
		node->events.state_changed= NodeStream::onStateChanged;
		node->events.param_changed= NodeStream::onParamChanged;
		node->events.add_buffer= NodeStream::onAddBuffer;
		node->events.remove_buffer= NodeStream::onRemoveBuffer;
		pw_stream_add_listener(node->stream, &node->hook, &node->events, node.get());

		uint8_t podBuffer[1024];
		spa_pod_builder builder= SPA_POD_BUILDER_INIT(podBuffer, sizeof(podBuffer));
		const spa_rectangle size= {uint32_t(description.width), uint32_t(description.height)};
		// A rate of zero is a stream with no fixed rate: a buffer goes out
		// when there is one.
		const spa_fraction frameRate= {0, 1};
		const spa_pod* params[1];

		params[0]= static_cast<const spa_pod*>(spa_pod_builder_add_object(
			&builder, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
			SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
			SPA_FORMAT_VIDEO_format, SPA_POD_Id(description.isBgra ? SPA_VIDEO_FORMAT_BGRA : SPA_VIDEO_FORMAT_RGBA),
			SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size), SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&frameRate)));

		// The stream drives its own cycle, one for each buffer sent, and makes
		// its own buffers.
		const auto flags= pw_stream_flags(PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_ALLOC_BUFFERS);

		if (pw_stream_connect(node->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, flags, params, 1) < 0)
		{
			error= "the node " + description.name + " could not be connected";
			m_nodes.push_back(std::move(node));
			return false;
		}

		m_nodes.push_back(std::move(node));
		return true;
	}

	// With the lock held
	bool publishOn(NodeStream& node, const uint8_t* pixels, int64_t sequence)
	{
		if (!node.isFormatReady || !node.isStreaming)
		{
			return false;
		}

		pw_buffer* returned= nullptr;

		while ((returned= pw_stream_dequeue_buffer(node.stream)) != nullptr)
		{
			if (node.findMemory(returned) != nullptr)
			{
				node.freeBuffers.push_back(returned);
			}
		}

		// A receiver gets one buffer back to the sender in each cycle, and a
		// cycle runs only when a buffer is sent. One that carries no buffer
		// brings back what a receiver returned in a burst.
		if (node.freeBuffers.size() < 2 && pw_stream_is_driving(node.stream))
		{
			pw_stream_trigger_process(node.stream);
		}

		if (node.freeBuffers.empty())
		{
			return false;
		}

		pw_buffer* buffer= node.freeBuffers.front();
		auto* memory= static_cast<uint8_t*>(node.findMemory(buffer));
		const size_t pixelCount= size_t(node.node.width) * size_t(node.node.height);

		node.freeBuffers.erase(node.freeBuffers.begin());

		if (node.node.isBgra)
		{
			for (size_t index= 0; index < pixelCount; index++)
			{
				memory[index * 4]= pixels[index * 4 + 2];
				memory[index * 4 + 1]= pixels[index * 4 + 1];
				memory[index * 4 + 2]= pixels[index * 4];
				memory[index * 4 + 3]= pixels[index * 4 + 3];
			}
		}
		else
		{
			std::memcpy(memory, pixels, pixelCount * 4);
		}

		spa_data* data= &buffer->buffer->datas[0];

		data->chunk->offset= 0;
		data->chunk->stride= node.node.width * 4;
		data->chunk->size= uint32_t(pixelCount * 4);
		data->chunk->flags= 0;

		auto* header= static_cast<spa_meta_header*>(
			spa_buffer_find_meta_data(buffer->buffer, SPA_META_Header, sizeof(spa_meta_header)));

		if (header != nullptr)
		{
			header->seq= uint64_t(sequence);
			header->pts= int64_t(getMonotonicNanoseconds());
			header->flags= 0;
			header->dts_offset= 0;
		}

		pw_stream_queue_buffer(node.stream, buffer);

		if (pw_stream_is_driving(node.stream))
		{
			pw_stream_trigger_process(node.stream);
		}

		return true;
	}

	pw_thread_loop* m_loop= nullptr;
	pw_context* m_context= nullptr;
	pw_core* m_core= nullptr;
	std::vector<std::unique_ptr<NodeStream>> m_nodes;
};
} // namespace

std::unique_ptr<PatternSender> PatternSender::create(const std::vector<PatternNode>& nodes, std::string& error)
{
	auto sender= std::make_unique<PatternSenderImpl>();

	if (!sender->open(nodes, error))
	{
		return nullptr;
	}

	return sender;
}
} // namespace mikantap
