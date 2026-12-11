#include "RelaySignaling.h"

#include "RelayFrames.h"
#include "Worker.h"

#include <rtc/rtc.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <random>

namespace mikantap
{
namespace
{
// A lobby of one tap and one editor
constexpr uint8_t k_memberCap= 2;

// The relay asks for a ping at least every 30 seconds.
constexpr auto k_pingInterval= std::chrono::milliseconds(20000);

// How long a close waits for the relay to take what was sent before it
constexpr auto k_closeWait= std::chrono::milliseconds(500);

// Where a lobby is created, joined by its code, and opened again by its code
const std::string k_createPath= "/lobby/new";
const std::string k_joinPath= "/lobby/";
const std::string k_reopenPath= "/lobby/reopen/";

// Set by the socket's own thread when the socket has closed, for a close
// that waits on the worker thread.
struct SocketClosedSignal
{
	std::mutex mutex;
	std::condition_variable condition;
	bool isClosed= false;
};
} // namespace

// Everything but the constructor and close() runs on the worker thread. The
// socket's callbacks only post to it, so the socket can be dropped from the
// worker thread without waiting on a callback that waits on the worker.
class RelaySignaling::Impl
{
public:
	explicit Impl(std::string relayUrl)
		: m_relayUrl(std::move(relayUrl))
	{
		std::random_device device;

		for (uint8_t& byte : m_secret)
		{
			byte= uint8_t(device());
		}
	}

	~Impl() { close(); }

	void setCallbacks(Callbacks callbacks)
	{
		m_worker.post([this, callbacks= std::move(callbacks)]() mutable { m_callbacks= std::move(callbacks); });
	}

	void start(std::string path, std::string memberName)
	{
		m_worker.post(
			[this, path= std::move(path), memberName= std::move(memberName)]
			{
				if (m_isClosed || m_socket)
				{
					return;
				}

				m_path= path;
				m_memberName= memberName;
				openSocket();
			});
	}

	void startHeld(std::string code, std::string secret, std::string memberName)
	{
		m_worker.post(
			[this, code= std::move(code), secret= std::move(secret), memberName= std::move(memberName)]
			{
				if (m_isClosed || m_socket)
				{
					return;
				}

				// The secret is this member's own from here on, so the relay
				// knows it for the one that held the lobby.
				if (!relay::parseSecret(secret, m_secret))
				{
					m_isClosed= true;

					if (m_callbacks.onClosed)
					{
						m_callbacks.onClosed("the lobby's secret is not 64 hexadecimal characters",
											 SignalingCloseKind::other);
					}

					return;
				}

				m_isHoldWanted= true;
				m_isReopening= !code.empty();
				m_path= m_isReopening ? k_reopenPath + code : k_createPath;
				m_memberName= memberName;
				openSocket();
			});
	}

	void sendTo(uint64_t member, const std::string& payload)
	{
		m_worker.post([this, frame= relay::buildReliable(member, payload)] { sendFrame(frame); });
	}

	void requestIceServers()
	{
		m_worker.post(
			[this]
			{
				if (m_isClosed)
				{
					return;
				}

				if (m_isEntered)
				{
					answerIceRequest();
				}
				else
				{
					// Which protocol the relay speaks is known at the welcome.
					m_isIceRequestPending= true;
				}
			});
	}

	void close()
	{
		if (m_isCloseRequested.exchange(true))
		{
			return;
		}

		if (m_worker.isOwnThread())
		{
			closeNow();
			return;
		}

		// No callback may start once this returns, so wait for the worker.
		std::promise<void> done;

		m_worker.post(
			[this, &done]
			{
				closeNow();
				done.set_value();
			});

		done.get_future().wait();
	}

private:
	void openSocket()
	{
		rtc::WebSocket::Configuration config;
		config.pingInterval= k_pingInterval;

#ifdef __APPLE__
		// The OpenSSL a macOS build links is built for it and knows of no root
		// certificates, so the relay's certificate is checked against the ones
		// macOS keeps.
		config.caCertificatePemFile= "/etc/ssl/cert.pem";
#endif

		const uint64_t generation= ++m_generation;
		auto closedSignal= std::make_shared<SocketClosedSignal>();

		m_closedSignal= closedSignal;
		m_socket= std::make_shared<rtc::WebSocket>(config);

		m_socket->onOpen(
			[this, generation]
			{
				m_worker.post(
					[this, generation]
					{
						if (generation == m_generation)
						{
							const uint8_t flags= m_isHoldWanted ? relay::k_helloFlagHold : 0;

							sendFrame(relay::buildHello(m_version, m_secret, k_memberCap, m_memberName, flags));
						}
					});
			});

		m_socket->onMessage(
			[this, generation](rtc::binary data)
			{
				const auto* bytes= reinterpret_cast<const uint8_t*>(data.data());

				m_worker.post(
					[this, generation, frame= relay::Frame(bytes, bytes + data.size())]
					{
						if (generation == m_generation && !m_isClosed)
						{
							handleFrame(frame);
						}
					});
			},
			[](rtc::string) {});

		m_socket->onError(
			[this, generation](rtc::string error)
			{
				m_worker.post(
					[this, generation, error= std::move(error)]
					{
						if (generation == m_generation)
						{
							m_lastError= error;
						}
					});
			});

		m_socket->onClosed(
			[this, generation, closedSignal]
			{
				{
					std::lock_guard<std::mutex> lock(closedSignal->mutex);
					closedSignal->isClosed= true;
				}

				closedSignal->condition.notify_all();

				m_worker.post(
					[this, generation]
					{
						if (generation == m_generation && !m_isClosed)
						{
							handleSocketClosed();
						}
					});
			});

		try
		{
			m_socket->open(m_relayUrl + m_path);
		}
		catch (const std::exception& error)
		{
			m_lastError= error.what();
			handleSocketClosed();
		}
	}

	void dropSocket()
	{
		if (m_socket)
		{
			m_socket->resetCallbacks();
			m_socket->close();
			m_socket.reset();
		}
	}

	void sendFrame(const relay::Frame& frame)
	{
		if (m_isClosed || !m_socket || !m_socket->isOpen())
		{
			return;
		}

		const auto* bytes= reinterpret_cast<const std::byte*>(frame.data());

		try
		{
			m_socket->send(rtc::binary(bytes, bytes + frame.size()));
		}
		catch (const std::exception&)
		{
			// The socket closed under the send. Its closed callback reports it.
		}
	}

	void answerIceRequest()
	{
		m_isIceRequestPending= false;

		if (m_version >= relay::k_turnProtocolVersion)
		{
			sendFrame(relay::buildTurnRequest());
		}
		else if (m_callbacks.onIceServers)
		{
			m_callbacks.onIceServers({});
		}
	}

	void handleFrame(const relay::Frame& frame)
	{
		if (frame.empty())
		{
			return;
		}

		uint64_t member= 0;
		uint8_t code= 0;
		std::string text;

		switch (frame[0])
		{
		case relay::k_frameWelcome:
		{
			relay::Welcome welcome;

			if (!relay::parseWelcome(frame, welcome))
			{
				return;
			}

			m_isEntered= true;

			if (m_callbacks.onEntered)
			{
				m_callbacks.onEntered(welcome.entry);
			}

			if (m_isIceRequestPending && !m_isClosed)
			{
				answerIceRequest();
			}
			break;
		}
		case relay::k_frameMemberJoined:
			if (relay::parseMember(frame, relay::k_frameMemberJoined, member) && m_callbacks.onMemberJoined)
			{
				m_callbacks.onMemberJoined(member);
			}
			break;

		case relay::k_frameMemberLeft:
			if (relay::parseMember(frame, relay::k_frameMemberLeft, member) && m_callbacks.onMemberLeft)
			{
				m_callbacks.onMemberLeft(member);
			}
			break;

		case relay::k_frameReliable:
			if (relay::parseReliable(frame, member, text) && m_callbacks.onPayload)
			{
				m_callbacks.onPayload(member, text);
			}
			break;

		case relay::k_frameTurnServers:
		{
			std::vector<IceServer> servers;
			relay::parseTurnServers(frame, servers);

			if (m_callbacks.onIceServers)
			{
				m_callbacks.onIceServers(servers);
			}
			break;
		}
		case relay::k_frameError:
			if (relay::parseNotice(frame, relay::k_frameError, code, text) && code == relay::k_errorTurnUnavailable
				&& m_callbacks.onIceServers)
			{
				m_callbacks.onIceServers({});
			}
			break;

		case relay::k_frameClosed:
			if (!relay::parseNotice(frame, relay::k_frameClosed, code, text))
			{
				return;
			}

			if (code == relay::k_closedBadVersion && m_version > relay::k_oldestProtocolVersion && !m_isEntered)
			{
				// An older relay. The lobby was never entered, so the same
				// request can be made again in the version before. A relay
				// that holds no lobbies has none to open again, so a held
				// lobby is asked for as a new one, and comes back not held.
				m_version--;

				if (m_version < relay::k_holdProtocolVersion && m_isReopening)
				{
					m_isReopening= false;
					m_path= k_createPath;
				}

				dropSocket();
				openSocket();
				return;
			}

			if (code == relay::k_closedNotHeld && m_isReopening && !m_isEntered)
			{
				// The hold ran out, or the code was never this secret's. A
				// new held lobby stands in for it, under a new code.
				m_isReopening= false;
				m_path= k_createPath;
				dropSocket();
				openSocket();
				return;
			}

			if (code == relay::k_closedOwnerAway)
			{
				m_closeKind= SignalingCloseKind::ownerAway;
			}

			m_closeReason= text.empty() ? "reason " + std::to_string(code) : text;
			break;

		default:
			break;
		}
	}

	void handleSocketClosed()
	{
		std::string reason= "the connection to the relay ended";

		if (!m_closeReason.empty())
		{
			reason= "the relay closed the connection: " + m_closeReason;
		}
		else if (!m_lastError.empty())
		{
			reason= "the connection to the relay failed: " + m_lastError;
		}

		m_isClosed= true;
		dropSocket();

		if (m_callbacks.onClosed)
		{
			m_callbacks.onClosed(reason, m_closeKind);
		}
	}

	void closeNow()
	{
		const bool wasOpen= !m_isClosed && m_socket && m_socket->isOpen();

		m_isClosed= true;

		if (wasOpen)
		{
			// A payload sent just before the close still has to reach the
			// relay, so let the socket finish its closing exchange first.
			const std::shared_ptr<SocketClosedSignal> closedSignal= m_closedSignal;

			m_socket->close();

			std::unique_lock<std::mutex> lock(closedSignal->mutex);
			closedSignal->condition.wait_for(lock, k_closeWait, [&closedSignal] { return closedSignal->isClosed; });
		}

		dropSocket();
	}

	const std::string m_relayUrl;
	uint8_t m_secret[relay::k_secretSize]= {};
	std::atomic<bool> m_isCloseRequested{false};

	// Worker thread only
	Callbacks m_callbacks;
	std::shared_ptr<rtc::WebSocket> m_socket;
	std::shared_ptr<SocketClosedSignal> m_closedSignal;
	// Counts sockets, so what an earlier socket posted is told apart.
	uint64_t m_generation= 0;
	std::string m_path;
	std::string m_memberName;
	uint16_t m_version= relay::k_protocolVersion;
	bool m_isEntered= false;
	bool m_isClosed= false;
	bool m_isIceRequestPending= false;
	// The lobby is asked to be held, and is being opened again under its code
	bool m_isHoldWanted= false;
	bool m_isReopening= false;
	std::string m_closeReason;
	SignalingCloseKind m_closeKind= SignalingCloseKind::other;
	std::string m_lastError;

	// Declared last, so it stops before anything its tasks use is destroyed.
	Worker m_worker;
};

RelaySignaling::RelaySignaling(std::string relayUrl)
	: m_impl(std::make_unique<Impl>(std::move(relayUrl)))
{
}

RelaySignaling::~RelaySignaling()= default;

void RelaySignaling::setCallbacks(Callbacks callbacks) { m_impl->setCallbacks(std::move(callbacks)); }

void RelaySignaling::createLobby(const std::string& memberName) { m_impl->start(k_createPath, memberName); }

void RelaySignaling::joinLobby(const std::string& code, const std::string& memberName)
{
	m_impl->start(k_joinPath + code, memberName);
}

void RelaySignaling::openHeldLobby(const std::string& code, const std::string& secret, const std::string& memberName)
{
	m_impl->startHeld(code, secret, memberName);
}

void RelaySignaling::sendTo(uint64_t member, const std::string& payload) { m_impl->sendTo(member, payload); }

void RelaySignaling::requestIceServers() { m_impl->requestIceServers(); }

void RelaySignaling::close() { m_impl->close(); }
} // namespace mikantap
