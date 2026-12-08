#include "TapVideo.h"

#include "Clock.h"
#include "EncoderBudget.h"
#include "VideoCodec.h"

#include <windows.h>

#include <dxgi.h>
#include <wrl/client.h>

#include <atomic>
#include <mutex>
#include <utility>

namespace mikantap
{
namespace
{
using Microsoft::WRL::ComPtr;

constexpr UINT k_nvidiaVendorId= 0x10DE;
constexpr UINT k_amdVendorId= 0x1002;
constexpr UINT k_intelVendorId= 0x8086;

// NVIDIA's encoder holds its rate over this many frames, so a keyframe cannot
// run far over a normal frame.
constexpr int k_nvencBufferFrames= 1;

// How much of each new timing goes into the running average
constexpr double k_timingBlend= 1.0 / 16.0;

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
	~TapSenderImpl() override { m_link.reset(); }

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
		submitAtlas(
			[&](int& atlasWidth, int& atlasHeight)
			{
				return m_settings.layout == StreamLayout::picture
					   && packAtlas(picture, m_atlas, atlasWidth, atlasHeight);
			});
	}

	void submitClientPicture(const ClientPictureView& picture) override
	{
		submitAtlas(
			[&](int& atlasWidth, int& atlasHeight)
			{
				return m_settings.layout == StreamLayout::client
					   && packClientAtlas(picture, m_atlas, atlasWidth, atlasHeight);
			});
	}

	// Packs an atlas with packAtlas, which fills m_atlas and gives its size,
	// then encodes and sends it
	template <typename PackAtlas>
	void submitAtlas(PackAtlas packAtlasInto)
	{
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

		std::vector<EncodedFrame> finished;
		std::string error;
		const int64_t encodeStart= nowMicros();

		if (!m_encoder->encode(m_atlas.data(), m_nextFrameIndex, finished, error))
		{
			m_encoder.reset();

			std::lock_guard<std::mutex> lock(m_statsMutex);
			m_encoderError= "the encoder stopped: " + error;
			return;
		}

		const double encodeMs= double(nowMicros() - encodeStart) / 1000.0;

		m_nextFrameIndex++;

		for (const EncodedFrame& frame : finished)
		{
			m_link->sendFrame(frame.data.data(), frame.data.size(), frame.frameIndex, frame.isKeyframe);
		}

		std::lock_guard<std::mutex> lock(m_statsMutex);
		m_encodeMs= m_encodeMs == 0.0 ? encodeMs : m_encodeMs + (encodeMs - m_encodeMs) * k_timingBlend;
	}

	bool sendMessage(const std::string& message) override { return m_link->sendMessage(message); }

	TapSenderStats getStats() const override
	{
		TapSenderStats stats;

		stats.link= m_link->getStats();

		std::lock_guard<std::mutex> lock(m_statsMutex);
		stats.encoderDescription= m_encoderDescription;
		stats.encoderError= m_encoderError;
		stats.encodeMs= m_encodeMs;
		stats.pictureWidth= m_pictureWidth;
		stats.pictureHeight= m_pictureHeight;
		return stats;
	}

	// Nothing waits here, so this may be called from inside a callback.
	void close() override
	{
		m_isClosed= true;
		m_link->close();
	}

private:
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
			// AMD's encoder keeps the bitrate it was opened at in constant
			// bitrate mode, whatever it is asked for later. Peak constrained,
			// it follows a change within a quarter of a second and its frames
			// are no larger. The NVIDIA encoder behind Media Foundation is the
			// other way round, so the mode is chosen for each encoder.
			settings.rateMode= name == "mf-amd" ? "pcvbr" : "cbr";

			std::string error;
			std::unique_ptr<VideoEncoder> encoder= createVideoEncoder(name, error);

			if (encoder && encoder->open(settings, error))
			{
				m_encoder= std::move(encoder);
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
	uint32_t m_nextFrameIndex= 0;

	mutable std::mutex m_statsMutex;
	std::string m_encoderDescription;
	std::string m_encoderError;
	double m_encodeMs= 0.0;
	int m_pictureWidth= 0;
	int m_pictureHeight= 0;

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
