#include "TapVideo.h"

#include "Clock.h"
#include "EncoderBudget.h"
#include "GpuAtlas.h"
#include "Profiler.h"
#include "VideoCodec.h"

#ifdef _WIN32
#include <windows.h>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#elif !defined(__APPLE__)
#include "GlCommon.h"
#endif

#include <cstring>

#include <fstream>

#include <atomic>
#include <deque>
#include <mutex>
#include <utility>

namespace mikantap
{
namespace
{
#ifdef _WIN32
using Microsoft::WRL::ComPtr;

constexpr UINT k_nvidiaVendorId= 0x10DE;
constexpr UINT k_amdVendorId= 0x1002;
constexpr UINT k_intelVendorId= 0x8086;
#endif

// NVIDIA's encoder holds its rate over this many frames, so a keyframe cannot
// run far over a normal frame.
constexpr int k_nvencBufferFrames= 1;

// How much of each new timing goes into the running average
constexpr double k_timingBlend= 1.0 / 16.0;

#if defined(__APPLE__)
// The encoders worth trying on this machine, best first: the one on the
// graphics card, which every Apple silicon Mac has, then the software one.
std::vector<std::string> listEncodersForThisMachine() { return {"vt", "vt-soft"}; }
#elif !defined(_WIN32)
// The encoders worth trying on this machine, best first: NVIDIA's own where
// there is an NVIDIA card, then VAAPI where there is an AMD or Intel card, then
// the software one. The kernel lists each card's maker beside its render node.
std::vector<std::string> listEncodersForThisMachine()
{
	bool hasNvidia= false;
	bool hasVaapi= false;

	for (int index= 128; index < 136; index++)
	{
		std::ifstream vendorFile("/sys/class/drm/renderD" + std::to_string(index) + "/device/vendor");
		std::string vendor;

		if (vendorFile >> vendor)
		{
			hasNvidia= hasNvidia || vendor == "0x10de";
			hasVaapi= hasVaapi || vendor == "0x1002" || vendor == "0x8086";
		}
	}

	std::vector<std::string> names;

	if (hasNvidia)
	{
		names.push_back("nvenc");
	}

	if (hasVaapi)
	{
		names.push_back("vaapi");
	}

	names.push_back("soft");
	return names;
}
#else
// The encoders worth trying on this machine, best first: NVIDIA's own where
// there is an NVIDIA card, then a hardware encoder through Media Foundation
// for each maker with a card here, then the software one.
std::vector<std::string> listEncodersForThisMachine()
{
	bool hasNvidia= false;
	bool hasAmd= false;
	bool hasIntel= false;
	ComPtr<IDXGIFactory1> factory;

	if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
	{
		for (UINT index= 0;; index++)
		{
			ComPtr<IDXGIAdapter1> adapter;
			DXGI_ADAPTER_DESC1 description= {};

			if (factory->EnumAdapters1(index, &adapter) == DXGI_ERROR_NOT_FOUND)
			{
				break;
			}

			if (FAILED(adapter->GetDesc1(&description)) || (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0)
			{
				continue;
			}

			hasNvidia= hasNvidia || description.VendorId == k_nvidiaVendorId;
			hasAmd= hasAmd || description.VendorId == k_amdVendorId;
			hasIntel= hasIntel || description.VendorId == k_intelVendorId;
		}
	}

	std::vector<std::string> names;

	if (hasNvidia)
	{
		names.push_back("nvenc");
		names.push_back("mf-nvidia");
	}

	if (hasAmd)
	{
		names.push_back("mf-amd");
	}

	if (hasIntel)
	{
		names.push_back("mf-intel");
	}

	names.push_back("mf-soft");
	return names;
}
#endif

class TapSenderImpl final : public TapSender
{
public:
	TapSenderImpl(const TapSenderSettings& settings, Callbacks callbacks)
		: m_settings(settings)
		, m_callbacks(std::move(callbacks))
		, m_targetKbps(settings.link.startKbps)
		, m_budget(settings.fps)
	{
		m_settings.link.streamFormat= getStreamFormat(m_settings.layout);
	}

	// The link goes first. Its destructor returns once none of its threads is
	// inside a callback, and the callbacks use what is destroyed after it.
	~TapSenderImpl() override
	{
		m_link.reset();
		releaseGpuObjects();
	}

	void join(std::unique_ptr<ISignaling> signaling, const std::string& lobbyCode)
	{
		SenderLink::Callbacks callbacks;

		callbacks.onStateChanged= [this](LinkState state)
		{
			if (m_callbacks.onStateChanged)
			{
				m_callbacks.onStateChanged(state);
			}
		};

		callbacks.onMessage= [this](const std::string& message)
		{
			if (m_callbacks.onMessage)
			{
				m_callbacks.onMessage(message);
			}
		};

		// The encoder belongs to the thread that submits pictures, so these
		// two only leave word for it.
		callbacks.onKeyframeNeeded= [this] { m_isKeyframeNeeded= true; };
		callbacks.onTargetBitrate= [this](int kbps) { m_targetKbps= kbps; };

		m_link= SenderLink::create(std::move(signaling), lobbyCode, m_settings.link, std::move(callbacks));
	}

	void submitPicture(const RgbaPictureView& picture) override
	{
		m_isAtlasTexture= false;
		submitAtlas(-1,
					[&](int& atlasWidth, int& atlasHeight)
					{
						return m_settings.layout == StreamLayout::picture
							   && packAtlas(picture, m_atlas, atlasWidth, atlasHeight);
					});
	}

	void submitClientPicture(const ClientPictureView& picture, int64_t publishedIndex) override
	{
		m_isAtlasTexture= false;
		submitAtlas(publishedIndex,
					[&](int& atlasWidth, int& atlasHeight)
					{
						return m_settings.layout == StreamLayout::client
							   && packClientAtlas(picture, m_atlas, atlasWidth, atlasHeight);
					});
	}

	void releaseGpu() override
	{
		std::lock_guard<std::mutex> submitLock(m_submitMutex);

		releaseGpuObjects();
	}

	bool submitTextures(GpuContext& gpu, const GpuAtlasSources& sources, int maxPictureWidth, bool isChanged,
						int64_t publishedIndex) override
	{
		MIKANTAP_ZONE("submit textures");

		bool hasFailed= false;
#if !defined(_WIN32) && !defined(__APPLE__)
		// One hold of the context for the drawing and the encoding together
		const GpuScope scope(gpu);
#endif

		submitAtlas(publishedIndex,
					[&](int& atlasWidth, int& atlasHeight)
					{
						std::string error;
						const bool isDrawn=
							drawAtlas(gpu, sources, maxPictureWidth, isChanged, atlasWidth, atlasHeight, error);

						hasFailed= !isDrawn && !error.empty();
						m_isAtlasTexture= isDrawn;

						std::lock_guard<std::mutex> lock(m_statsMutex);
						m_isAtlasOnGpu= isDrawn;
						m_gpuError= error;
						return isDrawn;
					});

		// A read back that failed after the atlas was drawn
		if (!m_readBackError.empty())
		{
			std::lock_guard<std::mutex> lock(m_statsMutex);

			m_isAtlasOnGpu= false;
			m_gpuError= m_readBackError;
			m_readBackError.clear();
			hasFailed= true;
		}

		return !hasFailed;
	}

	// Packs an atlas with packAtlas, which fills m_atlas and gives its size,
	// then encodes and sends it. A client's frame goes with the index it was
	// published under.
	template <typename PackAtlas>
	void submitAtlas(int64_t publishedIndex, PackAtlas packAtlasInto)
	{
		MIKANTAP_ZONE("submit atlas");

		std::lock_guard<std::mutex> submitLock(m_submitMutex);

		// The link's own word on its state, which is ahead of the callback
		// that reports it.
		if (m_isClosed.load() || m_link->getStats().state != LinkState::connected)
		{
			return;
		}

		int atlasWidth= 0;
		int atlasHeight= 0;

		if (!packAtlasInto(atlasWidth, atlasHeight))
		{
			return;
		}

		if (atlasWidth != m_atlasWidth || atlasHeight != m_atlasHeight)
		{
			// An encoder holds one size, so a new size is a new encoder. Its
			// first frame is a keyframe.
			m_encoder.reset();
			m_atlasWidth= atlasWidth;
			m_atlasHeight= atlasHeight;
			openEncoder();
		}

		if (!m_encoder)
		{
			return;
		}

		// The encoder shares a second's bits over its nominal frame rate, so
		// pictures that come slower are given a larger second to share
		m_budget.addPicture(nowMicros());

		const int encoderKbps= m_budget.getEncoderKbps(m_targetKbps.load());

		if (encoderKbps != m_encoderKbps)
		{
			m_encoder->setBitrate(encoderKbps);
			m_encoderKbps= encoderKbps;
		}

		if (m_isKeyframeNeeded.exchange(false))
		{
			m_encoder->requestKeyframe();
		}

		// An encoder may hold a frame back, so the index waits here for the
		// frame it belongs to.
		m_submittedFrames.push_back(SubmittedFrame{m_nextFrameIndex, publishedIndex});

		if (m_submittedFrames.size() > k_maxSubmittedFrames)
		{
			m_submittedFrames.pop_front();
		}

		std::vector<EncodedFrame> finished;
		std::string error;
		const int64_t encodeStart= nowMicros();
		const bool isTextureEncoded= m_isAtlasTexture && m_encoder->takesTextures();

		// An atlas drawn on the card goes to the encoder as it is when the
		// encoder takes textures. For any other it is read back, once for each
		// atlas drawn.
		if (m_isAtlasTexture && !isTextureEncoded && m_isReadBackStale)
		{
			if (!readAtlasBack(m_readBackError))
			{
				return;
			}

			m_isReadBackStale= false;
		}

		if (!(isTextureEncoded ? encodeAtlasTexture(finished, error)
							   : m_encoder->encode(m_atlas.data(), m_nextFrameIndex, finished, error)))
		{
			m_encoder.reset();

			std::lock_guard<std::mutex> lock(m_statsMutex);
			m_encoderError= "the encoder stopped: " + error;
			return;
		}

		const double encodeMs= double(nowMicros() - encodeStart) / 1000.0;

		MIKANTAP_PLOT("encode ms", encodeMs);
		MIKANTAP_FRAME_SENT();
		m_nextFrameIndex++;

		for (const EncodedFrame& frame : finished)
		{
			MIKANTAP_ZONE("link send");

			const int64_t framePublishedIndex= takePublishedIndex(frame.frameIndex);

			// A frame goes out under a count of the frames sent, which is not
			// the index it was encoded under once an encoder has dropped one:
			// the other end reads a gap in the indices as a frame that was
			// lost on the way, and asks for a keyframe.
			m_link->sendFrame(frame.data.data(), frame.data.size(), m_nextSentIndex, frame.isKeyframe,
							  m_settings.layout == StreamLayout::client ? &framePublishedIndex : nullptr);
			m_nextSentIndex++;
		}

		std::string encoderNote= m_encoder->describeRunning();

		std::lock_guard<std::mutex> lock(m_statsMutex);
		m_encoderNote= std::move(encoderNote);
		m_encodeMs= m_encodeMs == 0.0 ? encodeMs : m_encodeMs + (encodeMs - m_encodeMs) * k_timingBlend;
		m_framesEncoded+= finished.size();
		m_lastFrameIndex= m_nextSentIndex - 1;
	}

	bool sendMessage(const std::string& message) override { return m_link->sendMessage(message); }

	TapSenderStats getStats() const override
	{
		TapSenderStats stats;

		stats.link= m_link->getStats();

		std::lock_guard<std::mutex> lock(m_statsMutex);
		stats.encoderDescription= m_encoderDescription;

		if (!stats.encoderDescription.empty() && !m_encoderNote.empty())
		{
			stats.encoderDescription+= ", " + m_encoderNote;
		}

		stats.encoderError= m_encoderError;
		stats.encodeMs= m_encodeMs;
		stats.framesEncoded= m_framesEncoded;
		stats.lastFrameIndex= m_lastFrameIndex;
		stats.pictureWidth= m_pictureWidth;
		stats.pictureHeight= m_pictureHeight;
		stats.isAtlasOnGpu= m_isAtlasOnGpu;
		stats.gpuError= m_gpuError;
		return stats;
	}

	// Nothing waits here, so this may be called from inside a callback.
	void close() override
	{
		m_isClosed= true;
		m_link->close();
	}

private:
	// A frame the encoder has been given and has not yet returned
	struct SubmittedFrame
	{
		uint32_t frameIndex= 0;
		int64_t publishedIndex= -1;
	};

	// More than any encoder here holds back
	static constexpr size_t k_maxSubmittedFrames= 32;

	// The index a frame the encoder returned was submitted with. Called with
	// m_submitMutex held.
	int64_t takePublishedIndex(uint32_t frameIndex)
	{
		while (!m_submittedFrames.empty())
		{
			const SubmittedFrame submitted= m_submittedFrames.front();

			if (int32_t(submitted.frameIndex - frameIndex) > 0)
			{
				break;
			}

			m_submittedFrames.pop_front();

			if (submitted.frameIndex == frameIndex)
			{
				return submitted.publishedIndex;
			}
		}

		return -1;
	}

#if defined(__APPLE__)
	// Everything made on m_gpu goes, the encoder first where it was opened on it.
	void releaseGpuObjects()
	{
		if (m_isEncoderOnGpu)
		{
			m_encoder.reset();
			m_atlasWidth= 0;
			m_atlasHeight= 0;
			m_isEncoderOnGpu= false;
		}

		m_gpuSurface.reset();
		m_gpuAtlas.reset();
		m_gpu= nullptr;
		m_isAtlasTexture= false;
	}

	bool encodeAtlasTexture(std::vector<EncodedFrame>& finished, std::string& error)
	{
		MIKANTAP_ZONE("encode atlas texture");

		return m_encoder->encodeTexture(m_gpuSurface->getFrame(), m_nextFrameIndex, finished, error);
	}

	// Draws the atlas of these textures on the graphics card, into
	// m_gpuSurface. False with no error when there is nothing to draw, and
	// with one when the card cannot do it.
	bool drawAtlas(GpuContext& gpu, const GpuAtlasSources& sources, int maxPictureWidth, bool isChanged,
				   int& outAtlasWidth, int& outAtlasHeight, std::string& error)
	{
		MIKANTAP_ZONE("draw atlas");

		if (sources.color == nullptr || sources.color->texture == nullptr)
		{
			return false;
		}

		GpuAtlasSize size;

		if (!GpuAtlas::getSize(m_settings.layout, sources.color->width, sources.color->height, maxPictureWidth, size))
		{
			return false;
		}

		if (m_gpu != &gpu || !m_gpuAtlas)
		{
			releaseGpuObjects();
			m_gpu= &gpu;
			m_gpuAtlas= GpuAtlas::create(gpu, error);

			if (!m_gpuAtlas)
			{
				return false;
			}
		}

		bool isNew= false;

		if (!m_gpuSurface || size.atlasWidth != m_gpuAtlasWidth || size.atlasHeight != m_gpuAtlasHeight)
		{
			// An encoder that reads the old frame goes before the frame does.
			// It would go for the new size in any case.
			m_encoder.reset();
			m_atlasWidth= 0;
			m_atlasHeight= 0;
			m_gpuSurface= GpuFrameSurface::create(gpu, size.atlasWidth, size.atlasHeight, error);

			if (!m_gpuSurface)
			{
				return false;
			}

			m_gpuAtlasWidth= size.atlasWidth;
			m_gpuAtlasHeight= size.atlasHeight;
			isNew= true;
		}

		if (isChanged || isNew)
		{
			if (!m_gpuAtlas->render(m_settings.layout, sources, size, m_gpuSurface->getLuma(),
									m_gpuSurface->getChroma(), error))
			{
				m_gpuSurface.reset();
				return false;
			}

			m_isReadBackStale= true;
		}

		outAtlasWidth= size.atlasWidth;
		outAtlasHeight= size.atlasHeight;
		return true;
	}

	// One read of the atlas into m_atlas, in place of a read of every picture
	// that went into it
	bool readAtlasBack(std::string& error) { return m_gpuSurface->readBack(m_atlas, error); }
#elif !defined(_WIN32)
	bool encodeAtlasTexture(std::vector<EncodedFrame>& finished, std::string& error)
	{
		MIKANTAP_ZONE("encode atlas texture");

		return m_encoder->encodeTexture(&m_gpuTexture, m_nextFrameIndex, finished, error);
	}

	// Draws the atlas of these textures on the graphics card, into
	// m_gpuTexture. False with no error when there is nothing to draw, and
	// with one when the card cannot do it.
	bool drawAtlas(GpuContext& gpu, const GpuAtlasSources& sources, int maxPictureWidth, bool isChanged,
				   int& outAtlasWidth, int& outAtlasHeight, std::string& error)
	{
		MIKANTAP_ZONE("draw atlas");

		if (sources.color == nullptr || sources.color->name == 0)
		{
			return false;
		}

		GpuAtlasSize size;

		if (!GpuAtlas::getSize(m_settings.layout, sources.color->width, sources.color->height, maxPictureWidth, size))
		{
			return false;
		}

		if (m_gpu != &gpu || !m_gpuAtlas)
		{
			releaseGpuObjects();
			m_gpu= &gpu;
			m_gpuAtlas= GpuAtlas::create(gpu, error);

			if (!m_gpuAtlas)
			{
				return false;
			}
		}

		const GpuScope scope(gpu);
		bool isNew= false;

		if (m_gpuTexture.name == 0 || size.atlasWidth != m_gpuAtlasWidth || size.atlasHeight != m_gpuAtlasHeight)
		{
			if (!makeAtlasTexture(size, error))
			{
				return false;
			}

			isNew= true;
		}

		if (isChanged || isNew)
		{
			// One texture of a single channel, the chroma rows under the luma
			// rows: the bytes of an NV12 picture as they lie in memory
			GpuTarget luma{m_gpuFramebuffer, 0, 0, false};
			GpuTarget chroma{m_gpuFramebuffer, 0, size.atlasHeight, true};

			if (!m_gpuAtlas->render(m_settings.layout, sources, size, &luma, &chroma, error))
			{
				deleteAtlasTexture();
				return false;
			}

			m_isReadBackStale= true;
		}

		outAtlasWidth= size.atlasWidth;
		outAtlasHeight= size.atlasHeight;
		return true;
	}

	// With the context held
	bool makeAtlasTexture(const GpuAtlasSize& size, std::string& error)
	{
		// An encoder that reads the old texture goes before the texture does.
		// It would go for the new size in any case.
		m_encoder.reset();
		m_atlasWidth= 0;
		m_atlasHeight= 0;
		deleteAtlasTexture();

		glGenTextures(1, &m_gpuTexture.name);
		glBindTexture(GL_TEXTURE_2D, m_gpuTexture.name);
		glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, size.atlasWidth, size.atlasHeight * 3 / 2);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glBindTexture(GL_TEXTURE_2D, 0);
		glGenFramebuffers(1, &m_gpuFramebuffer);
		glBindFramebuffer(GL_FRAMEBUFFER, m_gpuFramebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_gpuTexture.name, 0);

		const bool isComplete= glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;

		glBindFramebuffer(GL_FRAMEBUFFER, 0);

		if (!isComplete)
		{
			deleteAtlasTexture();
			error= "the graphics card cannot draw into the atlas's texture";
			return false;
		}

		m_gpuTexture.width= size.atlasWidth;
		m_gpuTexture.height= size.atlasHeight * 3 / 2;
		m_gpuAtlasWidth= size.atlasWidth;
		m_gpuAtlasHeight= size.atlasHeight;
		return true;
	}

	// With the context held
	void deleteAtlasTexture()
	{
		glDeleteFramebuffers(1, &m_gpuFramebuffer);
		glDeleteTextures(1, &m_gpuTexture.name);
		m_gpuFramebuffer= 0;
		m_gpuTexture= GpuTexture();
	}

	// One read of the atlas into m_atlas, in place of a read of every picture
	// that went into it
	bool readAtlasBack(std::string& error)
	{
		const GpuScope scope(*m_gpu);

		m_atlas.resize(size_t(m_gpuAtlasWidth) * size_t(m_gpuAtlasHeight) * 3 / 2);

		while (glGetError() != GL_NO_ERROR)
		{
		}

		glBindFramebuffer(GL_READ_FRAMEBUFFER, m_gpuFramebuffer);
		glPixelStorei(GL_PACK_ALIGNMENT, 1);
		glReadPixels(0, 0, m_gpuAtlasWidth, m_gpuAtlasHeight * 3 / 2, GL_RED, GL_UNSIGNED_BYTE, m_atlas.data());
		glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);

		if (glGetError() != GL_NO_ERROR)
		{
			error= "the atlas could not be read back";
			return false;
		}

		return true;
	}

	// Everything made on m_gpu goes, the encoder first where it was opened on it.
	void releaseGpuObjects()
	{
		if (m_gpu == nullptr)
		{
			return;
		}

		const GpuScope scope(*m_gpu);

		if (m_isEncoderOnGpu)
		{
			m_encoder.reset();
			m_atlasWidth= 0;
			m_atlasHeight= 0;
			m_isEncoderOnGpu= false;
		}

		deleteAtlasTexture();
		m_gpuAtlas.reset();
		m_gpu= nullptr;
		m_isAtlasTexture= false;
	}
#else
	void releaseGpuObjects()
	{
		if (m_isEncoderOnGpu)
		{
			m_encoder.reset();
			m_atlasWidth= 0;
			m_atlasHeight= 0;
			m_isEncoderOnGpu= false;
		}

		m_gpuTexture.Reset();
		m_gpuLuma.Reset();
		m_gpuChroma.Reset();
		m_gpuStaging.Reset();
		m_gpuAtlas.reset();
		m_gpu= nullptr;
		m_isAtlasTexture= false;
	}

	bool encodeAtlasTexture(std::vector<EncodedFrame>& finished, std::string& error)
	{
		MIKANTAP_ZONE("encode atlas texture");

		return m_encoder->encodeTexture(m_gpuTexture.Get(), m_nextFrameIndex, finished, error);
	}

	// Draws the atlas of these textures on the graphics card, into
	// m_gpuTexture. False with no error when there is nothing to draw, and
	// with one when the card cannot do it.
	bool drawAtlas(GpuContext& gpu, const GpuAtlasSources& sources, int maxPictureWidth, bool isChanged,
				   int& outAtlasWidth, int& outAtlasHeight, std::string& error)
	{
		MIKANTAP_ZONE("draw atlas");

		if (sources.color == nullptr)
		{
			return false;
		}

		D3D11_TEXTURE2D_DESC color= {};
		GpuAtlasSize size;

		sources.color->GetDesc(&color);

		if (!GpuAtlas::getSize(m_settings.layout, int(color.Width), int(color.Height), maxPictureWidth, size))
		{
			return false;
		}

		if (m_gpu != &gpu || !m_gpuAtlas)
		{
			m_gpuTexture.Reset();
			m_gpu= &gpu;
			m_gpuAtlas= GpuAtlas::create(gpu, error);

			if (!m_gpuAtlas)
			{
				return false;
			}
		}

		bool isNew= false;

		if (!m_gpuTexture || size.atlasWidth != m_gpuAtlasWidth || size.atlasHeight != m_gpuAtlasHeight)
		{
			if (!makeAtlasTextures(gpu, size, error))
			{
				return false;
			}

			isNew= true;
		}

		if (isChanged || isNew)
		{
			if (!m_gpuAtlas->render(m_settings.layout, sources, size, m_gpuLuma.Get(), m_gpuChroma.Get(), error))
			{
				m_gpuTexture.Reset();
				return false;
			}

			m_isReadBackStale= true;
		}

		outAtlasWidth= size.atlasWidth;
		outAtlasHeight= size.atlasHeight;
		return true;
	}

	// The atlas as one NV12 texture, its two planes as targets, and a texture
	// to read it back through
	bool makeAtlasTextures(GpuContext& gpu, const GpuAtlasSize& size, std::string& error)
	{
		ID3D11Device* device= gpu.getDevice();
		D3D11_TEXTURE2D_DESC description= {};

		description.Width= UINT(size.atlasWidth);
		description.Height= UINT(size.atlasHeight);
		description.MipLevels= 1;
		description.ArraySize= 1;
		description.Format= DXGI_FORMAT_NV12;
		description.SampleDesc.Count= 1;
		description.Usage= D3D11_USAGE_DEFAULT;
		description.BindFlags= D3D11_BIND_RENDER_TARGET;

		D3D11_RENDER_TARGET_VIEW_DESC view= {};

		view.ViewDimension= D3D11_RTV_DIMENSION_TEXTURE2D;

		m_gpuTexture.Reset();
		m_gpuLuma.Reset();
		m_gpuChroma.Reset();
		m_gpuStaging.Reset();

		HRESULT result= device->CreateTexture2D(&description, nullptr, &m_gpuTexture);

		if (SUCCEEDED(result))
		{
			view.Format= DXGI_FORMAT_R8_UNORM;
			result= device->CreateRenderTargetView(m_gpuTexture.Get(), &view, &m_gpuLuma);
		}

		if (SUCCEEDED(result))
		{
			view.Format= DXGI_FORMAT_R8G8_UNORM;
			result= device->CreateRenderTargetView(m_gpuTexture.Get(), &view, &m_gpuChroma);
		}

		description.Usage= D3D11_USAGE_STAGING;
		description.BindFlags= 0;
		description.CPUAccessFlags= D3D11_CPU_ACCESS_READ;

		if (SUCCEEDED(result))
		{
			result= device->CreateTexture2D(&description, nullptr, &m_gpuStaging);
		}

		if (FAILED(result))
		{
			char text[96];

			std::snprintf(text, sizeof(text), "the graphics card cannot draw into an NV12 texture (0x%08lX)",
						  static_cast<unsigned long>(result));
			m_gpuTexture.Reset();
			error= text;
			return false;
		}

		m_gpuAtlasWidth= size.atlasWidth;
		m_gpuAtlasHeight= size.atlasHeight;
		return true;
	}

	// One read of the atlas into m_atlas, in place of a read of every picture
	// that went into it
	bool readAtlasBack(std::string& error)
	{
		ID3D11DeviceContext* context= m_gpu->getContext();
		D3D11_MAPPED_SUBRESOURCE mapped= {};

		context->CopyResource(m_gpuStaging.Get(), m_gpuTexture.Get());

		const HRESULT result= context->Map(m_gpuStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped);

		if (FAILED(result))
		{
			char text[96];

			std::snprintf(text, sizeof(text), "the atlas could not be read back (0x%08lX)",
						  static_cast<unsigned long>(result));
			error= text;
			return false;
		}

		// The chroma rows follow the luma rows, each at the texture's pitch.
		const int rows= m_gpuAtlasHeight + m_gpuAtlasHeight / 2;
		const auto* source= static_cast<const uint8_t*>(mapped.pData);

		m_atlas.resize(size_t(m_gpuAtlasWidth) * size_t(rows));

		for (int row= 0; row < rows; row++)
		{
			std::memcpy(m_atlas.data() + size_t(row) * size_t(m_gpuAtlasWidth), source + size_t(row) * mapped.RowPitch,
						size_t(m_gpuAtlasWidth));
		}

		context->Unmap(m_gpuStaging.Get(), 0);
		return true;
	}
#endif

	// Opens the first encoder on the list that takes the atlas size. Leaves
	// m_encoder empty, and the reasons in the stats, when none does.
	void openEncoder()
	{
		const std::vector<std::string> names= m_settings.encoderName == "auto"
												  ? listEncodersForThisMachine()
												  : std::vector<std::string>{m_settings.encoderName};
		std::string description;
		std::string failures;

		for (const std::string& name : names)
		{
			EncoderSettings settings;

			settings.width= m_atlasWidth;
			settings.height= m_atlasHeight;
			settings.fps= m_settings.fps;
			settings.bitrateKbps= m_budget.getEncoderKbps(m_targetKbps.load());
			settings.bufferFrames= name == "nvenc" ? k_nvencBufferFrames : 0;
			// With the atlas drawn on the card, an encoder that can read it
			// there is given the device it is on.
			settings.device= m_isAtlasTexture && m_gpu != nullptr ? m_gpu->getDevice() : nullptr;
			// AMD's encoder keeps the bitrate it was opened at in constant
			// bitrate mode, whatever it is asked for later. Peak constrained,
			// it follows a change within a quarter of a second and its frames
			// are no larger. The NVIDIA encoder behind Media Foundation is the
			// other way round, so the mode is chosen for each encoder.
			// On Linux both makers' encoders are reached through VAAPI, where
			// no rate follows a change without the encoder being opened again.
			// The Mac's card encodes a client's frame in a steady 12 ms under
			// its low latency rate control and in up to 21 ms without it. That
			// rate control drops frames to hold the rate, which the count of
			// frames sent hides from the other end.
			settings.rateMode= name == "mf-amd" ? "pcvbr" : name == "vt" ? "lowdelay" : "cbr";

			std::string error;
			std::unique_ptr<VideoEncoder> encoder= createVideoEncoder(name, error);

			if (encoder && encoder->open(settings, error))
			{
				m_encoder= std::move(encoder);
				m_isEncoderOnGpu= settings.device != nullptr;
				m_encoderKbps= settings.bitrateKbps;
				description= m_encoder->describe();

				// So a person sees why the encoder they expected is not the one in use
				if (!failures.empty())
				{
					description+= ", after passing over " + failures;
				}

				break;
			}

			failures+= (failures.empty() ? "" : "; ") + name + ": " + error;
		}

		std::lock_guard<std::mutex> lock(m_statsMutex);
		m_encoderDescription= description;
		m_encoderError= m_encoder ? std::string() : failures;
		m_pictureWidth= m_atlasWidth / 2;
		m_pictureHeight= m_atlasHeight;
	}

	TapSenderSettings m_settings;
	const Callbacks m_callbacks;

	std::atomic<bool> m_isClosed{false};
	// Word from the link's threads for the thread that submits pictures
	std::atomic<bool> m_isKeyframeNeeded{false};
	std::atomic<int> m_targetKbps;

	// Held for the whole of a submitted picture
	std::mutex m_submitMutex;
	std::unique_ptr<VideoEncoder> m_encoder;
	std::vector<uint8_t> m_atlas;
	int m_atlasWidth= 0;
	int m_atlasHeight= 0;
	int m_encoderKbps= 0;
	EncoderBudget m_budget;
	// The index the next frame is given to the encoder under, and the index
	// the next frame that comes out of it is sent under
	uint32_t m_nextFrameIndex= 0;
	uint32_t m_nextSentIndex= 0;
	std::deque<SubmittedFrame> m_submittedFrames;

	// The atlas pass and what it draws into, made at the first textures and
	// again for another device or another size
	GpuContext* m_gpu= nullptr;
	std::unique_ptr<GpuAtlas> m_gpuAtlas;
#ifdef _WIN32
	ComPtr<ID3D11Texture2D> m_gpuTexture;
	ComPtr<ID3D11RenderTargetView> m_gpuLuma;
	ComPtr<ID3D11RenderTargetView> m_gpuChroma;
	ComPtr<ID3D11Texture2D> m_gpuStaging;
#elif defined(__APPLE__)
	std::unique_ptr<GpuFrameSurface> m_gpuSurface;
#else
	GpuTexture m_gpuTexture;
	GLuint m_gpuFramebuffer= 0;
#endif
	// The encoder was opened on m_gpu's device, and goes when the device does
	bool m_isEncoderOnGpu= false;
	int m_gpuAtlasWidth= 0;
	int m_gpuAtlasHeight= 0;
	// This call's atlas is m_gpuTexture, where otherwise it is m_atlas
	bool m_isAtlasTexture= false;
	// m_gpuTexture was drawn since it was last read back into m_atlas
	bool m_isReadBackStale= false;
	std::string m_readBackError;

	mutable std::mutex m_statsMutex;
	std::string m_encoderDescription;
	// What the encoder said of how it ran at the last frame
	std::string m_encoderNote;
	std::string m_encoderError;
	double m_encodeMs= 0.0;
	uint64_t m_framesEncoded= 0;
	uint32_t m_lastFrameIndex= 0;
	int m_pictureWidth= 0;
	int m_pictureHeight= 0;
	bool m_isAtlasOnGpu= false;
	std::string m_gpuError;

	// Declared last, so the callbacks it makes find everything above in place.
	std::unique_ptr<SenderLink> m_link;
};
} // namespace

std::unique_ptr<TapSender> TapSender::create(std::unique_ptr<ISignaling> signaling, const std::string& lobbyCode,
											 const TapSenderSettings& settings, Callbacks callbacks)
{
	auto sender= std::make_unique<TapSenderImpl>(settings, std::move(callbacks));
	sender->join(std::move(signaling), lobbyCode);
	return sender;
}
} // namespace mikantap
