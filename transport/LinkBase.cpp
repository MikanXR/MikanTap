#include "LinkBase.h"

#include "Clock.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <exception>

namespace mikantap::detail
{
const char* const k_messageChannelLabel= "mikan-rpc";

// A control character no JSON message begins with
const std::string k_linkMessagePrefix= "\x1Elink ";

namespace
{
// The setup payloads that cross the lobby: one character for the kind,
// then the kind's text.
//   hello      the link protocol version in decimal, a newline, the stream
//              format's name, a newline, the display name
//   offer      the session description
//   answer     the session description
//   candidate  the media id, a newline, the candidate
//   reject     the reason
constexpr char k_setupHello= 'H';
constexpr char k_setupOffer= 'O';
constexpr char k_setupAnswer= 'A';
constexpr char k_setupCandidate= 'C';
constexpr char k_setupReject= 'R';

constexpr int64_t k_iceServersWaitMicros= 3000000;
constexpr int64_t k_pingIntervalMicros= 1000000;

constexpr int k_maxTurnServers= 2;

std::string describeAddress(const rtc::Candidate& candidate)
{
	std::string text= candidate.address().value_or("");

	if (!text.empty() && candidate.port().has_value())
	{
		text+= ":" + std::to_string(*candidate.port());
	}

	return text;
}
} // namespace

rtc::Configuration makeConfiguration(const LinkSettings& settings, const std::vector<IceServer>& lobbyServers)
{
	rtc::Configuration config;
	int stunServers= 0;
	int turnServers= 0;

	const auto addUsable= [&](const std::vector<IceServer>& servers)
	{
		for (const IceServer& server : servers)
		{
			if (server.host.empty() || server.port == 0)
			{
				continue;
			}

			if (server.kind == IceServer::Kind::stun && stunServers < 1)
			{
				config.iceServers.emplace_back(server.host, server.port);
				stunServers++;
			}
			else if (server.kind == IceServer::Kind::turnUdp && turnServers < k_maxTurnServers)
			{
				config.iceServers.emplace_back(server.host, server.port, server.username, server.credential,
											   rtc::IceServer::RelayType::TurnUdp);
				turnServers++;
			}
		}
	};

	addUsable(settings.iceServers);
	addUsable(lobbyServers);

	if (settings.forceRelay)
	{
		config.iceTransportPolicy= rtc::TransportPolicy::Relay;
	}

	return config;
}

void RateMeter::add(int64_t nowMicros, size_t bytes)
{
	m_samples.emplace_back(nowMicros, bytes);
	m_bytes+= bytes;
}

int RateMeter::kbps(int64_t nowMicros)
{
	while (!m_samples.empty() && nowMicros - m_samples.front().first > 1000000)
	{
		m_bytes-= m_samples.front().second;
		m_samples.pop_front();
	}

	return int(m_bytes * 8 / 1000);
}

LinkBase::LinkBase(Role role, std::unique_ptr<ISignaling> signaling, const LinkSettings& settings,
				   uint32_t protocolVersion)
	: m_role(role)
	, m_settings(settings)
	, m_protocolVersion(protocolVersion)
	, m_signaling(std::move(signaling))
{
}

LinkBase::~LinkBase()= default;

void LinkBase::start(const std::string& lobbyCode)
{
	ISignaling::Callbacks callbacks;

	callbacks.onEntered= [this](const LobbyEntry& entry)
	{
		m_control.post(
			[this, entry]
			{
				if (state() != LinkState::ended)
				{
					noteLobby(entry);
					handleEntered(entry);
				}
			});
	};

	callbacks.onMemberJoined= [this](uint64_t member)
	{
		m_control.post(
			[this, member]
			{
				if (state() != LinkState::ended)
				{
					handleMemberJoined(member);
				}
			});
	};

	callbacks.onMemberLeft= [this](uint64_t member)
	{
		m_control.post(
			[this, member]
			{
				// Once the two ends are connected the lobby has done its work.
				if (member == m_peer && (state() == LinkState::waiting || state() == LinkState::connecting))
				{
					end("the other end left the lobby");
				}
			});
	};

	callbacks.onPayload= [this](uint64_t fromMember, const std::string& payload)
	{ m_control.post([this, fromMember, payload] { handlePayload(fromMember, payload); }); };

	callbacks.onIceServers= [this](const std::vector<IceServer>& servers)
	{ m_control.post([this, servers] { handleIceServers(servers); }); };

	callbacks.onClosed= [this](const std::string& reason, SignalingCloseKind kind)
	{
		m_control.post(
			[this, reason, kind]
			{
				m_isSignalingOpen= false;

				if (state() == LinkState::waiting || state() == LinkState::connecting)
				{
					end("the lobby closed: " + reason,
						kind == SignalingCloseKind::ownerAway ? LinkEndKind::ownerAway : LinkEndKind::other);
				}
			});
	};

	m_signaling->setCallbacks(std::move(callbacks));

	if (m_role == Role::receiver && !m_settings.holdSecret.empty())
	{
		m_signaling->openHeldLobby(m_settings.heldCode, m_settings.holdSecret, m_settings.displayName);
	}
	else if (m_role == Role::receiver)
	{
		m_signaling->createLobby(m_settings.displayName);
	}
	else
	{
		m_signaling->joinLobby(lobbyCode, m_settings.displayName);
	}

	m_nextTickMicros= nowMicros() + k_tickMicros;
	m_control.postAt(m_nextTickMicros, [this] { tick(); });
}

void LinkBase::closeFromOwner()
{
	// Nothing waits here, so a callback the owner is inside of, or one that
	// is waiting on the owner, cannot hold this call up.
	m_isOwnerClosed= true;
	m_control.post([this] { end("closed"); });
}

void LinkBase::shutdown()
{
	{
		std::lock_guard<std::mutex> lock(m_shutdownMutex);

		if (m_isShutDown)
		{
			return;
		}

		m_isShutDown= true;
	}

	m_isOwnerClosed= true;
	m_control.post([this] { end("closed"); });

	{
		std::unique_lock<std::mutex> lock(m_shutdownMutex);
		m_shutdownCondition.wait(lock, [this] { return m_isTornDown; });
	}

	m_control.stop();
	m_control.join();
}

bool LinkBase::sendOwnerMessage(const std::string& message)
{
	if (message.compare(0, k_linkMessagePrefix.size(), k_linkMessagePrefix) == 0)
	{
		return false;
	}

	std::lock_guard<std::mutex> lock(m_mediaMutex);

	if (state() != LinkState::connected || !m_channel || !m_channel->isOpen())
	{
		return false;
	}

	try
	{
		m_channel->send(message);
		return true;
	}
	catch (const std::exception&)
	{
		return false;
	}
}

LinkStats LinkBase::baseStats() const
{
	std::lock_guard<std::mutex> lock(m_statsMutex);
	LinkStats stats;

	stats.state= m_state.load();
	stats.isAwaitingAccept=
		m_role == Role::sender && stats.state == LinkState::connecting && !m_isConnectDeadlineArmed.load();
	stats.endReason= m_endReason;
	stats.endKind= m_endKind;
	stats.isLobbyHeld= m_isLobbyHeld;
	stats.isRelayed= m_isRelayed;
	stats.localAddress= m_localAddress;
	stats.remoteAddress= m_remoteAddress;
	stats.roundTripMs= m_roundTripMs;
	return stats;
}

PeerCounters LinkBase::peerCounters() const
{
	std::lock_guard<std::mutex> lock(m_statsMutex);
	return m_peerCounters;
}

void LinkBase::setState(LinkState newState)
{
	if (m_state.exchange(newState) != newState)
	{
		callOwner([this, newState] { notifyState(newState); });
	}
}

void LinkBase::noteLobby(const LobbyEntry& entry)
{
	std::lock_guard<std::mutex> lock(m_statsMutex);
	m_isLobbyHeld= entry.isHeld;
}

void LinkBase::end(const std::string& reason, LinkEndKind kind)
{
	if (state() == LinkState::ended)
	{
		return;
	}

	{
		std::lock_guard<std::mutex> lock(m_statsMutex);
		m_endReason= reason;
		m_endKind= kind;
	}

	// Tell the other end, so it does not have to wait to notice.
	sendLinkMessage("bye");

	m_state= LinkState::ended;
	releaseMedia();

	std::shared_ptr<rtc::PeerConnection> peerConnection;
	std::shared_ptr<rtc::Track> track;
	std::shared_ptr<rtc::DataChannel> channel;

	{
		std::lock_guard<std::mutex> lock(m_mediaMutex);
		track= std::move(m_track);
		channel= std::move(m_channel);
	}

	peerConnection= std::move(m_peerConnection);

	// These wait for callbacks in flight. Those callbacks only post to this
	// thread or take the media lock for a moment, so the wait is short.
	if (channel)
	{
		channel->resetCallbacks();
	}

	if (track)
	{
		track->resetCallbacks();
	}

	if (peerConnection)
	{
		peerConnection->resetCallbacks();
		peerConnection->close();
	}

	channel.reset();
	track.reset();
	peerConnection.reset();

	m_signaling->close();
	m_isSignalingOpen= false;

	callOwner([this] { notifyState(LinkState::ended); });

	{
		std::lock_guard<std::mutex> lock(m_shutdownMutex);
		m_isTornDown= true;
	}

	m_shutdownCondition.notify_all();
}

void LinkBase::sendSetup(char kind, const std::string& text)
{
	if (m_isSignalingOpen && m_peer != 0)
	{
		m_signaling->sendTo(m_peer, std::string(1, kind) + text);
	}
}

void LinkBase::sendHello()
{
	sendSetup(k_setupHello,
			  std::to_string(m_protocolVersion) + "\n" + m_settings.streamFormat + "\n" + m_settings.displayName);
}

void LinkBase::sendReject(const std::string& reason) { sendSetup(k_setupReject, reason); }

void LinkBase::handlePayload(uint64_t fromMember, const std::string& payload)
{
	if (state() == LinkState::ended || payload.empty() || (m_peer != 0 && fromMember != m_peer))
	{
		return;
	}

	const char kind= payload[0];
	const std::string text= payload.substr(1);

	if (kind == k_setupHello)
	{
		if (m_hasPeerHello)
		{
			return;
		}

		const size_t split= text.find('\n');
		const std::string versionText= text.substr(0, split);
		const std::string rest= split == std::string::npos ? std::string() : text.substr(split + 1);
		const unsigned long peerVersion= std::strtoul(versionText.c_str(), nullptr, 10);

		m_peer= fromMember;
		m_hasPeerHello= true;

		if (peerVersion != m_protocolVersion)
		{
			end("the two ends speak different versions of the link protocol: this end speaks version "
				+ std::to_string(m_protocolVersion) + " and the other end version " + versionText);
			return;
		}

		// The display name comes last, so it may hold anything.
		const size_t nameSplit= rest.find('\n');
		const std::string peerFormat= rest.substr(0, nameSplit);
		const std::string displayName= nameSplit == std::string::npos ? std::string() : rest.substr(nameSplit + 1);

		if (peerFormat != m_settings.streamFormat)
		{
			end("the two ends carry different stream formats: this end carries \"" + m_settings.streamFormat
				+ "\" and the other end \"" + peerFormat + "\"");
			return;
		}

		handlePeerHello(displayName);
		return;
	}

	// Nothing else means anything until the versions and the stream formats
	// are known to agree.
	if (!m_hasPeerHello)
	{
		return;
	}

	switch (kind)
	{
	case k_setupOffer:
	case k_setupAnswer:
		// The sender offers and the receiver answers.
		if ((kind == k_setupOffer) != (m_role == Role::receiver))
		{
			return;
		}

		if (kind == k_setupAnswer && m_connectDeadlineMicros == 0)
		{
			armConnectDeadline();
		}

		if (m_peerConnection)
		{
			applyRemoteDescription(kind, text);
		}
		else
		{
			m_pendingDescriptionKind= kind;
			m_pendingDescription= text;
		}
		break;

	case k_setupCandidate:
		if (m_peerConnection)
		{
			applyRemoteCandidate(text);
		}
		else
		{
			m_pendingCandidates.push_back(text);
		}
		break;

	case k_setupReject:
		if (m_role == Role::sender && state() != LinkState::connected)
		{
			end(text);
		}
		break;

	default:
		break;
	}
}

void LinkBase::armConnectDeadline()
{
	m_connectDeadlineMicros= nowMicros() + (int64_t)m_settings.connectTimeoutMs * 1000;
	m_isConnectDeadlineArmed= true;
}

void LinkBase::beginConnecting()
{
	setState(LinkState::connecting);

	if (state() != LinkState::connecting)
	{
		return;
	}

	// The sender offers as soon as it sees the editor, and the editor holds
	// that offer until a person accepts it. The sender's time to connect
	// therefore starts at the answer, not here.
	if (m_role == Role::receiver)
	{
		armConnectDeadline();
	}

	if (m_settings.useLobbyIceServers && m_isSignalingOpen)
	{
		// The lobby may be slow to answer or never answer. The connection
		// is then made with the servers already at hand.
		m_isAwaitingIceServers= true;
		m_signaling->requestIceServers();
		m_control.postAfter(k_iceServersWaitMicros, [this] { handleIceServers({}); });
		return;
	}

	createPeerConnection({});
}

void LinkBase::handleIceServers(const std::vector<IceServer>& servers)
{
	if (!m_isAwaitingIceServers || state() != LinkState::connecting)
	{
		return;
	}

	m_isAwaitingIceServers= false;
	createPeerConnection(servers);
}

void LinkBase::createPeerConnection(const std::vector<IceServer>& lobbyServers)
{
	try
	{
		m_peerConnection= std::make_shared<rtc::PeerConnection>(makeConfiguration(m_settings, lobbyServers));
	}
	catch (const std::exception& error)
	{
		end(std::string("the peer connection could not be made: ") + error.what());
		return;
	}

	// Each callback runs on a thread of the peer connection's and only posts
	// here. The peer connection is closed and destroyed on this thread, never
	// on one of its own.
	m_peerConnection->onLocalDescription(
		[this](rtc::Description description)
		{
			const char kind= description.type() == rtc::Description::Type::Offer ? k_setupOffer : k_setupAnswer;

			m_control.post([this, kind, sdp= std::string(description)] { sendSetup(kind, sdp); });
		});

	m_peerConnection->onLocalCandidate(
		[this](rtc::Candidate candidate)
		{
			m_control.post([this, text= candidate.mid() + "\n" + candidate.candidate()]
						   { sendSetup(k_setupCandidate, text); });
		});

	m_peerConnection->onStateChange(
		[this](rtc::PeerConnection::State pcState)
		{
			m_control.post(
				[this, pcState]
				{
					if (state() == LinkState::ended)
					{
						return;
					}

					switch (pcState)
					{
					case rtc::PeerConnection::State::Connected:
						m_isPeerConnected= true;
						checkConnected();
						break;

					case rtc::PeerConnection::State::Failed:
						end(state() == LinkState::connected ? "the connection to the other end was lost"
															: "no path to the other end could be found");
						break;

					case rtc::PeerConnection::State::Closed:
						end("the other end closed the connection");
						break;

					default:
						break;
					}
				});
		});

	try
	{
		setupPeerConnection();

		if (!m_pendingDescription.empty())
		{
			applyRemoteDescription(m_pendingDescriptionKind, m_pendingDescription);
			m_pendingDescription.clear();
		}

		for (const std::string& candidate : m_pendingCandidates)
		{
			applyRemoteCandidate(candidate);
		}

		m_pendingCandidates.clear();
	}
	catch (const std::exception& error)
	{
		end(std::string("the peer connection could not be set up: ") + error.what());
	}
}

void LinkBase::applyRemoteDescription(char kind, const std::string& sdp)
{
	if (!m_peerConnection)
	{
		return;
	}

	try
	{
		m_peerConnection->setRemoteDescription(rtc::Description(sdp, kind == k_setupOffer ? "offer" : "answer"));
	}
	catch (const std::exception& error)
	{
		end(std::string("the other end's session description was refused: ") + error.what());
	}
}

void LinkBase::applyRemoteCandidate(const std::string& text)
{
	const size_t split= text.find('\n');

	if (split == std::string::npos || !m_peerConnection)
	{
		return;
	}

	try
	{
		m_peerConnection->addRemoteCandidate(rtc::Candidate(text.substr(split + 1), text.substr(0, split)));
	}
	catch (const std::exception&)
	{
		// One candidate that does not parse leaves the others to try.
	}
}

void LinkBase::adoptTrack(std::shared_ptr<rtc::Track> track)
{
	track->onOpen([this] { m_control.post([this] { checkConnected(); }); });

	std::lock_guard<std::mutex> lock(m_mediaMutex);

	if (state() != LinkState::ended)
	{
		m_track= std::move(track);
	}
}

void LinkBase::adoptChannel(std::shared_ptr<rtc::DataChannel> channel)
{
	channel->onOpen([this] { m_control.post([this] { checkConnected(); }); });

	channel->onMessage([](rtc::binary) {}, [this](rtc::string message)
					   { m_control.post([this, message= std::move(message)] { handleChannelMessage(message); }); });

	std::lock_guard<std::mutex> lock(m_mediaMutex);

	if (state() != LinkState::ended)
	{
		m_channel= std::move(channel);
	}
}

void LinkBase::checkConnected()
{
	if (state() != LinkState::connecting || !m_isPeerConnected || !m_peerConnection)
	{
		return;
	}

	{
		std::lock_guard<std::mutex> lock(m_mediaMutex);

		if (!m_track || !m_track->isOpen() || !m_channel || !m_channel->isOpen())
		{
			return;
		}
	}

	rtc::Candidate local;
	rtc::Candidate remote;

	if (m_peerConnection->getSelectedCandidatePair(&local, &remote))
	{
		std::lock_guard<std::mutex> lock(m_statsMutex);

		m_isRelayed= local.type() == rtc::Candidate::Type::Relayed || remote.type() == rtc::Candidate::Type::Relayed;
		m_localAddress= describeAddress(local);
		m_remoteAddress= describeAddress(remote);
	}

	const int64_t now= nowMicros();

	m_nextPingMicros= now;
	handleConnected(now);
	setState(LinkState::connected);
}

void LinkBase::sendLinkMessage(const std::string& text)
{
	std::lock_guard<std::mutex> lock(m_mediaMutex);

	if (!m_channel || !m_channel->isOpen())
	{
		return;
	}

	try
	{
		m_channel->send(k_linkMessagePrefix + text);
	}
	catch (const std::exception&)
	{
	}
}

// The link's own messages, after the prefix:
//   ping <clock> <frames sent> <frames received> <frames unshowable> <keyframes requested>
//   pong <clock>
//   bye
// A ping carries the sender's clock, which the pong returns untouched, and
// the counters only its sender can know.
void LinkBase::handleChannelMessage(const std::string& message)
{
	if (state() != LinkState::connected)
	{
		return;
	}

	if (message.compare(0, k_linkMessagePrefix.size(), k_linkMessagePrefix) != 0)
	{
		callOwner([this, &message] { notifyMessage(message); });
		return;
	}

	const char* text= message.c_str() + k_linkMessagePrefix.size();
	long long clock= 0;
	unsigned long long sent= 0;
	unsigned long long received= 0;
	unsigned long long unshowable= 0;
	unsigned long long keyframes= 0;

	if (std::sscanf(text, "ping %lld %llu %llu %llu %llu", &clock, &sent, &received, &unshowable, &keyframes) == 5)
	{
		{
			std::lock_guard<std::mutex> lock(m_statsMutex);
			m_peerCounters= PeerCounters{sent, received, unshowable, keyframes};
		}

		sendLinkMessage("pong " + std::to_string(clock));
	}
	else if (std::sscanf(text, "pong %lld", &clock) == 1)
	{
		std::lock_guard<std::mutex> lock(m_statsMutex);
		m_roundTripMs= double(nowMicros() - clock) / 1000.0;
	}
	else if (std::string(text) == "bye")
	{
		end("the other end closed the link");
	}
}

void LinkBase::tick()
{
	if (state() == LinkState::ended)
	{
		return;
	}

	const int64_t now= nowMicros();

	if (state() == LinkState::connecting)
	{
		// Some of what makes a link connected is not announced, only seen.
		checkConnected();

		if (state() == LinkState::connecting && m_connectDeadlineMicros != 0 && now >= m_connectDeadlineMicros)
		{
			end("the connection could not be set up in time");
			return;
		}
	}

	if (state() == LinkState::connected)
	{
		if (now >= m_nextPingMicros)
		{
			const PeerCounters own= ownCounters();
			char ping[160];

			std::snprintf(ping, sizeof(ping), "ping %lld %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64, (long long)now,
						  own.framesSent, own.framesReceived, own.framesUnshowable, own.keyframesRequested);
			sendLinkMessage(ping);
			m_nextPingMicros= now + k_pingIntervalMicros;
		}

		handleTick(now);
	}

	if (state() == LinkState::ended)
	{
		return;
	}

	// Ticks keep to a fixed beat. One that ran late does not push the rest.
	m_nextTickMicros= std::max(m_nextTickMicros + k_tickMicros, now);
	m_control.postAt(m_nextTickMicros, [this] { tick(); });
}
} // namespace mikantap::detail
