#include "Clock.h"
#include "H264Bitstream.h"
#include "LinkBase.h"
#include "LinkDiagnostics.h"
#include "LinkInternal.h"
#include "SenderRate.h"
#include "TapLink.h"

#include <rtc/rtc.hpp>

#include <atomic>
#include <chrono>
#include <exception>
#include <vector>

namespace mikantap
{
namespace detail
{
namespace
{
// A keyframe asked for sooner than this after the last one asked for
// is the same request still arriving.
constexpr int64_t k_keyframeNeededGapMicros= 200000;

constexpr uint32_t k_videoClockRate= 90000;
} // namespace

class SenderLinkImpl final : public SenderLink, private LinkBase
{
public:
	SenderLinkImpl(std::unique_ptr<ISignaling> signaling, const LinkSettings& settings, Callbacks callbacks,
				   uint32_t protocolVersion)
		: LinkBase(Role::sender, std::move(signaling), settings, protocolVersion)
		, m_callbacks(std::move(callbacks))
		, m_rate(settings.startKbps, settings.floorKbps, settings.ceilingKbps)
		, m_targetKbps(m_rate.targetKbps())
	{
	}

	~SenderLinkImpl() override { shutdown(); }

	void join(const std::string& lobbyCode) { start(lobbyCode); }

	void sendFrame(const uint8_t* accessUnit, size_t size, uint32_t frameIndex, bool isKeyframe,
				   const int64_t* publishedIndex) override
	{
		if (accessUnit == nullptr || size == 0)
		{
			return;
		}

		const int64_t sendMicros= nowMicros();
		std::vector<uint8_t> tagged(accessUnit, accessUnit + size);

		spliceFrameTag(tagged, frameIndex, sendMicros);

		if (publishedIndex != nullptr)
		{
			splicePublishedIndex(tagged, *publishedIndex);
		}

		std::lock_guard<std::mutex> lock(m_mediaMutex);

		if (state() != LinkState::connected || !m_track || !m_track->isOpen())
		{
			return;
		}

		if (!m_hasSentFrame)
		{
			m_hasSentFrame= true;
			m_firstSendMicros= sendMicros;
		}

		// The receiving end tells frames apart by their timestamp, so
		// no two frames may share one however close together they come.
		uint64_t ticks= uint64_t(sendMicros - m_firstSendMicros) * k_videoClockRate / 1000000;

		if (m_framesSent > 0 && ticks <= m_lastTicks)
		{
			ticks= m_lastTicks + 1;
		}

		m_lastTicks= ticks;

		// Half a tick past the tick, so the conversion back cannot round
		// down into the tick before.
		rtc::FrameInfo info(std::chrono::duration<double>((double(ticks) + 0.5) / double(k_videoClockRate)));
		info.isKeyFrame= isKeyframe;

		try
		{
			m_track->sendFrame(reinterpret_cast<const rtc::byte*>(tagged.data()), tagged.size(), info);
		}
		catch (const std::exception&)
		{
			// The track closed under the send. The link's state follows.
			return;
		}

		m_framesSent++;
		m_sendMeter.add(sendMicros, tagged.size());
	}

	bool sendMessage(const std::string& message) override { return sendOwnerMessage(message); }

	LinkStats getStats() const override
	{
		LinkStats stats= baseStats();
		const PeerCounters peer= peerCounters();

		stats.targetKbps= m_targetKbps.load();
		stats.isAtFloor= stats.state == LinkState::connected && stats.targetKbps <= m_rate.floorKbps();
		stats.framesReceived= peer.framesReceived;
		stats.framesUnshowable= peer.framesUnshowable;
		stats.keyframesRequested= m_keyframeRequests.load();

		std::lock_guard<std::mutex> lock(m_mediaMutex);
		stats.framesSent= m_framesSent;
		stats.actualKbps= m_sendMeter.kbps(nowMicros());
		return stats;
	}

	void close() override { closeFromOwner(); }

	uint64_t silenceCuts() const { return m_silenceCuts.load(); }

private:
	void notifyState(LinkState newState) override
	{
		if (m_callbacks.onStateChanged)
		{
			m_callbacks.onStateChanged(newState);
		}
	}

	void notifyMessage(const std::string& message) override
	{
		if (m_callbacks.onMessage)
		{
			m_callbacks.onMessage(message);
		}
	}

	void handleEntered(const LobbyEntry& entry) override
	{
		if (entry.ownerId == 0 || entry.ownerId == entry.ownId)
		{
			end("the lobby has no editor in it");
			return;
		}

		m_peer= entry.ownerId;
		sendHello();
	}

	void handleMemberJoined(uint64_t) override {}

	// The editor is there and speaks this version, so offer the connection.
	void handlePeerHello(const std::string&) override { beginConnecting(); }

	void setupPeerConnection() override
	{
		rtc::Description::Video media("video", rtc::Description::Direction::SendOnly);

		media.addH264Codec(k_videoPayloadType);
		media.addRtxCodec(k_rtxPayloadType, k_videoPayloadType, k_videoClockRate);
		media.addSSRC(k_videoSsrc, "mikantap", "mikantap-stream", "mikantap-video");
		media.addRtxSSRC(k_videoSsrc, k_rtxSsrc, "mikantap");

		auto track= m_peerConnection->addTrack(media);
		auto rtpConfig= std::make_shared<rtc::RtpPacketizationConfig>(k_videoSsrc, "mikantap", k_videoPayloadType,
																	  k_videoClockRate);
		auto packetizer= std::make_shared<rtc::H264RtpPacketizer>(rtc::NalUnit::Separator::StartSequence, rtpConfig);

		packetizer->addToChain(std::make_shared<rtc::RtcpSrReporter>(rtpConfig));
		// Keeps what was sent and answers the receiving end's requests
		// for a packet again.
		packetizer->addToChain(std::make_shared<rtc::RtcpNackResponder>());

		// Both handlers call back on a thread of the peer connection's.
		packetizer->addToChain(
			std::make_shared<rtc::PliHandler>([this] { m_control.post([this] { handleKeyframeRequest(); }); }));

		packetizer->addToChain(std::make_shared<rtc::RembHandler>(
			[this](unsigned int bitsPerSecond)
			{ m_control.post([this, bitsPerSecond] { handleBitrateRequest(int(bitsPerSecond / 1000)); }); }));

		track->setMediaHandler(packetizer);
		adoptTrack(std::move(track));

		// Creating the channel starts the negotiation, with the track in
		// the offer.
		adoptChannel(m_peerConnection->createDataChannel(k_messageChannelLabel));
	}

	void handleConnected(int64_t now) override { m_rate.start(now); }

	void handleTick(int64_t now) override
	{
		if (m_rate.onTimer(now))
		{
			m_silenceCuts= m_rate.silenceCuts();
			reportTarget();
		}
	}

	PeerCounters ownCounters() override
	{
		PeerCounters counters;

		{
			std::lock_guard<std::mutex> lock(m_mediaMutex);
			counters.framesSent= m_framesSent;
		}

		counters.keyframesRequested= m_keyframeRequests.load();
		return counters;
	}

	void releaseMedia() override {}

	void handleKeyframeRequest()
	{
		if (state() != LinkState::connected)
		{
			return;
		}

		const int64_t now= nowMicros();

		m_keyframeRequests++;

		if (m_hasAskedForKeyframe && now - m_lastKeyframeNeededMicros < k_keyframeNeededGapMicros)
		{
			return;
		}

		m_hasAskedForKeyframe= true;
		m_lastKeyframeNeededMicros= now;

		callOwner(
			[this]
			{
				if (m_callbacks.onKeyframeNeeded)
				{
					m_callbacks.onKeyframeNeeded();
				}
			});
	}

	void handleBitrateRequest(int kbps)
	{
		if (state() == LinkState::connected && m_rate.onRequest(kbps, nowMicros()))
		{
			reportTarget();
		}
	}

	void reportTarget()
	{
		const int kbps= m_rate.targetKbps();

		m_targetKbps= kbps;

		callOwner(
			[this, kbps]
			{
				if (m_callbacks.onTargetBitrate)
				{
					m_callbacks.onTargetBitrate(kbps);
				}
			});
	}

	const Callbacks m_callbacks;

	// Control thread only
	SenderRate m_rate;
	bool m_hasAskedForKeyframe= false;
	int64_t m_lastKeyframeNeededMicros= 0;

	std::atomic<int> m_targetKbps;
	std::atomic<uint64_t> m_keyframeRequests{0};
	std::atomic<uint64_t> m_silenceCuts{0};

	// Under the media lock
	bool m_hasSentFrame= false;
	int64_t m_firstSendMicros= 0;
	uint64_t m_lastTicks= 0;
	uint64_t m_framesSent= 0;
	mutable RateMeter m_sendMeter;
};

std::unique_ptr<SenderLink> createSenderLink(std::unique_ptr<ISignaling> signaling, const std::string& lobbyCode,
											 const LinkSettings& settings, SenderLink::Callbacks callbacks,
											 uint32_t protocolVersion)
{
	auto link= std::make_unique<SenderLinkImpl>(std::move(signaling), settings, std::move(callbacks), protocolVersion);
	link->join(lobbyCode);
	return link;
}
} // namespace detail

std::unique_ptr<SenderLink> SenderLink::create(std::unique_ptr<ISignaling> signaling, const std::string& lobbyCode,
											   const LinkSettings& settings, Callbacks callbacks)
{
	return detail::createSenderLink(std::move(signaling), lobbyCode, settings, std::move(callbacks),
									k_linkProtocolVersion);
}

SenderDiagnostics getSenderDiagnostics(const SenderLink& link)
{
	SenderDiagnostics diagnostics;

	if (const auto* impl= dynamic_cast<const detail::SenderLinkImpl*>(&link))
	{
		diagnostics.silenceCuts= impl->silenceCuts();
	}

	return diagnostics;
}
} // namespace mikantap
