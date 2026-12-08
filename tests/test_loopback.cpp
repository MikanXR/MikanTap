#include "Check.h"
#include "H264Bitstream.h"
#include "InMemorySignaling.h"
#include "LinkDiagnostics.h"
#include "LinkInternal.h"
#include "TapLink.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace mikantap;

// A sending end and a receiving end in one process, met through a lobby that
// lives in the process, over the machine's own addresses with no servers.

namespace
{
constexpr int k_fps= 60;
constexpr int k_connectTimeoutMs= 20000;
constexpr int k_endTimeoutMs= 10000;

LinkSettings makeSettings(const std::string& displayName, const std::string& streamFormat= std::string())
{
	LinkSettings settings;

	settings.useLobbyIceServers= false;
	settings.displayName= displayName;
	settings.streamFormat= streamFormat;
	return settings;
}

// One frame's worth of bytes shaped as an access unit: a start code, a slice
// header byte, then filler with no zero byte in it, so nothing in the filler
// reads as a start code.
std::vector<uint8_t> makeAccessUnit(uint32_t frameIndex, bool isKeyframe)
{
	const size_t fillerBytes= isKeyframe ? 20000 : 5000;
	std::vector<uint8_t> accessUnit= {0, 0, 0, 1, uint8_t(isKeyframe ? 0x65 : 0x61)};
	uint32_t state= frameIndex * 2654435761u + 1u;

	for (size_t index= 0; index < fillerBytes; index++)
	{
		state^= state << 13;
		state^= state >> 17;
		state^= state << 5;
		accessUnit.push_back(uint8_t(state % 255 + 1));
	}

	return accessUnit;
}

struct ReceivedFrame
{
	ReceivedFrameInfo info;
	// Whether the slice that arrived is byte for byte the slice that was sent
	bool isIntact= false;
};

// The receiving end and everything its callbacks record
struct Receiver
{
	std::mutex mutex;
	std::string lobbyCode;
	std::string tapName;
	bool isTapWaiting= false;
	std::vector<LinkState> states;
	std::vector<std::string> messages;
	std::vector<ReceivedFrame> frames;
	// What to do when a tap shows up
	enum class Answer
	{
		none,
		accept,
		reject,
	};
	Answer answer= Answer::accept;
	std::string rejectReason;
	std::string streamFormat;
	// A secret makes the lobby a held one, opened under heldCode when it has one.
	std::string holdSecret;
	std::string heldCode;
	std::unique_ptr<ReceiverLink> link;

	void open(InMemorySignalingHub& hub, const ReceiverTestHooks* hooks= nullptr,
			  uint32_t protocolVersion= k_linkProtocolVersion)
	{
		ReceiverLink::Callbacks callbacks;

		callbacks.onLobbyReady= [this](const std::string& code)
		{
			std::lock_guard<std::mutex> lock(mutex);
			lobbyCode= code;
		};

		callbacks.onTapWaiting= [this](const std::string& displayName)
		{
			Answer chosen;

			{
				std::lock_guard<std::mutex> lock(mutex);
				tapName= displayName;
				isTapWaiting= true;
				chosen= answer;
			}

			// Answering from inside the callback has to work.
			if (chosen == Answer::accept)
			{
				link->accept();
			}
			else if (chosen == Answer::reject)
			{
				link->reject(rejectReason);
			}
		};

		callbacks.onStateChanged= [this](LinkState state)
		{
			std::lock_guard<std::mutex> lock(mutex);
			states.push_back(state);
		};

		callbacks.onMessage= [this](const std::string& message)
		{
			std::lock_guard<std::mutex> lock(mutex);
			messages.push_back(message);
		};

		callbacks.onFrame= [this](const uint8_t* accessUnit, size_t size, const ReceivedFrameInfo& info)
		{
			ReceivedFrame frame;
			frame.info= info;

			const std::vector<uint8_t> sent= makeAccessUnit(info.frameIndex, info.isKeyframe);

			for (const NalUnit& unit : splitAnnexB(accessUnit, size))
			{
				if (unit.type() == k_nalSlice || unit.type() == k_nalIdrSlice)
				{
					frame.isIntact=
						unit.size == sent.size() - 4 && std::memcmp(unit.data, sent.data() + 4, unit.size) == 0;
				}
			}

			std::lock_guard<std::mutex> lock(mutex);
			frames.push_back(frame);
		};

		LinkSettings settings= makeSettings("editor", streamFormat);
		settings.holdSecret= holdSecret;
		settings.heldCode= heldCode;

		link= detail::createReceiverLink(hub.createMember(), settings, std::move(callbacks), hooks, protocolVersion);
	}

	std::string waitForLobbyCode()
	{
		waitFor(
			[this]
			{
				std::lock_guard<std::mutex> lock(mutex);
				return !lobbyCode.empty();
			},
			5000);

		std::lock_guard<std::mutex> lock(mutex);
		return lobbyCode;
	}

	size_t frameCount()
	{
		std::lock_guard<std::mutex> lock(mutex);
		return frames.size();
	}
};

struct Sender
{
	std::mutex mutex;
	std::vector<LinkState> states;
	std::vector<std::string> messages;
	std::vector<int> targets;
	std::atomic<bool> isKeyframeNeeded{false};
	std::atomic<int> keyframeCallbacks{0};
	std::string streamFormat;
	int connectTimeoutMs= 30000;
	std::unique_ptr<SenderLink> link;

	void join(InMemorySignalingHub& hub, const std::string& lobbyCode, uint32_t protocolVersion= k_linkProtocolVersion)
	{
		SenderLink::Callbacks callbacks;

		callbacks.onStateChanged= [this](LinkState state)
		{
			std::lock_guard<std::mutex> lock(mutex);
			states.push_back(state);
		};

		callbacks.onMessage= [this](const std::string& message)
		{
			std::lock_guard<std::mutex> lock(mutex);
			messages.push_back(message);
		};

		callbacks.onKeyframeNeeded= [this]
		{
			isKeyframeNeeded= true;
			keyframeCallbacks++;
		};

		callbacks.onTargetBitrate= [this](int kbps)
		{
			std::lock_guard<std::mutex> lock(mutex);
			targets.push_back(kbps);
		};

		LinkSettings settings= makeSettings("tap", streamFormat);
		settings.connectTimeoutMs= connectTimeoutMs;

		link= detail::createSenderLink(hub.createMember(), lobbyCode, settings, std::move(callbacks), protocolVersion);
	}

	// Sends frames at the frame rate, the first a keyframe and another
	// whenever the link asks for one.
	void sendFrames(uint32_t firstIndex, uint32_t count)
	{
		const auto start= std::chrono::steady_clock::now();

		for (uint32_t offset= 0; offset < count; offset++)
		{
			std::this_thread::sleep_until(start + std::chrono::microseconds(int64_t(offset) * 1000000 / k_fps));

			const uint32_t frameIndex= firstIndex + offset;
			const bool isKeyframe= isKeyframeNeeded.exchange(false) || frameIndex == 0;
			const std::vector<uint8_t> accessUnit= makeAccessUnit(frameIndex, isKeyframe);

			link->sendFrame(accessUnit.data(), accessUnit.size(), frameIndex, isKeyframe);
		}
	}
};

bool waitForState(const SenderLink& link, LinkState state, int timeoutMs)
{
	return waitFor([&link, state] { return link.getStats().state == state; }, timeoutMs);
}

bool waitForState(const ReceiverLink& link, LinkState state, int timeoutMs)
{
	return waitFor([&link, state] { return link.getStats().state == state; }, timeoutMs);
}

void testConnectAndStream()
{
	std::printf("connect, 300 frames, a message each way\n");

	InMemorySignalingHub hub;
	Receiver receiver;
	Sender sender;

	// The receiving end holds its answer back for a moment, to see what
	// happens before it.
	receiver.answer= Receiver::Answer::none;
	receiver.open(hub);

	const std::string lobbyCode= receiver.waitForLobbyCode();
	CHECK(lobbyCode.size() == 8);

	sender.join(hub, lobbyCode);

	CHECK(waitFor(
		[&receiver]
		{
			std::lock_guard<std::mutex> lock(receiver.mutex);
			return receiver.isTapWaiting;
		},
		5000));

	{
		std::lock_guard<std::mutex> lock(receiver.mutex);
		CHECK(receiver.tapName == "tap");
	}

	// Until the tap is accepted nothing of it is: the sending end has
	// offered and waits, and the receiving end has not moved.
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
	CHECK(receiver.link->getStats().state == LinkState::waiting);
	CHECK(sender.link->getStats().state == LinkState::connecting);
	CHECK(sender.link->getStats().isAwaitingAccept);
	CHECK(!receiver.link->getStats().isAwaitingAccept);
	CHECK(!sender.link->sendMessage("too early"));

	receiver.link->accept();

	CHECK(waitForState(*sender.link, LinkState::connected, k_connectTimeoutMs));
	CHECK(waitForState(*receiver.link, LinkState::connected, k_connectTimeoutMs));
	CHECK(!sender.link->getStats().isAwaitingAccept);

	{
		const LinkStats senderStats= sender.link->getStats();
		const LinkStats receiverStats= receiver.link->getStats();

		CHECK(!senderStats.isRelayed && !receiverStats.isRelayed);
		CHECK(!senderStats.localAddress.empty() && !senderStats.remoteAddress.empty());
		CHECK(!receiverStats.localAddress.empty() && !receiverStats.remoteAddress.empty());
		CHECK(senderStats.endReason.empty() && receiverStats.endReason.empty());
	}

	// A message each way, and none that claims to be the link's own
	CHECK(sender.link->sendMessage("{\"from\":\"tap\"}"));
	CHECK(receiver.link->sendMessage("{\"from\":\"editor\"}"));
	CHECK(!sender.link->sendMessage(std::string("\x1Elink bye")));

	// The stream keeps running past the 300 frames that are judged, so the
	// figures read below are those of a link in use.
	std::atomic<bool> isSending{true};

	std::thread flow(
		[&sender, &isSending]
		{
			sender.sendFrames(0, 300);

			for (uint32_t frameIndex= 300; isSending; frameIndex+= 6)
			{
				sender.sendFrames(frameIndex, 6);
			}
		});

	CHECK(waitFor([&receiver] { return receiver.frameCount() >= 300; }, 15000));

	{
		std::lock_guard<std::mutex> lock(receiver.mutex);

		bool isInOrder= receiver.frames.size() >= 300;
		bool areAllShowable= true;
		bool areAllIntact= true;
		bool areSendTimesRising= true;

		for (size_t index= 0; index < receiver.frames.size(); index++)
		{
			const ReceivedFrame& frame= receiver.frames[index];

			isInOrder= isInOrder && frame.info.frameIndex == index;
			areAllShowable= areAllShowable && frame.info.isShowable;
			areAllIntact= areAllIntact && frame.isIntact;
			areSendTimesRising= areSendTimesRising
								&& (index == 0 || frame.info.sendMicros > receiver.frames[index - 1].info.sendMicros);
		}

		CHECK(isInOrder);
		CHECK(areAllShowable);
		CHECK(areAllIntact);
		CHECK(areSendTimesRising);
		CHECK(!receiver.frames.empty() && receiver.frames[0].info.isKeyframe);
		CHECK(receiver.frames.size() > 1 && !receiver.frames[1].info.isKeyframe);
	}

	CHECK(waitFor(
		[&receiver]
		{
			std::lock_guard<std::mutex> lock(receiver.mutex);
			return !receiver.messages.empty();
		},
		5000));

	CHECK(waitFor(
		[&sender]
		{
			std::lock_guard<std::mutex> lock(sender.mutex);
			return !sender.messages.empty();
		},
		5000));

	{
		std::lock_guard<std::mutex> lock(receiver.mutex);
		CHECK(receiver.messages == std::vector<std::string>{"{\"from\":\"tap\"}"});
	}

	{
		std::lock_guard<std::mutex> lock(sender.mutex);
		CHECK(sender.messages == std::vector<std::string>{"{\"from\":\"editor\"}"});
		// The receiving end's rate requests reached the owner.
		CHECK(!sender.targets.empty());
	}

	// The counters each end only knows from the other arrive with the ping.
	CHECK(waitFor(
		[&sender, &receiver]
		{
			const LinkStats senderStats= sender.link->getStats();
			const LinkStats receiverStats= receiver.link->getStats();

			return senderStats.framesReceived >= 300 && receiverStats.framesSent >= 300 && senderStats.roundTripMs > 0.0
				   && receiverStats.roundTripMs > 0.0;
		},
		5000));

	{
		const LinkStats senderStats= sender.link->getStats();
		const LinkStats receiverStats= receiver.link->getStats();
		const ReceiverDiagnostics diagnostics= getReceiverDiagnostics(*receiver.link);

		CHECK(senderStats.framesSent >= 300);
		CHECK(receiverStats.framesReceived >= 300);
		CHECK(senderStats.framesUnshowable == 0 && receiverStats.framesUnshowable == 0);
		CHECK(senderStats.keyframesRequested == 0 && receiverStats.keyframesRequested == 0);
		CHECK(sender.keyframeCallbacks == 0);
		// The rate has grown from where it started, and both ends know it.
		CHECK(senderStats.targetKbps > LinkSettings().startKbps);
		CHECK(receiverStats.targetKbps > LinkSettings().startKbps);
		CHECK(!senderStats.isAtFloor && !receiverStats.isAtFloor);
		CHECK(senderStats.actualKbps > 500 && receiverStats.actualKbps > 500);
		CHECK(senderStats.roundTripMs < 1000.0 && receiverStats.roundTripMs < 1000.0);

		CHECK(diagnostics.packetsReceived > 300);
		CHECK(diagnostics.packetsGivenUp == 0);
		CHECK(diagnostics.framesDamaged == 0 && diagnostics.framesUntagged == 0 && diagnostics.framesLate == 0);
		// Every frame was timed from the arrival of its own packets.
		CHECK(diagnostics.framesWithoutArrivalTime == 0);
		CHECK(diagnostics.rateBackoffs == 0);
	}

	isSending= false;
	flow.join();

	// One end closing ends the other, with a reason.
	sender.link->close();

	CHECK(waitForState(*sender.link, LinkState::ended, k_endTimeoutMs));
	CHECK(waitForState(*receiver.link, LinkState::ended, k_endTimeoutMs));
	CHECK(!receiver.link->getStats().endReason.empty());
	CHECK(!sender.link->sendMessage("too late"));

	{
		std::lock_guard<std::mutex> lock(receiver.mutex);
		CHECK(
			(receiver.states == std::vector<LinkState>{LinkState::connecting, LinkState::connected, LinkState::ended}));
	}

	{
		// Nothing is called back once the owner has closed the link.
		std::lock_guard<std::mutex> lock(sender.mutex);
		CHECK((sender.states == std::vector<LinkState>{LinkState::connecting, LinkState::connected}));
	}
}

void testVersionMismatch()
{
	std::printf("version mismatch\n");

	InMemorySignalingHub hub;
	Receiver receiver;
	Sender sender;

	receiver.open(hub);
	sender.join(hub, receiver.waitForLobbyCode(), k_linkProtocolVersion + 1);

	CHECK(waitForState(*sender.link, LinkState::ended, k_endTimeoutMs));
	CHECK(waitForState(*receiver.link, LinkState::ended, k_endTimeoutMs));

	const std::string own= "version " + std::to_string(k_linkProtocolVersion);
	const std::string other= "version " + std::to_string(k_linkProtocolVersion + 1);
	const std::string senderReason= sender.link->getStats().endReason;
	const std::string receiverReason= receiver.link->getStats().endReason;

	std::printf("  sender: %s\n  receiver: %s\n", senderReason.c_str(), receiverReason.c_str());

	// Each end names both versions.
	CHECK(senderReason.find(own) != std::string::npos && senderReason.find(other) != std::string::npos);
	CHECK(receiverReason.find(own) != std::string::npos && receiverReason.find(other) != std::string::npos);

	std::lock_guard<std::mutex> lock(receiver.mutex);
	CHECK(!receiver.isTapWaiting);
	CHECK(receiver.states == std::vector<LinkState>{LinkState::ended});
}

// Two ends that name different stream formats end as two versions do. An
// empty name is a name like any other, so it matches only an empty name.
void testStreamFormatMismatch(const std::string& senderFormat, const std::string& receiverFormat)
{
	std::printf("stream format mismatch: \"%s\" and \"%s\"\n", senderFormat.c_str(), receiverFormat.c_str());

	InMemorySignalingHub hub;
	Receiver receiver;
	Sender sender;

	receiver.streamFormat= receiverFormat;
	sender.streamFormat= senderFormat;
	receiver.open(hub);
	sender.join(hub, receiver.waitForLobbyCode());

	CHECK(waitForState(*sender.link, LinkState::ended, k_endTimeoutMs));
	CHECK(waitForState(*receiver.link, LinkState::ended, k_endTimeoutMs));

	const std::string senderQuoted= "\"" + senderFormat + "\"";
	const std::string receiverQuoted= "\"" + receiverFormat + "\"";
	const std::string senderReason= sender.link->getStats().endReason;
	const std::string receiverReason= receiver.link->getStats().endReason;

	std::printf("  sender: %s\n  receiver: %s\n", senderReason.c_str(), receiverReason.c_str());

	// Each end quotes both names.
	CHECK(senderReason.find(senderQuoted) != std::string::npos
		  && senderReason.find(receiverQuoted) != std::string::npos);
	CHECK(receiverReason.find(senderQuoted) != std::string::npos
		  && receiverReason.find(receiverQuoted) != std::string::npos);

	std::lock_guard<std::mutex> lock(receiver.mutex);
	CHECK(!receiver.isTapWaiting);
	CHECK(receiver.states == std::vector<LinkState>{LinkState::ended});
}

// Two ends that name the same stream format connect.
void testStreamFormatMatch()
{
	std::printf("stream format match\n");

	InMemorySignalingHub hub;
	Receiver receiver;
	Sender sender;

	receiver.streamFormat= "format-a";
	sender.streamFormat= "format-a";
	receiver.open(hub);
	sender.join(hub, receiver.waitForLobbyCode());

	CHECK(waitForState(*sender.link, LinkState::connected, k_connectTimeoutMs));
	CHECK(waitForState(*receiver.link, LinkState::connected, k_connectTimeoutMs));

	std::lock_guard<std::mutex> lock(receiver.mutex);
	CHECK(receiver.tapName == "tap");
}

// An owner that asks for a keyframe gets one, and every frame from the asking
// to the keyframe is marked as not to be shown.
void testOwnerKeyframeRequest()
{
	std::printf("keyframe at the owner's request\n");

	InMemorySignalingHub hub;
	Receiver receiver;
	Sender sender;

	receiver.open(hub);
	sender.join(hub, receiver.waitForLobbyCode());

	CHECK(waitForState(*sender.link, LinkState::connected, k_connectTimeoutMs));
	CHECK(waitForState(*receiver.link, LinkState::connected, k_connectTimeoutMs));

	const uint32_t before= 60;
	const uint32_t after= 120;

	sender.sendFrames(0, before);
	CHECK(waitFor([&] { return receiver.frameCount() == before; }, 5000));
	CHECK(sender.keyframeCallbacks.load() == 0);

	receiver.link->requestKeyframe();
	sender.sendFrames(before, after);
	CHECK(waitFor([&] { return receiver.frameCount() == before + after; }, 5000));

	CHECK(sender.keyframeCallbacks.load() >= 1);
	CHECK(receiver.link->getStats().keyframesRequested >= 1);

	std::lock_guard<std::mutex> lock(receiver.mutex);
	size_t keyframeAt= 0;

	for (size_t index= before; index < receiver.frames.size(); index++)
	{
		if (receiver.frames[index].info.isKeyframe)
		{
			keyframeAt= index;
			break;
		}
	}

	std::printf("  asked after frame %u, keyframe at frame %zu\n", before - 1, keyframeAt);

	// The sender hears of the request a frame or more later, so some
	// frames come before the keyframe, and none of them is to be shown.
	CHECK(keyframeAt > before);

	for (size_t index= 0; index < receiver.frames.size(); index++)
	{
		const bool isHeldBack= index >= before && index < keyframeAt;

		CHECK(receiver.frames[index].info.isShowable == !isHeldBack);
		CHECK(receiver.frames[index].isIntact);
	}
}

void testReject()
{
	std::printf("reject\n");

	InMemorySignalingHub hub;
	Receiver receiver;
	Sender sender;

	receiver.answer= Receiver::Answer::reject;
	receiver.rejectReason= "this editor already has a tap";
	receiver.open(hub);
	sender.join(hub, receiver.waitForLobbyCode());

	CHECK(waitForState(*sender.link, LinkState::ended, k_endTimeoutMs));
	CHECK(waitForState(*receiver.link, LinkState::ended, k_endTimeoutMs));

	// The tap sees the reason as it was given.
	CHECK(sender.link->getStats().endReason == receiver.rejectReason);
	CHECK(receiver.link->getStats().endReason.find(receiver.rejectReason) != std::string::npos);

	std::lock_guard<std::mutex> lock(sender.mutex);
	CHECK(!sender.states.empty() && sender.states.back() == LinkState::ended);
}

void testSlowAnswer()
{
	std::printf("an answer that takes longer than the time to connect\n");

	InMemorySignalingHub hub;
	Receiver receiver;
	Sender sender;

	receiver.answer= Receiver::Answer::none;
	receiver.open(hub);

	sender.connectTimeoutMs= 1000;
	sender.join(hub, receiver.waitForLobbyCode());

	CHECK(waitFor(
		[&receiver]
		{
			std::lock_guard<std::mutex> lock(receiver.mutex);
			return receiver.isTapWaiting;
		},
		5000));

	// The person at the editor takes their time. The tap's time to connect
	// has not started, so it is still there when the answer comes.
	std::this_thread::sleep_for(std::chrono::milliseconds(2500));
	CHECK(sender.link->getStats().state == LinkState::connecting);

	receiver.link->accept();

	CHECK(waitForState(*sender.link, LinkState::connected, k_connectTimeoutMs));
	CHECK(waitForState(*receiver.link, LinkState::connected, k_connectTimeoutMs));
}

void testLossyLink()
{
	std::printf("1 percent of packets dropped\n");

	InMemorySignalingHub hub;
	Receiver receiver;
	Sender sender;
	ReceiverTestHooks hooks;

	hooks.dropPercent= 1.0;
	receiver.open(hub, &hooks);
	sender.join(hub, receiver.waitForLobbyCode());

	CHECK(waitForState(*sender.link, LinkState::connected, k_connectTimeoutMs));
	CHECK(waitForState(*receiver.link, LinkState::connected, k_connectTimeoutMs));

	// A packet lost from the very last frame is only missed when a later
	// packet arrives, so the stream runs on a little past the 300 frames
	// that are judged.
	std::atomic<bool> isSending{true};

	std::thread flow(
		[&sender, &isSending]
		{
			sender.sendFrames(0, 300);

			for (uint32_t frameIndex= 300; isSending; frameIndex+= 6)
			{
				sender.sendFrames(frameIndex, 6);
			}
		});

	CHECK(waitFor([&receiver] { return receiver.frameCount() >= 300; }, 15000));

	// The run has settled: every frame of the 300 is in.
	const ReceiverDiagnostics diagnostics= getReceiverDiagnostics(*receiver.link);

	{
		std::lock_guard<std::mutex> lock(receiver.mutex);

		bool isInOrder= receiver.frames.size() >= 300;
		bool areAllShowable= true;
		bool areAllIntact= true;

		for (size_t index= 0; index < receiver.frames.size(); index++)
		{
			const ReceivedFrame& frame= receiver.frames[index];

			isInOrder= isInOrder && frame.info.frameIndex == index;
			areAllShowable= areAllShowable && frame.info.isShowable;
			areAllIntact= areAllIntact && frame.isIntact;
		}

		CHECK(isInOrder);
		CHECK(areAllShowable);
		CHECK(areAllIntact);
	}

	std::printf("  %llu of %llu packets dropped, %llu given up\n",
				(unsigned long long)diagnostics.packetsDroppedByHooks,
				(unsigned long long)diagnostics.packetsSeenByHooks, (unsigned long long)diagnostics.packetsGivenUp);

	// Packets really were lost, and every one came back.
	CHECK(diagnostics.packetsDroppedByHooks > 0);
	// The packets sent again were told apart from the stream's own.
	CHECK(diagnostics.packetsRetransmitted > 0);
	CHECK(diagnostics.packetsRetransmitted <= diagnostics.packetsDroppedByHooks + 5);
	CHECK(diagnostics.framesWithoutArrivalTime == 0);
	CHECK(diagnostics.packetsGivenUp == 0);
	CHECK(diagnostics.framesDamaged == 0);
	CHECK(receiver.link->getStats().framesUnshowable == 0);
	CHECK(receiver.link->getStats().keyframesRequested == 0);

	// The receiving end goes away while frames are still arriving and its
	// callbacks are in flight.
	receiver.link.reset();
	CHECK(waitForState(*sender.link, LinkState::ended, k_endTimeoutMs));

	isSending= false;
	flow.join();
}

void testHeldLobby()
{
	std::printf("a held lobby: the same code again, a tap that came early, a hold that ran out\n");

	const std::string secret(64, 'a');
	const std::string otherSecret(64, 'b');
	InMemorySignalingHub hub;
	std::string code;

	{
		Receiver first;
		Receiver plain;

		first.holdSecret= secret;
		first.open(hub);
		plain.open(hub);

		code= first.waitForLobbyCode();
		CHECK(code.size() == 8);
		CHECK(first.link->getStats().isLobbyHeld);

		CHECK(plain.waitForLobbyCode().size() == 8);
		CHECK(!plain.link->getStats().isLobbyHeld);
	}

	// The editor is gone. A tap that comes for the code is told to wait, where
	// a tap with a code no lobby has is told nothing it can act on.
	{
		Sender early;
		Sender lost;

		early.join(hub, code);
		lost.join(hub, "ZZZZZZZZ");
		CHECK(waitForState(*early.link, LinkState::ended, k_endTimeoutMs));
		CHECK(waitForState(*lost.link, LinkState::ended, k_endTimeoutMs));
		CHECK(early.link->getStats().endKind == LinkEndKind::ownerAway);
		CHECK(lost.link->getStats().endKind == LinkEndKind::other);
	}

	// Another secret is given a code of its own, and takes nothing.
	{
		Receiver stranger;

		stranger.holdSecret= otherSecret;
		stranger.heldCode= code;
		stranger.open(hub);

		const std::string strangersCode= stranger.waitForLobbyCode();

		CHECK(strangersCode.size() == 8 && strangersCode != code);
		CHECK(stranger.link->getStats().isLobbyHeld);
	}

	// The secret that held the code opens it again, and the tap gets in.
	{
		Receiver again;
		Sender sender;

		again.holdSecret= secret;
		again.heldCode= code;
		again.open(hub);
		CHECK(again.waitForLobbyCode() == code);
		CHECK(again.link->getStats().isLobbyHeld);

		sender.join(hub, code);
		CHECK(waitForState(*sender.link, LinkState::connected, k_connectTimeoutMs));
		CHECK(waitForState(*again.link, LinkState::connected, k_connectTimeoutMs));
		CHECK(sender.link->getStats().isLobbyHeld);
		CHECK(sender.link->getStats().endKind == LinkEndKind::none);

		sender.sendFrames(0, 30);
		CHECK(waitFor([&again] { return again.frameCount() >= 20; }, 5000));
	}

	// A hold that ran out costs a new code and nothing else.
	hub.lapseHold(code);

	{
		Receiver late;

		late.holdSecret= secret;
		late.heldCode= code;
		late.open(hub);

		const std::string freshCode= late.waitForLobbyCode();

		CHECK(freshCode.size() == 8 && freshCode != code);
		CHECK(late.link->getStats().isLobbyHeld);
	}

	// A secret that is not one ends the link, with no lobby made.
	{
		Receiver bad;

		bad.holdSecret= "not a secret";
		bad.open(hub);
		CHECK(waitForState(*bad.link, LinkState::ended, k_endTimeoutMs));
		CHECK(bad.link->getStats().endKind == LinkEndKind::other);
	}
}
} // namespace

int main()
{
	testConnectAndStream();
	testVersionMismatch();
	testStreamFormatMismatch("format-a", "format-b");
	testStreamFormatMismatch("format-a", "");
	testStreamFormatMatch();
	testOwnerKeyframeRequest();
	testReject();
	testSlowAnswer();
	testLossyLink();
	testHeldLobby();
	return finishTests("test_loopback");
}
