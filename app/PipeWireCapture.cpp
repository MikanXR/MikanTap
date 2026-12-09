#include "PipeWireCapture.h"

#include "Clock.h"
#include "GlCommon.h"
#include "GpuAtlas.h"
#include "Profiler.h"
#include "TapVideo.h"

#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>

#include <sys/mman.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <utility>

// Three threads touch a capture. PipeWire's realtime thread takes each buffer
// as it arrives and hands it over through a queue. PipeWire's loop thread
// agrees the format, keeps track of the sender's buffers, and watches for the
// node. The owner's thread, holding the loop's lock, copies a held buffer out
// and gives the buffers back to the sender. Only the owner's thread touches
// OpenGL: a texture the loop thread has no more use for is left for the owner's
// thread to delete.
//
// The receiver in the MikanXR editor, which this follows, works the same way.

namespace mikantap::app
{
namespace
{
// More than a sender's pool holds, so the realtime thread always has room
constexpr size_t k_handoverCapacity= 64;
// Buffers kept from the sender while their frames wait to be read. A sender's
// pool can be as small as four, and it needs some to write into.
constexpr size_t k_maxHeldBuffers= 2;
// How long after the daemon could not be reached it is tried again
constexpr std::chrono::seconds k_reconnectInterval(2);
// The DRM names of the two byte orders: red first, and blue first
constexpr uint32_t k_drmAbgr8888= 0x34324241;
constexpr uint32_t k_drmArgb8888= 0x34325241;

// One loop thread and one connection to the PipeWire daemon, shared by every
// capture in the program and gone with the last of them
class PwConnection
{
public:
	static std::shared_ptr<PwConnection> acquire(std::string& error)
	{
		static std::mutex mutex;
		static std::weak_ptr<PwConnection> shared;
		std::lock_guard<std::mutex> lock(mutex);
		std::shared_ptr<PwConnection> connection= shared.lock();

		if (connection)
		{
			return connection;
		}

		connection= std::shared_ptr<PwConnection>(new PwConnection());

		if (!connection->open(error))
		{
			return nullptr;
		}

		shared= connection;
		return connection;
	}

	~PwConnection()
	{
		if (m_loop != nullptr)
		{
			if (m_isLoopStarted)
			{
				// Joins the loop thread, so no callback is running afterwards
				pw_thread_loop_stop(m_loop);
			}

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

	pw_thread_loop* getLoop() const { return m_loop; }
	pw_core* getCore() const { return m_core; }

private:
	PwConnection() { pw_init(nullptr, nullptr); }

	bool open(std::string& error)
	{
		m_loop= pw_thread_loop_new("mikantap-pipewire", nullptr);

		if (m_loop == nullptr)
		{
			error= "the PipeWire loop could not be made";
			return false;
		}

		m_context= pw_context_new(pw_thread_loop_get_loop(m_loop), nullptr, 0);

		if (m_context == nullptr || pw_thread_loop_start(m_loop) < 0)
		{
			error= "the PipeWire loop could not be started";
			return false;
		}

		m_isLoopStarted= true;

		pw_thread_loop_lock(m_loop);
		m_core= pw_context_connect(m_context, nullptr, 0);

		const int connectError= errno;

		pw_thread_loop_unlock(m_loop);

		if (m_core == nullptr)
		{
			error= std::string("the PipeWire daemon could not be reached: ") + std::strerror(connectError);
			return false;
		}

		return true;
	}

	pw_thread_loop* m_loop= nullptr;
	pw_context* m_context= nullptr;
	pw_core* m_core= nullptr;
	bool m_isLoopStarted= false;
};

// Holds the loop's lock, which keeps its thread out of what the holder touches
class PwLock
{
public:
	explicit PwLock(const PwConnection& connection)
		: m_loop(connection.getLoop())
	{
		pw_thread_loop_lock(m_loop);
	}

	~PwLock() { pw_thread_loop_unlock(m_loop); }

	PwLock(const PwLock&)= delete;
	PwLock& operator=(const PwLock&)= delete;

private:
	pw_thread_loop* m_loop;
};

struct ArrivedBuffer
{
	pw_buffer* buffer= nullptr;
	int64_t sequence= -1;
	int64_t arrivalMicros= 0;
};

// From one thread to one other, with no lock: the realtime thread may not wait
class HandoverQueue
{
public:
	bool push(const ArrivedBuffer& item)
	{
		const size_t tail= m_tail.load(std::memory_order_relaxed);
		const size_t next= (tail + 1) % k_handoverCapacity;

		if (next == m_head.load(std::memory_order_acquire))
		{
			return false;
		}

		m_items[tail]= item;
		m_tail.store(next, std::memory_order_release);
		return true;
	}

	bool pop(ArrivedBuffer& outItem)
	{
		const size_t head= m_head.load(std::memory_order_relaxed);

		if (head == m_tail.load(std::memory_order_acquire))
		{
			return false;
		}

		outItem= m_items[head];
		m_head.store((head + 1) % k_handoverCapacity, std::memory_order_release);
		return true;
	}

private:
	std::array<ArrivedBuffer, k_handoverCapacity> m_items;
	std::atomic<size_t> m_head{0};
	std::atomic<size_t> m_tail{0};
};

// A DMA-BUF of the sender's as a texture, and the framebuffer it is read through
struct SharedTexture
{
	EGLImage image= EGL_NO_IMAGE;
	GLuint texture= 0;
	GLuint framebuffer= 0;
};

// A buffer of the sender's pool, mapped where it is the capture's to map
struct PoolBuffer
{
	void* mappedMemory= nullptr;
	size_t mappedSize= 0;
	SharedTexture shared;
};

// The layouts of a format's memory this card makes a plain texture of
std::vector<uint64_t> listModifiers(EGLDisplay display, uint32_t drmFormat)
{
	const auto queryModifiers=
		reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(eglGetProcAddress("eglQueryDmaBufModifiersEXT"));
	const char* extensions= eglQueryString(display, EGL_EXTENSIONS);
	std::vector<uint64_t> modifiers;
	EGLint count= 0;

	if (queryModifiers == nullptr || extensions == nullptr
		|| std::strstr(extensions, "EGL_EXT_image_dma_buf_import_modifiers") == nullptr
		|| !queryModifiers(display, EGLint(drmFormat), 0, nullptr, nullptr, &count) || count <= 0)
	{
		eglGetError();
		return modifiers;
	}

	std::vector<EGLuint64KHR> listed(size_t(count), 0);
	std::vector<EGLBoolean> isExternalOnly(size_t(count), EGL_FALSE);

	queryModifiers(display, EGLint(drmFormat), count, listed.data(), isExternalOnly.data(), &count);

	for (EGLint index= 0; index < count; index++)
	{
		// An external only layout makes no texture a framebuffer reads.
		if (!isExternalOnly[size_t(index)])
		{
			modifiers.push_back(uint64_t(listed[size_t(index)]));
		}
	}

	return modifiers;
}

struct RegistryPort
{
	uint32_t portId= SPA_ID_INVALID;
	uint32_t nodeId= SPA_ID_INVALID;
	bool isOutput= false;
};

// A node that publishes video: a camera, or a program's stream
bool isVideoSource(const spa_dict* properties)
{
	const char* mediaClass= spa_dict_lookup(properties, PW_KEY_MEDIA_CLASS);

	return mediaClass != nullptr
		   && (std::strcmp(mediaClass, "Video/Source") == 0 || std::strcmp(mediaClass, "Stream/Output/Video") == 0);
}

// What listSenders() gathers, on the loop thread
struct Listing
{
	pw_thread_loop* loop= nullptr;
	std::vector<std::string> names;
	int pendingSync= -1;
	bool isDone= false;

	static void onGlobal(void* userData, uint32_t, uint32_t, const char* type, uint32_t, const spa_dict* properties)
	{
		auto* listing= static_cast<Listing*>(userData);

		if (properties == nullptr || std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0 || !isVideoSource(properties))
		{
			return;
		}

		const char* name= spa_dict_lookup(properties, PW_KEY_NODE_NAME);

		if (name != nullptr)
		{
			listing->names.emplace_back(name);
		}
	}

	static void onDone(void* userData, uint32_t id, int sequence)
	{
		auto* listing= static_cast<Listing*>(userData);

		if (id == PW_ID_CORE && sequence == listing->pendingSync)
		{
			listing->isDone= true;
			pw_thread_loop_signal(listing->loop, false);
		}
	}
};
} // namespace

class PipeWireCapture::Impl
{
public:
	Impl(std::string nodeName, int maxWidth, std::function<void()> onArrival, GpuContext* gpu)
		: m_nodeName(std::move(nodeName))
		, m_maxWidth(maxWidth > 0 ? maxWidth : k_maxPictureWidth)
		, m_onArrival(std::move(onArrival))
		, m_gpu(gpu)
	{
		m_status.senderName= m_nodeName;
		connect();
	}

	~Impl()
	{
		disconnect();

		if (m_gpu != nullptr)
		{
			const GpuScope scope(*m_gpu);

			deleteRetired();
			glDeleteFramebuffers(1, &m_textureFramebuffer);
			glDeleteTextures(1, &m_texture.name);
		}
	}

	GpuTexture* getTexture() { return m_texture.name != 0 ? &m_texture : nullptr; }
	bool isSharedMemory() const { return m_isShared; }

	bool capture(std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight)
	{
		MIKANTAP_ZONE("capture");

		if (!ensureConnected())
		{
			return false;
		}

		PwLock lock(*m_connection);

		tryLink();
		takeArrivals();
		refreshStatus();

		if (m_held.empty())
		{
			return false;
		}

		return copyAndRelease(m_held.size() - 1, outPixels, outWidth, outHeight);
	}

	std::vector<HeldFrame> getHeldFrames()
	{
		std::vector<HeldFrame> frames;

		if (!ensureConnected())
		{
			return frames;
		}

		PwLock lock(*m_connection);

		tryLink();
		takeArrivals();
		refreshStatus();

		for (const ArrivedBuffer& held : m_held)
		{
			frames.push_back(HeldFrame{held.sequence, held.arrivalMicros});
		}

		return frames;
	}

	bool captureFrame(int64_t sequence, std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight)
	{
		MIKANTAP_ZONE("capture frame");

		if (!m_connection)
		{
			return false;
		}

		PwLock lock(*m_connection);

		takeArrivals();

		// The newest match: a sender that gives no index stamps every frame
		// alike, and the latest is the one it means.
		for (size_t index= m_held.size(); index > 0; index--)
		{
			if (m_held[index - 1].sequence == sequence)
			{
				return copyAndRelease(index - 1, outPixels, outWidth, outHeight);
			}
		}

		return false;
	}

	HeldFrame getLastFrame() const { return m_lastFrame; }

	CaptureStatus getStatus() const { return m_status; }

private:
	// -- On the owner's thread -----

	bool ensureConnected()
	{
		if (m_isRemakeNeeded)
		{
			ArrivedBuffer dropped;

			m_isRemakeNeeded= false;
			disconnect();
			m_senderNodeId= SPA_ID_INVALID;
			m_ports.clear();
			m_linkedOutputPortId= SPA_ID_INVALID;
			m_linkedInputPortId= SPA_ID_INVALID;
			m_isFormatReady= false;

			while (m_arrivals.pop(dropped))
			{
			}
		}

		if (m_connection)
		{
			return true;
		}

		const auto now= std::chrono::steady_clock::now();

		if (now < m_nextConnectTime)
		{
			return false;
		}

		return connect();
	}

	bool connect()
	{
		std::string error;

		m_connection= PwConnection::acquire(error);

		if (!m_connection)
		{
			m_status.state= CaptureState::failed;
			m_nextConnectTime= std::chrono::steady_clock::now() + k_reconnectInterval;
			return false;
		}

		if (!openStream())
		{
			{
				PwLock lock(*m_connection);
				destroyObjects();
			}

			m_connection.reset();
			m_status.state= CaptureState::failed;
			m_nextConnectTime= std::chrono::steady_clock::now() + k_reconnectInterval;
			return false;
		}

		return true;
	}

	bool openStream()
	{
		PwLock lock(*m_connection);
		const std::string ownName= m_nodeName + "_mikantap";
		pw_properties* properties= pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
													 PW_KEY_NODE_NAME, ownName.c_str(), nullptr);

		m_stream= pw_stream_new(m_connection->getCore(), ownName.c_str(), properties);

		if (m_stream == nullptr)
		{
			return false;
		}

		m_streamEvents= {};
		m_streamEvents.version= PW_VERSION_STREAM_EVENTS;
		m_streamEvents.state_changed= onStreamStateChanged;
		m_streamEvents.param_changed= onStreamParamChanged;
		m_streamEvents.add_buffer= onStreamAddBuffer;
		m_streamEvents.remove_buffer= onStreamRemoveBuffer;
		m_streamEvents.process= onStreamProcess;
		m_streamHook= {};
		pw_stream_add_listener(m_stream, &m_streamHook, &m_streamEvents, this);

		uint8_t podBuffer[4096];
		spa_pod_builder builder= SPA_POD_BUILDER_INIT(podBuffer, sizeof(podBuffer));
		const spa_pod* params[3];
		uint32_t paramCount= 0;

		// Memory of the graphics card first, in each byte order this card
		// makes a texture of. Plain memory comes last: what a sender on
		// another card, or one with no way to share its own, falls to.
		if (m_gpu != nullptr && !m_isOutOfReach)
		{
			const auto display= static_cast<EGLDisplay>(m_gpu->getDisplay());
			const std::pair<uint32_t, uint32_t> orders[2]= {{SPA_VIDEO_FORMAT_RGBA, k_drmAbgr8888},
															{SPA_VIDEO_FORMAT_BGRA, k_drmArgb8888}};

			for (const auto& order : orders)
			{
				const std::vector<uint64_t> modifiers= listModifiers(display, order.second);

				if (!modifiers.empty())
				{
					params[paramCount++]= buildSharedFormatParam(&builder, order.first, modifiers);
				}
			}
		}

		params[paramCount++]= buildFormatParam(&builder);

		// No autoconnect: a session manager links a video receiver nothing
		// claims to whatever the default video source is. With the realtime
		// flag the buffers are taken as they arrive.
		if (pw_stream_connect(m_stream, PW_DIRECTION_INPUT, PW_ID_ANY, PW_STREAM_FLAG_RT_PROCESS, params, paramCount)
			< 0)
		{
			return false;
		}

		m_registryEvents= {};
		m_registryEvents.version= PW_VERSION_REGISTRY_EVENTS;
		m_registryEvents.global= onRegistryGlobal;
		m_registryEvents.global_remove= onRegistryGlobalRemove;
		m_registryHook= {};
		m_registry= pw_core_get_registry(m_connection->getCore(), PW_VERSION_REGISTRY, 0);

		if (m_registry == nullptr)
		{
			return false;
		}

		pw_registry_add_listener(m_registry, &m_registryHook, &m_registryEvents, this);
		return true;
	}

	void disconnect()
	{
		if (!m_connection)
		{
			return;
		}

		{
			PwLock lock(*m_connection);
			destroyObjects();
		}

		// The stream is gone, so nothing else reaches the pool.
		for (auto& entry : m_pool)
		{
			unmap(entry.second);
			retire(entry.second);
		}

		m_pool.clear();
		m_connection.reset();
	}

	// With the lock held
	void destroyObjects()
	{
		if (m_link != nullptr)
		{
			pw_proxy_destroy(m_link);
			m_link= nullptr;
		}

		if (m_registry != nullptr)
		{
			spa_hook_remove(&m_registryHook);
			pw_proxy_destroy(reinterpret_cast<pw_proxy*>(m_registry));
			m_registry= nullptr;
		}

		if (m_stream != nullptr)
		{
			// With the listener gone no event reaches this object while the
			// stream comes down.
			spa_hook_remove(&m_streamHook);
			pw_stream_destroy(m_stream);
			m_stream= nullptr;
		}

		m_held.clear();
	}

	// With the lock held
	void refreshStatus()
	{
		m_status.width= m_isFormatReady ? int(m_width) : 0;
		m_status.height= m_isFormatReady ? int(m_height) : 0;
		m_status.textureFormat= m_isFormatReady ? int(m_spaFormat) : 0;

		if (m_senderNodeId == SPA_ID_INVALID)
		{
			m_status.state= CaptureState::noSender;
		}
		else if (!m_isFormatReady)
		{
			m_status.state= CaptureState::starting;
		}
		else if (m_spaFormat != SPA_VIDEO_FORMAT_RGBA && m_spaFormat != SPA_VIDEO_FORMAT_BGRA)
		{
			m_status.state= CaptureState::unsupportedFormat;
		}
		else if (int(m_width) > m_maxWidth)
		{
			m_status.state= CaptureState::tooWide;
		}
		else if (m_status.state != CaptureState::capturing)
		{
			m_status.state= CaptureState::starting;
		}
	}

	// With the lock held
	void takeArrivals()
	{
		ArrivedBuffer arrival;

		while (m_arrivals.pop(arrival))
		{
			// A buffer that left the pool while it sat in the queue
			if (m_stream == nullptr || m_pool.find(arrival.buffer) == m_pool.end())
			{
				continue;
			}

			m_held.push_back(arrival);
		}

		// The sender needs buffers to write into, so frames nobody read go
		// back oldest first.
		while (m_held.size() > k_maxHeldBuffers)
		{
			pw_stream_queue_buffer(m_stream, m_held.front().buffer);
			m_held.pop_front();
		}
	}

	// With the lock held. Copies the held frame at this place out, and gives
	// it and every older one back to the sender.
	bool copyAndRelease(size_t heldIndex, std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight)
	{
		const ArrivedBuffer chosen= m_held[heldIndex];
		const bool isReadable= m_status.state == CaptureState::starting || m_status.state == CaptureState::capturing;
		bool isCopied= false;

		if (isReadable && m_gpu != nullptr)
		{
			outPixels.clear();
			isCopied= copyToTexture(chosen.buffer);
		}
		else if (isReadable)
		{
			isCopied= copyOut(chosen.buffer, outPixels);
		}

		for (size_t index= 0; index <= heldIndex; index++)
		{
			pw_stream_queue_buffer(m_stream, m_held[index].buffer);
		}

		m_held.erase(m_held.begin(), m_held.begin() + ptrdiff_t(heldIndex) + 1);

		if (!isCopied)
		{
			return false;
		}

		outWidth= int(m_width);
		outHeight= int(m_height);
		m_lastFrame= HeldFrame{chosen.sequence, chosen.arrivalMicros};
		m_status.state= CaptureState::capturing;
		m_status.picturesCaptured++;
		return true;
	}

	// With the lock held
	bool copyOut(pw_buffer* buffer, std::vector<uint8_t>& outPixels) const
	{
		const auto pooled= m_pool.find(buffer);

		if (pooled == m_pool.end() || buffer->buffer->n_datas < 1)
		{
			return false;
		}

		const spa_data& data= buffer->buffer->datas[0];
		const auto* memory= static_cast<const uint8_t*>(data.data != nullptr ? data.data : pooled->second.mappedMemory);

		if (memory == nullptr || data.chunk == nullptr)
		{
			return false;
		}

		const size_t width= m_width;
		const size_t height= m_height;
		const size_t stride= data.chunk->stride > 0 ? size_t(data.chunk->stride) : width * 4;
		const size_t offset= data.chunk->offset;

		// A buffer smaller than the picture it is said to hold
		if (width == 0 || height == 0 || stride < width * 4
			|| offset + stride * (height - 1) + width * 4 > size_t(data.maxsize))
		{
			return false;
		}

		outPixels.resize(width * height * 4);

		for (size_t row= 0; row < height; row++)
		{
			const uint8_t* source= memory + offset + row * stride;
			uint8_t* destination= outPixels.data() + row * width * 4;

			if (m_spaFormat == SPA_VIDEO_FORMAT_BGRA)
			{
				for (size_t column= 0; column < width; column++)
				{
					uint32_t pixel;

					std::memcpy(&pixel, source + column * 4, 4);
					pixel= (pixel & 0xFF00FF00u) | ((pixel >> 16) & 0xFFu) | ((pixel & 0xFFu) << 16);
					std::memcpy(destination + column * 4, &pixel, 4);
				}
			}
			else
			{
				std::memcpy(destination, source, width * 4);
			}
		}

		return true;
	}

	// With the lock held, on the owner's thread. The held frame into
	// m_texture: a copy on the card from a DMA-BUF, a load from plain memory.
	bool copyToTexture(pw_buffer* buffer)
	{
		MIKANTAP_ZONE("copy to texture");

		const auto pooled= m_pool.find(buffer);

		if (pooled == m_pool.end() || buffer->buffer->n_datas < 1 || m_width == 0 || m_height == 0)
		{
			return false;
		}

		const spa_data& data= buffer->buffer->datas[0];

		if (data.chunk == nullptr)
		{
			return false;
		}

		const GpuScope scope(*m_gpu);

		deleteRetired();

		if (m_texture.name == 0 || m_texture.width != int(m_width) || m_texture.height != int(m_height))
		{
			glDeleteFramebuffers(1, &m_textureFramebuffer);
			glDeleteTextures(1, &m_texture.name);
			glGenTextures(1, &m_texture.name);
			glBindTexture(GL_TEXTURE_2D, m_texture.name);
			glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, GLsizei(m_width), GLsizei(m_height));
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glGenFramebuffers(1, &m_textureFramebuffer);
			glBindFramebuffer(GL_FRAMEBUFFER, m_textureFramebuffer);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_texture.name, 0);
			glBindFramebuffer(GL_FRAMEBUFFER, 0);
			m_texture.width= int(m_width);
			m_texture.height= int(m_height);
		}

		bool isCopied= false;

		if (data.type == SPA_DATA_DmaBuf)
		{
			SharedTexture& shared= pooled->second.shared;

			if (shared.framebuffer == 0 && !importShared(data, shared))
			{
				// Memory of a card this one cannot read. The stream is made
				// again asking for plain memory only, which any sender has.
				m_isOutOfReach= true;
				m_isRemakeNeeded= true;
			}
			else
			{
				glBindFramebuffer(GL_READ_FRAMEBUFFER, shared.framebuffer);
				glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_textureFramebuffer);
				glBlitFramebuffer(0, 0, GLint(m_width), GLint(m_height), 0, 0, GLint(m_width), GLint(m_height),
								  GL_COLOR_BUFFER_BIT, GL_NEAREST);
				glBindFramebuffer(GL_FRAMEBUFFER, 0);
				isCopied= true;
			}
		}
		else
		{
			const auto* memory=
				static_cast<const uint8_t*>(data.data != nullptr ? data.data : pooled->second.mappedMemory);
			const size_t width= m_width;
			const size_t height= m_height;
			const size_t stride= data.chunk->stride > 0 ? size_t(data.chunk->stride) : width * 4;
			const size_t offset= data.chunk->offset;

			if (memory != nullptr && stride >= width * 4 && stride % 4 == 0
				&& offset + stride * (height - 1) + width * 4 <= size_t(data.maxsize))
			{
				glBindTexture(GL_TEXTURE_2D, m_texture.name);
				glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
				glPixelStorei(GL_UNPACK_ROW_LENGTH, GLint(stride / 4));
				glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, GLsizei(width), GLsizei(height),
								m_spaFormat == SPA_VIDEO_FORMAT_BGRA ? GL_BGRA : GL_RGBA, GL_UNSIGNED_BYTE,
								memory + offset);
				glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
				isCopied= true;
			}
		}

		glBindTexture(GL_TEXTURE_2D, 0);

		// A driver that refused something says so here.
		while (glGetError() != GL_NO_ERROR)
		{
			isCopied= false;
		}

		return isCopied;
	}

	// With the context held. A texture of a DMA-BUF, and a framebuffer to read it through.
	bool importShared(const spa_data& data, SharedTexture& outShared) const
	{
		MIKANTAP_ZONE("import DMA-BUF");

		const auto display= static_cast<EGLDisplay>(m_gpu->getDisplay());
		const GlImageTargetTexture imageTargetTexture= getImageTargetTexture();

		if (imageTargetTexture == nullptr)
		{
			return false;
		}

		const EGLAttrib attributes[]= {EGL_WIDTH,
									   EGLAttrib(m_width),
									   EGL_HEIGHT,
									   EGLAttrib(m_height),
									   EGL_LINUX_DRM_FOURCC_EXT,
									   EGLAttrib(m_spaFormat == SPA_VIDEO_FORMAT_BGRA ? k_drmArgb8888 : k_drmAbgr8888),
									   EGL_DMA_BUF_PLANE0_FD_EXT,
									   EGLAttrib(data.fd),
									   EGL_DMA_BUF_PLANE0_OFFSET_EXT,
									   EGLAttrib(data.chunk->offset),
									   EGL_DMA_BUF_PLANE0_PITCH_EXT,
									   EGLAttrib(data.chunk->stride),
									   EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
									   EGLAttrib(m_modifier & 0xFFFFFFFFu),
									   EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
									   EGLAttrib(m_modifier >> 32),
									   EGL_NONE};
		SharedTexture shared;

		shared.image= eglCreateImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes);

		if (shared.image == EGL_NO_IMAGE)
		{
			eglGetError();
			return false;
		}

		while (glGetError() != GL_NO_ERROR)
		{
		}

		glGenTextures(1, &shared.texture);
		glBindTexture(GL_TEXTURE_2D, shared.texture);
		imageTargetTexture(GL_TEXTURE_2D, shared.image);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glBindTexture(GL_TEXTURE_2D, 0);
		glGenFramebuffers(1, &shared.framebuffer);
		glBindFramebuffer(GL_FRAMEBUFFER, shared.framebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, shared.texture, 0);

		const bool isComplete=
			glGetError() == GL_NO_ERROR && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;

		glBindFramebuffer(GL_FRAMEBUFFER, 0);

		if (!isComplete)
		{
			glDeleteFramebuffers(1, &shared.framebuffer);
			glDeleteTextures(1, &shared.texture);
			eglDestroyImage(display, shared.image);
			return false;
		}

		outShared= shared;
		return true;
	}

	// Sets a buffer's texture aside for the owner's thread to delete
	void retire(PoolBuffer& pooled)
	{
		if (pooled.shared.image != EGL_NO_IMAGE)
		{
			const std::lock_guard<std::mutex> lock(m_retiredMutex);

			m_retired.push_back(pooled.shared);
			pooled.shared= SharedTexture();
		}
	}

	// With the context held
	void deleteRetired()
	{
		std::vector<SharedTexture> retired;

		{
			const std::lock_guard<std::mutex> lock(m_retiredMutex);

			retired.swap(m_retired);
		}

		for (SharedTexture& shared : retired)
		{
			glDeleteFramebuffers(1, &shared.framebuffer);
			glDeleteTextures(1, &shared.texture);
			eglDestroyImage(static_cast<EGLDisplay>(m_gpu->getDisplay()), shared.image);
		}
	}

	static void unmap(PoolBuffer& pooled)
	{
		if (pooled.mappedMemory != nullptr)
		{
			munmap(pooled.mappedMemory, pooled.mappedSize);
			pooled.mappedMemory= nullptr;
		}
	}

	// One byte order as memory of the graphics card, in any of these layouts
	const spa_pod* buildSharedFormatParam(spa_pod_builder* builder, uint32_t spaFormat,
										  const std::vector<uint64_t>& modifiers) const
	{
		const spa_rectangle defaultSize= {1920, 1080};
		const spa_rectangle minSize= {1, 1};
		const spa_rectangle maxSize= {16384, 16384};
		const spa_fraction defaultRate= {0, 1};
		const spa_fraction minRate= {0, 1};
		const spa_fraction maxRate= {1000, 1};
		spa_pod_frame object;
		spa_pod_frame choice;

		spa_pod_builder_push_object(builder, &object, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
		spa_pod_builder_add(builder, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
							SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format, SPA_POD_Id(spaFormat), 0);
		// The sender picks one of the layouts and says which.
		spa_pod_builder_prop(builder, SPA_FORMAT_VIDEO_modifier,
							 SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
		spa_pod_builder_push_choice(builder, &choice, SPA_CHOICE_Enum, 0);
		// The first value of a choice is its default.
		spa_pod_builder_long(builder, int64_t(modifiers[0]));

		for (const uint64_t modifier : modifiers)
		{
			spa_pod_builder_long(builder, int64_t(modifier));
		}

		spa_pod_builder_pop(builder, &choice);
		spa_pod_builder_add(
			builder, SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&defaultSize, &minSize, &maxSize),
			SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&defaultRate, &minRate, &maxRate), 0);
		return static_cast<const spa_pod*>(spa_pod_builder_pop(builder, &object));
	}

	// Every 8-bit order this reads, and the one it does not, so that a sender
	// of that one is found and named for what it is
	const spa_pod* buildFormatParam(spa_pod_builder* builder) const
	{
		const spa_rectangle defaultSize= {1920, 1080};
		const spa_rectangle minSize= {1, 1};
		const spa_rectangle maxSize= {16384, 16384};
		const spa_fraction defaultRate= {0, 1};
		const spa_fraction minRate= {0, 1};
		const spa_fraction maxRate= {1000, 1};

		// Any size and any rate: both are the sender's to say.
		return static_cast<const spa_pod*>(spa_pod_builder_add_object(
			builder, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
			SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
			SPA_FORMAT_VIDEO_format,
			SPA_POD_CHOICE_ENUM_Id(4, SPA_VIDEO_FORMAT_RGBA, SPA_VIDEO_FORMAT_RGBA, SPA_VIDEO_FORMAT_BGRA,
								   SPA_VIDEO_FORMAT_RGBA_F16),
			SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&defaultSize, &minSize, &maxSize),
			SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&defaultRate, &minRate, &maxRate)));
	}

	// With the lock held. Links the sender's output port to this stream's
	// input port once both are known. The stream's own node id is known only
	// once the daemon has bound it, which no registry event says, so this is
	// tried at each capture too.
	void tryLink()
	{
		if (m_link != nullptr || m_stream == nullptr || m_senderNodeId == SPA_ID_INVALID)
		{
			return;
		}

		const uint32_t ownNodeId= pw_stream_get_node_id(m_stream);

		if (ownNodeId == SPA_ID_INVALID)
		{
			return;
		}

		uint32_t outputPortId= SPA_ID_INVALID;
		uint32_t inputPortId= SPA_ID_INVALID;

		for (const RegistryPort& port : m_ports)
		{
			if (port.nodeId == m_senderNodeId && port.isOutput)
			{
				outputPortId= port.portId;
			}
			else if (port.nodeId == ownNodeId && !port.isOutput)
			{
				inputPortId= port.portId;
			}
		}

		if (outputPortId == SPA_ID_INVALID || inputPortId == SPA_ID_INVALID)
		{
			return;
		}

		pw_properties* properties= pw_properties_new(nullptr, nullptr);

		pw_properties_setf(properties, PW_KEY_LINK_OUTPUT_NODE, "%u", m_senderNodeId);
		pw_properties_setf(properties, PW_KEY_LINK_OUTPUT_PORT, "%u", outputPortId);
		pw_properties_setf(properties, PW_KEY_LINK_INPUT_NODE, "%u", ownNodeId);
		pw_properties_setf(properties, PW_KEY_LINK_INPUT_PORT, "%u", inputPortId);
		m_link= static_cast<pw_proxy*>(pw_core_create_object(
			m_connection->getCore(), "link-factory", PW_TYPE_INTERFACE_Link, PW_VERSION_LINK, &properties->dict, 0));
		pw_properties_free(properties);

		if (m_link != nullptr)
		{
			m_linkedOutputPortId= outputPortId;
			m_linkedInputPortId= inputPortId;
		}
	}

	// -- Stream events, on the loop thread unless said otherwise -----

	static void onStreamStateChanged(void* userData, pw_stream_state, pw_stream_state newState, const char*)
	{
		auto* self= static_cast<Impl*>(userData);

		if (newState == PW_STREAM_STATE_UNCONNECTED || newState == PW_STREAM_STATE_ERROR)
		{
			self->m_isFormatReady= false;
		}
	}

	static void onStreamParamChanged(void* userData, uint32_t id, const spa_pod* param)
	{
		auto* self= static_cast<Impl*>(userData);

		if (id != SPA_PARAM_Format)
		{
			return;
		}

		spa_video_info_raw videoInfo= {};

		// No format is the link going away.
		if (param == nullptr || spa_format_video_raw_parse(param, &videoInfo) < 0)
		{
			self->m_isFormatReady= false;
			return;
		}

		// A format that names a layout is memory of the graphics card.
		const bool isShared= spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier) != nullptr;

		self->m_width= videoInfo.size.width;
		self->m_height= videoInfo.size.height;
		self->m_spaFormat= videoInfo.format;
		self->m_modifier= isShared ? videoInfo.modifier : 0;
		self->m_isShared= isShared;
		self->m_isFormatReady= true;

		uint8_t podBuffer[1024];
		spa_pod_builder builder= SPA_POD_BUILDER_INIT(podBuffer, sizeof(podBuffer));
		const spa_pod* params[2];

		params[0]= static_cast<const spa_pod*>(spa_pod_builder_add_object(
			&builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_dataType,
			SPA_POD_CHOICE_FLAGS_Int(isShared ? (1 << SPA_DATA_DmaBuf)
											  : ((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)))));
		// The header is where each buffer's frame index arrives.
		params[1]= static_cast<const spa_pod*>(spa_pod_builder_add_object(
			&builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
			SPA_PARAM_META_size, SPA_POD_Int(int(sizeof(spa_meta_header)))));
		pw_stream_update_params(self->m_stream, params, 2);
	}

	static void onStreamAddBuffer(void* userData, pw_buffer* buffer)
	{
		auto* self= static_cast<Impl*>(userData);
		PoolBuffer pooled;

		if (buffer->buffer->n_datas > 0)
		{
			const spa_data& data= buffer->buffer->datas[0];

			if (data.type == SPA_DATA_MemFd && data.data == nullptr)
			{
				void* mapping= mmap(nullptr, data.maxsize, PROT_READ, MAP_SHARED, int(data.fd), data.mapoffset);

				if (mapping != MAP_FAILED)
				{
					pooled.mappedMemory= mapping;
					pooled.mappedSize= data.maxsize;
				}
			}
		}

		self->m_pool[buffer]= pooled;
	}

	static void onStreamRemoveBuffer(void* userData, pw_buffer* buffer)
	{
		auto* self= static_cast<Impl*>(userData);
		const auto pooled= self->m_pool.find(buffer);

		if (pooled == self->m_pool.end())
		{
			return;
		}

		unmap(pooled->second);
		self->retire(pooled->second);
		self->m_pool.erase(pooled);

		// A held buffer that left the pool is not PipeWire's to take back.
		for (auto held= self->m_held.begin(); held != self->m_held.end();)
		{
			held= held->buffer == buffer ? self->m_held.erase(held) : held + 1;
		}
	}

	// On the realtime thread. Takes nothing but the buffers and what they are
	// stamped with.
	static void onStreamProcess(void* userData)
	{
		MIKANTAP_ZONE("PipeWire process");

		auto* self= static_cast<Impl*>(userData);
		pw_buffer* buffer= nullptr;
		bool hasArrived= false;

		while ((buffer= pw_stream_dequeue_buffer(self->m_stream)) != nullptr)
		{
			ArrivedBuffer arrival;
			const auto* header= static_cast<const spa_meta_header*>(
				spa_buffer_find_meta_data(buffer->buffer, SPA_META_Header, sizeof(spa_meta_header)));

			arrival.buffer= buffer;
			arrival.sequence= header != nullptr ? int64_t(header->seq) : -1;
			arrival.arrivalMicros= nowMicros();

			if (self->m_arrivals.push(arrival))
			{
				hasArrived= true;
			}
			else
			{
				pw_stream_queue_buffer(self->m_stream, buffer);
			}
		}

		if (hasArrived && self->m_onArrival)
		{
			self->m_onArrival();
		}
	}

	// -- Registry events, on the loop thread -----

	static void onRegistryGlobal(void* userData, uint32_t id, uint32_t, const char* type, uint32_t,
								 const spa_dict* properties)
	{
		auto* self= static_cast<Impl*>(userData);

		if (properties == nullptr)
		{
			return;
		}

		if (std::strcmp(type, PW_TYPE_INTERFACE_Node) == 0)
		{
			const char* name= spa_dict_lookup(properties, PW_KEY_NODE_NAME);

			if (name != nullptr && self->m_nodeName == name)
			{
				self->m_senderNodeId= id;
			}
		}
		else if (std::strcmp(type, PW_TYPE_INTERFACE_Port) == 0)
		{
			const char* nodeId= spa_dict_lookup(properties, PW_KEY_NODE_ID);
			const char* direction= spa_dict_lookup(properties, PW_KEY_PORT_DIRECTION);

			if (nodeId != nullptr && direction != nullptr)
			{
				RegistryPort port;

				port.portId= id;
				port.nodeId= uint32_t(std::strtoul(nodeId, nullptr, 10));
				port.isOutput= std::strcmp(direction, "out") == 0;
				self->m_ports.push_back(port);
			}
		}

		self->tryLink();
	}

	static void onRegistryGlobalRemove(void* userData, uint32_t id)
	{
		auto* self= static_cast<Impl*>(userData);
		bool isLinkEndRemoved= id == self->m_senderNodeId;

		for (auto port= self->m_ports.begin(); port != self->m_ports.end();)
		{
			if (port->portId == id)
			{
				isLinkEndRemoved=
					isLinkEndRemoved || id == self->m_linkedOutputPortId || id == self->m_linkedInputPortId;
				port= self->m_ports.erase(port);
			}
			else
			{
				++port;
			}
		}

		if (id == self->m_senderNodeId)
		{
			self->m_senderNodeId= SPA_ID_INVALID;
		}

		// The sender left, or a node of the same name took its place at
		// another size. The link is made again when the new one's port appears.
		if (isLinkEndRemoved && self->m_link != nullptr)
		{
			pw_proxy_destroy(self->m_link);
			self->m_link= nullptr;
			self->m_linkedOutputPortId= SPA_ID_INVALID;
			self->m_linkedInputPortId= SPA_ID_INVALID;
		}
	}

	const std::string m_nodeName;
	const int m_maxWidth;
	const std::function<void()> m_onArrival;
	// Set for a capture that reads into a texture
	GpuContext* const m_gpu;

	std::shared_ptr<PwConnection> m_connection;
	std::chrono::steady_clock::time_point m_nextConnectTime;

	pw_stream* m_stream= nullptr;
	spa_hook m_streamHook= {};
	pw_stream_events m_streamEvents= {};

	pw_registry* m_registry= nullptr;
	spa_hook m_registryHook= {};
	pw_registry_events m_registryEvents= {};
	uint32_t m_senderNodeId= SPA_ID_INVALID;
	std::vector<RegistryPort> m_ports;
	pw_proxy* m_link= nullptr;
	uint32_t m_linkedOutputPortId= SPA_ID_INVALID;
	uint32_t m_linkedInputPortId= SPA_ID_INVALID;

	// The format agreed with the sender
	bool m_isFormatReady= false;
	uint32_t m_width= 0;
	uint32_t m_height= 0;
	uint32_t m_spaFormat= 0;
	// The frames are memory of the graphics card, in this layout
	bool m_isShared= false;
	uint64_t m_modifier= 0;

	// What a frame is read into, and the framebuffer that draws into it
	GpuTexture m_texture;
	GLuint m_textureFramebuffer= 0;
	// The sender's frames were memory of a card this one cannot read, so only
	// plain memory is asked for
	bool m_isOutOfReach= false;
	bool m_isRemakeNeeded= false;
	// Textures of buffers that left the pool, for the owner's thread to delete
	std::mutex m_retiredMutex;
	std::vector<SharedTexture> m_retired;

	std::map<pw_buffer*, PoolBuffer> m_pool;
	// Written by the realtime thread and read by the owner's
	HandoverQueue m_arrivals;
	// Arrived and not read yet, oldest first
	std::deque<ArrivedBuffer> m_held;

	CaptureStatus m_status;
	HeldFrame m_lastFrame;
};

std::vector<std::string> PipeWireCapture::listSenders()
{
	std::string error;
	const std::shared_ptr<PwConnection> connection= PwConnection::acquire(error);

	if (!connection)
	{
		return {};
	}

	Listing listing;
	pw_registry_events registryEvents= {};
	pw_core_events coreEvents= {};
	spa_hook registryHook= {};
	spa_hook coreHook= {};

	listing.loop= connection->getLoop();
	registryEvents.version= PW_VERSION_REGISTRY_EVENTS;
	registryEvents.global= Listing::onGlobal;
	coreEvents.version= PW_VERSION_CORE_EVENTS;
	coreEvents.done= Listing::onDone;

	PwLock lock(*connection);
	pw_registry* registry= pw_core_get_registry(connection->getCore(), PW_VERSION_REGISTRY, 0);

	if (registry == nullptr)
	{
		return {};
	}

	pw_registry_add_listener(registry, &registryHook, &registryEvents, &listing);
	pw_core_add_listener(connection->getCore(), &coreHook, &coreEvents, &listing);

	// The daemon answers this after it has sent everything it has, so the
	// answer marks the end of the list.
	listing.pendingSync= pw_core_sync(connection->getCore(), PW_ID_CORE, 0);

	for (int tries= 0; tries < 3 && !listing.isDone; tries++)
	{
		pw_thread_loop_timed_wait(listing.loop, 1);
	}

	spa_hook_remove(&coreHook);
	spa_hook_remove(&registryHook);
	pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
	return listing.names;
}

PipeWireCapture::PipeWireCapture(std::string nodeName, int maxWidth, std::function<void()> onArrival, GpuContext* gpu)
	: m_impl(std::make_unique<Impl>(std::move(nodeName), maxWidth, std::move(onArrival), gpu))
{
}

GpuTexture* PipeWireCapture::getTexture() const { return m_impl->getTexture(); }

bool PipeWireCapture::isSharedMemory() const { return m_impl->isSharedMemory(); }

PipeWireCapture::~PipeWireCapture()= default;

bool PipeWireCapture::capture(std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight)
{
	return m_impl->capture(outPixels, outWidth, outHeight);
}

std::vector<PipeWireCapture::HeldFrame> PipeWireCapture::getHeldFrames() { return m_impl->getHeldFrames(); }

bool PipeWireCapture::captureFrame(int64_t sequence, std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight)
{
	return m_impl->captureFrame(sequence, outPixels, outWidth, outHeight);
}

PipeWireCapture::HeldFrame PipeWireCapture::getLastFrame() const { return m_impl->getLastFrame(); }

CaptureStatus PipeWireCapture::getStatus() const { return m_impl->getStatus(); }
} // namespace mikantap::app
