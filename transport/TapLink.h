#pragma once

#include "Signaling.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// The connection between one tap and one editor: a peer connection set up through
// a lobby, carrying one H.264 video stream from the tap to the editor and one
// message channel both ways.
//
// SenderLink is the tap's end and ReceiverLink the editor's. Neither encodes or
// decodes: frames cross this interface as H.264 access units in Annex B form.
//
// Every callback runs on a thread the link owns, never inside a call the owner
// made into it. A link may be destroyed from any thread but one of its own.

namespace mikantap
{
// The version of everything the two ends must agree on to talk at all: the
// setup messages, the stream's layout, and the message channel. Two ends with
// different versions end the session with a reason and never connect.
constexpr uint32_t k_linkProtocolVersion= 1;

enum class LinkState
{
	// Waiting for the other end in the lobby
	waiting,
	// Setting the peer connection up
	connecting,
	connected,
	// Ended. LinkStats::endReason says why.
	ended,
};

// Why a link ended, where its owner can act on it
enum class LinkEndKind
{
	// The link has not ended
	none,
	other,
	// The tap's end only: the lobby is a held one and the editor has not
	// opened it. The same code can be joined once it has.
	ownerAway,
};

struct LinkStats
{
	LinkState state= LinkState::waiting;
	// True on the sending end from its offer until the editor's answer, which
	// is to say while the person at the editor has yet to accept it
	bool isAwaitingAccept= false;
	std::string endReason;
	LinkEndKind endKind= LinkEndKind::none;
	// True once the lobby is entered and its code is one that stays its
	// owner's. On the editor's end it says the code it gives out will last.
	bool isLobbyHeld= false;
	// True when the stream crosses a TURN relay, false on a direct path
	bool isRelayed= false;
	std::string localAddress;
	std::string remoteAddress;
	// Round trip on the message channel, in milliseconds. 0 until measured.
	double roundTripMs= 0.0;
	// The rate the stream is asked to hold, and the rate measured, in kbps
	int targetKbps= 0;
	int actualKbps= 0;
	// True while the target sits at the floor, so the link is too slow to use
	bool isAtFloor= false;
	uint64_t framesSent= 0;
	uint64_t framesReceived= 0;
	// Frames the receiving end could not show: damaged, missing, or waiting on
	// a keyframe after one that was
	uint64_t framesUnshowable= 0;
	uint64_t keyframesRequested= 0;
};

struct LinkSettings
{
	// Used with whatever servers the lobby gives. May be empty.
	std::vector<IceServer> iceServers;
	// Ask the lobby for its servers, TURN among them, before connecting
	bool useLobbyIceServers= true;
	// Take only a relayed path. For testing the relay.
	bool forceRelay= false;
	// The rate the stream starts at, and the bounds it is held between
	int startKbps= 1000;
	int floorKbps= 300;
	int ceilingKbps= 8000;
	// How long setting the connection up may take once both ends are at it.
	// The time a tap spends waiting to be accepted does not count.
	int connectTimeoutMs= 30000;
	// A name the other end shows for this one
	std::string displayName;
	// What the frames hold, as the layer above the link names it. Both ends
	// send it while setting up, and two ends that name different formats end
	// the session with a reason, as two link versions do.
	std::string streamFormat;
	// The editor's end only. A secret of 64 hexadecimal characters, which the
	// editor keeps and shows no one, makes the lobby a held one: its code
	// stays this secret's between one link and the next. Empty for an
	// ordinary lobby, whose code is new each time.
	std::string holdSecret;
	// The code a held lobby was last given, to open it under again. Empty for
	// the first time. A code that is no longer held is replaced by a new one,
	// which onLobbyReady tells.
	std::string heldCode;
};

// What the receiving end knows about a frame before it is decoded
struct ReceivedFrameInfo
{
	uint32_t frameIndex= 0;
	// The sender's clock when the frame was made, in microseconds. Only
	// differences between frames mean anything on this end.
	int64_t sendMicros= 0;
	bool isKeyframe= false;
	// False from the first damaged or missing frame until the stream has
	// recovered. A decoder still has to be fed these frames, but what it
	// returns for them must not be shown.
	bool isShowable= false;
	// The index the picture was published under at the sending end, when the
	// sender tells it. -1 is a picture published under no index.
	bool hasPublishedIndex= false;
	int64_t publishedIndex= -1;
};

class SenderLink
{
public:
	struct Callbacks
	{
		std::function<void(LinkState state)> onStateChanged;
		// A message from the editor on the message channel
		std::function<void(const std::string& message)> onMessage;
		// The next frame sent should be a keyframe
		std::function<void()> onKeyframeNeeded;
		// The rate the encoder should now hold. Called when it changes.
		std::function<void(int kbps)> onTargetBitrate;
	};

	// Joins the lobby as its second member and offers the connection.
	static std::unique_ptr<SenderLink> create(std::unique_ptr<ISignaling> signaling, const std::string& lobbyCode,
											  const LinkSettings& settings, Callbacks callbacks);

	virtual ~SenderLink()= default;

	// One encoded frame. frameIndex and the time of this call are written into
	// the stream for the receiving end. Dropped unless the link is connected.
	//
	// The receiving end reads a stream with no frame for 300 ms as a failing
	// link and lowers the rate. So a sender keeps sending at its frame rate
	// for as long as it is connected, repeating its last picture when it has
	// no new one.
	//
	// publishedIndex, when given, is the index the picture was published under
	// and is written into the stream beside frameIndex, which stays a count of
	// this link's frames with no gaps.
	virtual void sendFrame(const uint8_t* accessUnit, size_t size, uint32_t frameIndex, bool isKeyframe,
						   const int64_t* publishedIndex= nullptr)= 0;

	// False unless the link is connected
	virtual bool sendMessage(const std::string& message)= 0;

	virtual LinkStats getStats() const= 0;
	virtual void close()= 0;
};

class ReceiverLink
{
public:
	struct Callbacks
	{
		// The lobby exists and this is the code a tap joins with. getStats
		// says from here on whether the code is a held one.
		std::function<void(const std::string& lobbyCode)> onLobbyReady;
		// A tap is in the lobby and wants to connect. Nothing of it is accepted
		// until accept() is called.
		std::function<void(const std::string& displayName)> onTapWaiting;
		std::function<void(LinkState state)> onStateChanged;
		// A message from the tap on the message channel
		std::function<void(const std::string& message)> onMessage;
		// One received frame, in order. Called for frames that cannot be shown
		// too, since the decoder needs them.
		std::function<void(const uint8_t* accessUnit, size_t size, const ReceivedFrameInfo& info)> onFrame;
	};

	// Creates a lobby and waits for one tap. testHooks is for tests and
	// measuring tools, and null everywhere else.
	static std::unique_ptr<ReceiverLink> create(std::unique_ptr<ISignaling> signaling, const LinkSettings& settings,
												Callbacks callbacks,
												const struct ReceiverTestHooks* testHooks= nullptr);

	virtual ~ReceiverLink()= default;

	// Answers onTapWaiting. reject ends the link with a reason the tap sees.
	virtual void accept()= 0;
	virtual void reject(const std::string& reason)= 0;

	// For an owner that lost its place in the stream by its own doing, such as
	// a decoder that fell behind and skipped frames. The link asks the tap for
	// a keyframe, no faster than it asks on its own account, and marks frames
	// as not to be shown until one arrives whole.
	virtual void requestKeyframe()= 0;

	// False unless the link is connected
	virtual bool sendMessage(const std::string& message)= 0;

	virtual LinkStats getStats() const= 0;
	virtual void close()= 0;
};

// Ways to make a good link behave like a bad one, for tests and measuring
// tools. None changes what crosses the wire.
struct ReceiverTestHooks
{
	// Drop this share of arriving video packets, as a lossy link would
	double dropPercent= 0.0;
	uint32_t dropSeed= 1;
	// Hold arriving video packets to this rate, in (second, kbps) steps, as a
	// slow link would. Empty is no limit.
	std::vector<std::pair<int, int>> linkKbpsSteps;
	int linkQueueMs= 200;
	// Never ask for a lost packet again, so loss reaches the decoder
	bool disableRetransmission= false;
};
} // namespace mikantap
