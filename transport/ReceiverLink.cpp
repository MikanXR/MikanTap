#include "ArrivalTimes.h"
#include "Clock.h"
#include "H264Bitstream.h"
#include "LinkBase.h"
#include "LinkDiagnostics.h"
#include "LinkEmulator.h"
#include "LinkInternal.h"
#include "LossInjector.h"
#include "RateController.h"
#include "ReorderBuffer.h"
#include "RtpBytes.h"
#include "TapLink.h"

#include <rtc/rtc.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>

#include <timeapi.h>
#endif

namespace mikantap
{
namespace detail
{
namespace
{
// How long a packet may stay missing before the stream moves on
// without it, how long before it is asked for again, and how often
// that request is repeated
constexpr int k_reorderHoldMs= 100;
constexpr int k_nackDelayMs= 5;
constexpr int k_nackRepeatMs= 30;

// While frames are being held back, a keyframe is asked for again no
// faster than this.
constexpr int64_t k_keyframeRequestGapMicros= 100000;

// How long the media thread sleeps with no packet arriving: short
// while a packet is held or missing, so a retransmission request or a
// give-up comes due on time, and long when there is nothing to time.
constexpr auto k_busyWait= std::chrono::milliseconds(2);
constexpr auto k_idleWait= std::chrono::milliseconds(50);

struct ArrivedPacket
{
	rtc::message_ptr packet;
	int64_t arrivalMicros= 0;
	// It came as a retransmission, not on the stream itself.
	bool isRetransmission= false;
};

// The sequence numbers of the packets that came as retransmissions
// in the batch of packets now passing down the track's handler
// chain. The handlers of one track run one after another on one
// thread, so the handler that writes this and the one that reads it
// never do so at once.
struct RetransmissionNotes
{
	std::vector<uint16_t> sequences;
};

// Sits where incoming packets pass before the RTCP session, which
// turns each retransmission into the packet it repeats and so hides
// which packets were sent twice. A retransmission is a packet of the
// retransmission stream, and carries the number of the packet it
// repeats in the first two bytes after its header.
class RetransmissionMarker final : public rtc::MediaHandler
{
public:
	explicit RetransmissionMarker(std::shared_ptr<RetransmissionNotes> notes)
		: m_notes(std::move(notes))
	{
	}

	void incoming(rtc::message_vector& messages, const rtc::message_callback&) override
	{
		for (const auto& message : messages)
		{
			if (!message || !isRtpPacket(*message) || rtpSsrc(*message) != k_rtxSsrc)
			{
				continue;
			}

			const size_t payloadOffset= rtpHeaderSize(*message);

			if (message->size() >= payloadOffset + 2)
			{
				m_notes->sequences.push_back(uint16_t((uint16_t(uint8_t((*message)[payloadOffset])) << 8)
													  | uint8_t((*message)[payloadOffset + 1])));
			}
		}
	}

private:
	const std::shared_ptr<RetransmissionNotes> m_notes;
};

// Where video packets wait between the track's thread, which takes
// them off the wire, and the media thread, which does the rest.
struct PacketInbox
{
	std::mutex mutex;
	std::condition_variable condition;
	std::deque<ArrivedPacket> packets;
	// How the media thread sends RTCP back through the track. Set
	// with the first packet.
	rtc::message_callback send;
	bool isStopping= false;
	std::atomic<uint64_t> packetsReceived{0};
	std::atomic<uint64_t> packetsRetransmitted{0};
};

// The head of the track's handler chain, and so the last to see an
// incoming packet. It stamps each video packet with its arrival time
// and moves it to the inbox, which leaves the track itself nothing
// to deliver.
class PacketTap final : public rtc::MediaHandler
{
public:
	PacketTap(std::shared_ptr<PacketInbox> inbox, std::shared_ptr<RetransmissionNotes> notes)
		: m_inbox(std::move(inbox))
		, m_notes(std::move(notes))
	{
	}

	void incoming(rtc::message_vector& messages, const rtc::message_callback& send) override
	{
		const int64_t now= nowMicros();
		bool hasPackets= false;

		{
			std::lock_guard<std::mutex> lock(m_inbox->mutex);

			if (!m_inbox->send)
			{
				m_inbox->send= send;
			}

			for (auto& message : messages)
			{
				if (message && isRtpPacket(*message))
				{
					const auto noted=
						std::find(m_notes->sequences.begin(), m_notes->sequences.end(), rtpSequence(*message));
					const bool isRetransmission= noted != m_notes->sequences.end();

					if (isRetransmission)
					{
						m_notes->sequences.erase(noted);
						m_inbox->packetsRetransmitted++;
					}

					m_inbox->packets.push_back(ArrivedPacket{std::move(message), now, isRetransmission});
					m_inbox->packetsReceived++;
					hasPackets= true;
				}
			}
		}

		messages.clear();
		// A retransmission the session did not pass on is forgotten.
		m_notes->sequences.clear();

		if (hasPackets)
		{
			m_inbox->condition.notify_one();
		}
	}

private:
	const std::shared_ptr<PacketInbox> m_inbox;
	const std::shared_ptr<RetransmissionNotes> m_notes;
};

#ifdef _WIN32
// Waits of a few milliseconds need the system timer at its finest
// while a link is receiving.
class FineTimer
{
public:
	FineTimer() { timeBeginPeriod(1); }
	~FineTimer() { timeEndPeriod(1); }
};
#else
class FineTimer
{
};
#endif
} // namespace

class ReceiverLinkImpl final : public ReceiverLink, private LinkBase
{
public:
	ReceiverLinkImpl(std::unique_ptr<ISignaling> signaling, const LinkSettings& settings, Callbacks callbacks,
					 const ReceiverTestHooks* testHooks, uint32_t protocolVersion)
		: LinkBase(Role::receiver, std::move(signaling), settings, protocolVersion)
		, m_callbacks(std::move(callbacks))
		, m_hasTestHooks(testHooks != nullptr)
		, m_testHooks(testHooks != nullptr ? *testHooks : ReceiverTestHooks())
		, m_inbox(std::make_shared<PacketInbox>())
		, m_reorderBuffer(k_reorderHoldMs, m_testHooks.disableRetransmission ? -1 : k_nackDelayMs, k_nackRepeatMs)
		, m_rateController(makeRateSettings(settings))
		, m_floorKbps(makeRateSettings(settings).floorKbps)
		, m_targetKbps(makeRateSettings(settings).startKbps)
	{
	}

	~ReceiverLinkImpl() override { shutdown(); }

	void open() { start(std::string()); }

	void accept() override
	{
		m_control.post(
			[this]
			{
				if (state() == LinkState::waiting && m_isTapWaiting && !m_isAnswered)
				{
					m_isAnswered= true;
					beginConnecting();
				}
			});
	}

	void reject(const std::string& reason) override
	{
		m_control.post(
			[this, reason]
			{
				if (state() == LinkState::waiting && m_isTapWaiting && !m_isAnswered)
				{
					m_isAnswered= true;
					sendReject(reason);
					end("the tap was turned away: " + reason);
				}
			});
	}

	// Any thread, the media thread inside onFrame among them. The media
	// thread owns the state this changes, so it only leaves word: the next
	// frame to arrive finds it, and frames arrive all the time.
	void requestKeyframe() override { m_isOwnerKeyframeWanted= true; }

	bool sendMessage(const std::string& message) override { return sendOwnerMessage(message); }

	LinkStats getStats() const override
	{
		LinkStats stats= baseStats();
		const PeerCounters peer= peerCounters();

		stats.targetKbps= m_targetKbps.load();
		stats.isAtFloor= stats.state == LinkState::connected && stats.targetKbps <= m_floorKbps;
		stats.framesSent= peer.framesSent;
		stats.keyframesRequested= m_keyframeRequests.load();

		std::lock_guard<std::mutex> lock(m_frameStatsMutex);
		stats.framesReceived= m_framesReceived;
		stats.framesUnshowable= m_framesUnshowable;
		stats.actualKbps= m_receiveMeter.kbps(nowMicros());
		return stats;
	}

	void close() override { closeFromOwner(); }

	ReceiverDiagnostics diagnostics() const
	{
		ReceiverDiagnostics diagnostics;

		diagnostics.packetsReceived= m_inbox->packetsReceived.load();
		diagnostics.packetsRetransmitted= m_inbox->packetsRetransmitted.load();
		diagnostics.packetsGivenUp= m_reorderBuffer.givenUpPackets();
		diagnostics.reorderReport= m_reorderBuffer.report();
		diagnostics.rateReport= m_rateController.report();
		diagnostics.rateBackoffs= m_rateController.backoffs();
		diagnostics.framesWithoutArrivalTime= m_framesWithoutArrivalTime.load();

		if (m_lossInjector)
		{
			diagnostics.packetsSeenByHooks= m_lossInjector->rtpPackets();
			diagnostics.packetsDroppedByHooks= m_lossInjector->droppedPackets();
			diagnostics.packetsOutOfOrder= m_lossInjector->reorderedPackets();
		}

		if (m_linkEmulator)
		{
			diagnostics.packetsDroppedBySlowLink= m_linkEmulator->droppedPackets();
		}

		std::lock_guard<std::mutex> lock(m_frameStatsMutex);
		diagnostics.framesDamaged= m_framesDamaged;
		diagnostics.framesMissing= m_framesMissing;
		diagnostics.framesUntagged= m_framesUntagged;
		diagnostics.framesLate= m_framesLate;
		return diagnostics;
	}

	bool writeTimeline(const std::string& path) const { return m_rateController.writeTimeline(path); }

private:
	static RateController::Settings makeRateSettings(const LinkSettings& settings)
	{
		RateController::Settings rate;

		rate.floorKbps= std::max(1, settings.floorKbps);
		rate.ceilingKbps= std::max(rate.floorKbps, settings.ceilingKbps);
		rate.startKbps= std::clamp(settings.startKbps, rate.floorKbps, rate.ceilingKbps);
		// A retransmission that would land after its packet has been
		// given up is not worth asking for.
		rate.resendTooLateMs= k_reorderHoldMs;
		return rate;
	}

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
		callOwner(
			[this, &entry]
			{
				if (m_callbacks.onLobbyReady)
				{
					m_callbacks.onLobbyReady(entry.code);
				}
			});
	}

	void handleMemberJoined(uint64_t member) override
	{
		// One tap at a time. A second member is not spoken to.
		if (m_peer != 0)
		{
			return;
		}

		m_peer= member;
		sendHello();
	}

	// Nothing but the hello goes to the tap until the owner accepts it.
	// Its offer and candidates wait until then.
	void handlePeerHello(const std::string& displayName) override
	{
		m_isTapWaiting= true;

		callOwner(
			[this, &displayName]
			{
				if (m_callbacks.onTapWaiting)
				{
					m_callbacks.onTapWaiting(displayName);
				}
			});
	}

	void setupPeerConnection() override
	{
		// Incoming packets run a track's handler chain from its end.
		// First come the handlers that make a good link behave like a bad
		// one, the slow link ahead of the lossy one. Then the marker
		// that notes which packets are retransmissions. Then the RTCP
		// session, which turns a retransmission back into the packet it
		// repeats. Then the tap, which hands every packet to the media
		// thread.
		auto retransmissionNotes= std::make_shared<RetransmissionNotes>();
		auto tap= std::make_shared<PacketTap>(m_inbox, retransmissionNotes);
		auto rtcpSession= std::make_shared<rtc::RtcpReceivingSession>();
		auto retransmissionMarker= std::make_shared<RetransmissionMarker>(retransmissionNotes);

		if (m_hasTestHooks)
		{
			m_lossInjector= std::make_shared<LossInjector>(m_testHooks.dropPercent, m_testHooks.dropSeed);
		}

		if (!m_testHooks.linkKbpsSteps.empty())
		{
			m_linkEmulator= std::make_shared<LinkEmulator>(m_testHooks.linkKbpsSteps, m_testHooks.linkQueueMs);
		}

		// Both callbacks run on a thread of the peer connection's. The
		// handlers have to be on the track before its first packet, so
		// they are set here and not on the control thread. Each is added
		// through the track, which tells it what the stream was
		// negotiated as.
		m_peerConnection->onTrack(
			[this, tap, rtcpSession, retransmissionMarker](std::shared_ptr<rtc::Track> track)
			{
				track->setMediaHandler(tap);
				track->chainMediaHandler(rtcpSession);
				track->chainMediaHandler(retransmissionMarker);

				if (m_lossInjector)
				{
					track->chainMediaHandler(m_lossInjector);
				}

				if (m_linkEmulator)
				{
					track->chainMediaHandler(m_linkEmulator);
				}

				adoptTrack(std::move(track));
			});

		m_peerConnection->onDataChannel(
			[this](std::shared_ptr<rtc::DataChannel> channel)
			{
				if (channel->label() == k_messageChannelLabel)
				{
					adoptChannel(std::move(channel));
				}
			});

		m_mediaThread= std::thread([this] { runMedia(); });
	}

	void handleConnected(int64_t) override {}

	void handleTick(int64_t now) override
	{
		// The count of packets that arrived and the count that had to be
		// asked for or given up, from which the controller reads loss.
		const uint32_t targetBps=
			m_rateController.tick(now, m_inbox->packetsReceived.load(), m_reorderBuffer.lostPackets());

		m_targetKbps= int(targetBps / 1000);
		m_reorderBuffer.setRequestsEnabled(!m_rateController.areResendsUseless());

		std::lock_guard<std::mutex> lock(m_mediaMutex);

		if (m_track && m_track->isOpen())
		{
			try
			{
				m_track->requestBitrate(targetBps);
			}
			catch (const std::exception&)
			{
			}
		}
	}

	PeerCounters ownCounters() override
	{
		PeerCounters counters;

		counters.keyframesRequested= m_keyframeRequests.load();

		std::lock_guard<std::mutex> lock(m_frameStatsMutex);
		counters.framesReceived= m_framesReceived;
		counters.framesUnshowable= m_framesUnshowable;
		return counters;
	}

	void releaseMedia() override
	{
		{
			std::lock_guard<std::mutex> lock(m_inbox->mutex);
			m_inbox->isStopping= true;
		}

		m_inbox->condition.notify_all();

		// When the owner closes the link from inside onFrame, this waits
		// for that callback to return, which it does: close never waits.
		if (m_mediaThread.joinable())
		{
			m_mediaThread.join();
		}

		std::lock_guard<std::mutex> lock(m_inbox->mutex);
		m_inbox->send= nullptr;
		m_inbox->packets.clear();
	}

	// The media thread. It puts packets back in order, asks for the ones
	// missing, joins them into frames, and hands the frames to the owner.
	// It wakes for every arrival and on a timer between arrivals, so a
	// retransmission that lands between frames is handed on at once and
	// a packet is given up when its time is up, not at the next arrival.
	void runMedia()
	{
		const FineTimer fineTimer;
		// Used only through its base class, outside any track: this
		// thread feeds it and takes the frames it returns.
		const std::shared_ptr<rtc::MediaHandler> depacketizer=
			std::make_shared<rtc::H264RtpDepacketizer>(rtc::NalUnit::Separator::LongStartSequence);
		std::deque<ArrivedPacket> arrived;
		rtc::message_vector released;
		rtc::message_callback send;

		while (true)
		{
			{
				std::unique_lock<std::mutex> lock(m_inbox->mutex);

				if (m_inbox->packets.empty() && !m_inbox->isStopping)
				{
					m_inbox->condition.wait_for(lock, m_reorderBuffer.hasPending() ? k_busyWait : k_idleWait);
				}

				if (m_inbox->isStopping)
				{
					return;
				}

				arrived.swap(m_inbox->packets);
				send= m_inbox->send;
			}

			released.clear();

			for (ArrivedPacket& item : arrived)
			{
				m_arrivalTimes.note(rtpTimestamp(*item.packet), rtpSequence(*item.packet), item.arrivalMicros,
									item.isRetransmission);
				m_reorderBuffer.insert(std::move(item.packet), item.arrivalMicros);
				// Released one at a time, so a packet that came in order
				// is not counted as having waited for the one before it.
				m_reorderBuffer.release(released, item.arrivalMicros);
			}

			arrived.clear();

			const int64_t now= nowMicros();

			m_reorderBuffer.release(released, now);

			if (send)
			{
				if (rtc::message_ptr request= m_reorderBuffer.takeRequest(now))
				{
					send(request);
				}
			}

			if (released.empty())
			{
				continue;
			}

			depacketizer->incoming(released, send);

			for (const rtc::message_ptr& frame : released)
			{
				if (frame && frame->type == rtc::Message::Binary && frame->frameInfo)
				{
					handleFrame(*frame, now);
				}
			}
		}
	}

	// Decides whether one frame may be shown and hands it to the owner.
	//
	// Frames are held back from the first one that is damaged or missing
	// until a keyframe arrives whole, since every frame between the two
	// builds on a picture the decoder does not have. A frame is damaged
	// when a packet was given up since the frame before it. A frame is
	// missing when the frame index skips. The sending end has to number
	// its frames without gaps for that to hold.
	void handleFrame(const rtc::Message& frame, int64_t now)
	{
		const auto* bytes= reinterpret_cast<const uint8_t*>(frame.data());
		const size_t size= frame.size();

		const uint64_t givenUp= m_reorderBuffer.givenUpPackets();
		const bool isDamaged= givenUp != m_lastGivenUp;
		m_lastGivenUp= givenUp;

		int64_t arrivalMicros= now;

		if (!m_arrivalTimes.take(frame.frameInfo->timestamp, arrivalMicros))
		{
			m_framesWithoutArrivalTime++;
		}

		ReceivedFrameInfo info;

		if (!readFrameTag(bytes, size, info.frameIndex, info.sendMicros))
		{
			// The packet that carried the tag was lost, so which frame
			// this is cannot be known. It is not handed on.
			{
				std::lock_guard<std::mutex> lock(m_frameStatsMutex);
				m_framesUntagged++;
				m_framesUnshowable++;
			}

			m_isChainIntact= false;
			sendKeyframeRequest(now);
			return;
		}

		m_rateController.addFrame(info.sendMicros, arrivalMicros, size);

		if (m_hasSeenFrame && info.frameIndex <= m_lastFrameIndex)
		{
			// What is left of a frame already passed over
			std::lock_guard<std::mutex> lock(m_frameStatsMutex);
			m_framesLate++;
			return;
		}

		const uint32_t missing= m_hasSeenFrame ? info.frameIndex - m_lastFrameIndex - 1 : 0;

		m_hasSeenFrame= true;
		m_lastFrameIndex= info.frameIndex;

		// The owner lost its place, so for it the chain is broken here, as
		// it is after a damaged frame. A keyframe mends it either way.
		if (m_isOwnerKeyframeWanted.exchange(false))
		{
			m_isChainIntact= false;
		}

		info.isKeyframe= inspectAccessUnit(bytes, size).hasIdr;
		info.hasPublishedIndex= readPublishedIndex(bytes, size, info.publishedIndex);
		info.isShowable= !isDamaged && (info.isKeyframe || (m_isChainIntact && missing == 0));
		m_isChainIntact= info.isShowable;

		{
			std::lock_guard<std::mutex> lock(m_frameStatsMutex);
			m_framesReceived++;
			m_framesMissing+= missing;
			m_framesDamaged+= isDamaged ? 1 : 0;
			m_framesUnshowable+= missing + (info.isShowable ? 0 : 1);
			m_receiveMeter.add(now, size);
		}

		if (!info.isShowable)
		{
			sendKeyframeRequest(now);
		}

		callOwner(
			[this, bytes, size, &info]
			{
				if (m_callbacks.onFrame)
				{
					m_callbacks.onFrame(bytes, size, info);
				}
			});
	}

	void sendKeyframeRequest(int64_t now)
	{
		if (m_hasRequestedKeyframe && now - m_lastKeyframeRequestMicros < k_keyframeRequestGapMicros)
		{
			return;
		}

		m_hasRequestedKeyframe= true;
		m_lastKeyframeRequestMicros= now;
		m_keyframeRequests++;

		std::lock_guard<std::mutex> lock(m_mediaMutex);

		if (m_track && m_track->isOpen())
		{
			try
			{
				m_track->requestKeyframe();
			}
			catch (const std::exception&)
			{
			}
		}
	}

	const Callbacks m_callbacks;
	const bool m_hasTestHooks;
	const ReceiverTestHooks m_testHooks;

	// Control thread only
	bool m_isTapWaiting= false;
	bool m_isAnswered= false;

	const std::shared_ptr<PacketInbox> m_inbox;
	std::shared_ptr<LossInjector> m_lossInjector;
	std::shared_ptr<LinkEmulator> m_linkEmulator;
	std::thread m_mediaThread;

	// Media thread only, but for the reorder buffer's counters and
	// switch and the rate controller, which guard themselves
	ReorderBuffer m_reorderBuffer;
	RateController m_rateController;
	ArrivalTimes m_arrivalTimes;
	uint64_t m_lastGivenUp= 0;
	bool m_hasSeenFrame= false;
	uint32_t m_lastFrameIndex= 0;
	bool m_isChainIntact= false;
	bool m_hasRequestedKeyframe= false;
	int64_t m_lastKeyframeRequestMicros= 0;

	const int m_floorKbps;
	std::atomic<int> m_targetKbps;
	std::atomic<uint64_t> m_keyframeRequests{0};
	// Set by the owner on any thread, taken by the media thread
	std::atomic<bool> m_isOwnerKeyframeWanted{false};
	std::atomic<uint64_t> m_framesWithoutArrivalTime{0};

	mutable std::mutex m_frameStatsMutex;
	uint64_t m_framesReceived= 0;
	uint64_t m_framesUnshowable= 0;
	uint64_t m_framesDamaged= 0;
	uint64_t m_framesMissing= 0;
	uint64_t m_framesUntagged= 0;
	uint64_t m_framesLate= 0;
	mutable RateMeter m_receiveMeter;
};

std::unique_ptr<ReceiverLink> createReceiverLink(std::unique_ptr<ISignaling> signaling, const LinkSettings& settings,
												 ReceiverLink::Callbacks callbacks, const ReceiverTestHooks* testHooks,
												 uint32_t protocolVersion)
{
	auto link= std::make_unique<ReceiverLinkImpl>(std::move(signaling), settings, std::move(callbacks), testHooks,
												  protocolVersion);
	link->open();
	return link;
}
} // namespace detail

std::unique_ptr<ReceiverLink> ReceiverLink::create(std::unique_ptr<ISignaling> signaling, const LinkSettings& settings,
												   Callbacks callbacks, const ReceiverTestHooks* testHooks)
{
	return detail::createReceiverLink(std::move(signaling), settings, std::move(callbacks), testHooks,
									  k_linkProtocolVersion);
}

ReceiverDiagnostics getReceiverDiagnostics(const ReceiverLink& link)
{
	if (const auto* impl= dynamic_cast<const detail::ReceiverLinkImpl*>(&link))
	{
		return impl->diagnostics();
	}

	return ReceiverDiagnostics();
}

bool writeRateTimeline(const ReceiverLink& link, const std::string& path)
{
	const auto* impl= dynamic_cast<const detail::ReceiverLinkImpl*>(&link);
	return impl != nullptr && impl->writeTimeline(path);
}
} // namespace mikantap
