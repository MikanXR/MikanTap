#pragma once

#include "Signaling.h"
#include "TapLink.h"
#include "Worker.h"

#include <rtc/rtc.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// What the two ends of a link have in common: the lobby, the setup messages,
// the peer connection, the message channel and its ping, and how a link ends.

namespace mikantap::detail
{
// The video stream's numbers, which both ends have to agree on
constexpr uint8_t k_videoPayloadType= 96;
constexpr uint32_t k_videoSsrc= 42;
// Retransmissions travel as their own stream. A packet sent again under its
// first number would be thrown out by the encryption layer as a replay.
constexpr uint8_t k_rtxPayloadType= 97;
constexpr uint32_t k_rtxSsrc= 43;

extern const char* const k_messageChannelLabel;

// Messages on the message channel that start with this belong to the link.
// It consumes them, and refuses to send an owner's message that starts so.
extern const std::string k_linkMessagePrefix;

// Both ends run their timers off one tick.
constexpr int64_t k_tickMicros= 100000;

// The servers a peer connection is given: the settings' own first, then the
// lobby's. The ICE backend takes one STUN server and two TURN servers, and
// reaches TURN over UDP only, so the rest are left out.
rtc::Configuration makeConfiguration(const LinkSettings& settings, const std::vector<IceServer>& lobbyServers);

// The rate of what passed in the last second
class RateMeter
{
public:
	void add(int64_t nowMicros, size_t bytes);
	int kbps(int64_t nowMicros);

private:
	std::deque<std::pair<int64_t, size_t>> m_samples;
	size_t m_bytes= 0;
};

// Counters each end tells the other with its ping, so both can report them
struct PeerCounters
{
	uint64_t framesSent= 0;
	uint64_t framesReceived= 0;
	uint64_t framesUnshowable= 0;
	uint64_t keyframesRequested= 0;
};

// The link's state lives on one worker thread, the control thread. Calls from
// the owner and callbacks from the lobby and the peer connection only post to
// it, so none of them ever waits on another. The owner's callbacks run on it
// with no lock held.
class LinkBase
{
protected:
	enum class Role
	{
		sender,
		receiver,
	};

	LinkBase(Role role, std::unique_ptr<ISignaling> signaling, const LinkSettings& settings, uint32_t protocolVersion);
	virtual ~LinkBase();

	// Enters the lobby: the receiving end creates it and the sending end
	// joins it by its code.
	void start(const std::string& lobbyCode);

	// The first statement of the most derived destructor. It ends the link
	// and returns once no thread of the link is running, so nothing calls a
	// virtual function of an object that is going away.
	void shutdown();

	// Any thread
	void closeFromOwner();
	bool sendOwnerMessage(const std::string& message);
	LinkStats baseStats() const;
	LinkState state() const { return m_state.load(); }
	PeerCounters peerCounters() const;

	// Runs one of the owner's callbacks, unless the owner has closed the link.
	template <typename Call>
	void callOwner(Call&& call)
	{
		if (!m_isOwnerClosed.load())
		{
			call();
		}
	}

	// Control thread only from here on
	void setState(LinkState state);
	void end(const std::string& reason, LinkEndKind kind= LinkEndKind::other);
	// Notes what the lobby said of itself as this end entered it.
	void noteLobby(const LobbyEntry& entry);
	void sendSetup(char kind, const std::string& text);
	void sendHello();
	void sendReject(const std::string& reason);
	void beginConnecting();

	virtual void notifyState(LinkState state)= 0;
	virtual void notifyMessage(const std::string& message)= 0;
	virtual void handleEntered(const LobbyEntry& entry)= 0;
	virtual void handleMemberJoined(uint64_t member)= 0;
	// The other end's hello arrived, and its version and stream format are
	// this end's.
	virtual void handlePeerHello(const std::string& displayName)= 0;
	// Adds this end's media to a peer connection just made.
	virtual void setupPeerConnection()= 0;
	virtual void handleConnected(int64_t nowMicros)= 0;
	virtual void handleTick(int64_t nowMicros)= 0;
	virtual PeerCounters ownCounters()= 0;
	// Stops whatever of this end still uses the track, before it is closed.
	virtual void releaseMedia()= 0;

	// Takes the track and the channel once the peer connection has them. Safe
	// from the peer connection's own callbacks.
	void adoptTrack(std::shared_ptr<rtc::Track> track);
	void adoptChannel(std::shared_ptr<rtc::DataChannel> channel);

	const Role m_role;
	const LinkSettings m_settings;
	const uint32_t m_protocolVersion;

	Worker m_control;

	std::shared_ptr<rtc::PeerConnection> m_peerConnection;
	uint64_t m_peer= 0;

	// Held while the owner's thread uses the track or the channel, and while
	// the control thread sets or takes them away
	mutable std::mutex m_mediaMutex;
	std::shared_ptr<rtc::Track> m_track;
	std::shared_ptr<rtc::DataChannel> m_channel;

private:
	void handlePayload(uint64_t fromMember, const std::string& payload);
	void handleIceServers(const std::vector<IceServer>& servers);
	void createPeerConnection(const std::vector<IceServer>& lobbyServers);
	void applyRemoteDescription(char kind, const std::string& sdp);
	void applyRemoteCandidate(const std::string& text);
	void checkConnected();
	void armConnectDeadline();
	void handleChannelMessage(const std::string& message);
	void sendLinkMessage(const std::string& text);
	void tick();

	std::unique_ptr<ISignaling> m_signaling;

	std::atomic<LinkState> m_state{LinkState::waiting};
	std::atomic<bool> m_isOwnerClosed{false};
	std::atomic<bool> m_isConnectDeadlineArmed{false};

	mutable std::mutex m_statsMutex;
	std::string m_endReason;
	LinkEndKind m_endKind= LinkEndKind::none;
	bool m_isLobbyHeld= false;
	bool m_isRelayed= false;
	std::string m_localAddress;
	std::string m_remoteAddress;
	double m_roundTripMs= 0.0;
	PeerCounters m_peerCounters;

	std::mutex m_shutdownMutex;
	std::condition_variable m_shutdownCondition;
	bool m_isTornDown= false;
	bool m_isShutDown= false;

	// Control thread only
	bool m_isSignalingOpen= true;
	bool m_hasPeerHello= false;
	bool m_isAwaitingIceServers= false;
	bool m_isPeerConnected= false;
	int64_t m_nextTickMicros= 0;
	int64_t m_nextPingMicros= 0;
	// Zero until the time to connect has started
	int64_t m_connectDeadlineMicros= 0;
	// What arrived before there was a peer connection to give it to
	std::string m_pendingDescription;
	char m_pendingDescriptionKind= 0;
	std::vector<std::string> m_pendingCandidates;
};
} // namespace mikantap::detail
