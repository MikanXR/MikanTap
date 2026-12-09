#include "ClientProxy.h"

#include "Clock.h"

#include <nlohmann/json.hpp>
#include <rtc/rtc.hpp>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <exception>
#include <stdexcept>
#include <utility>
#include <variant>

namespace mikantap::app
{
namespace
{
using Json= nlohmann::json;

// The requests and the event the stand-in reads, by their names on the wire
const char* const k_connectedEvent= "MikanConnectedEvent";
const char* const k_initRequest= "InitClientRequest";
const char* const k_disposeRequest= "DisposeClientRequest";
const char* const k_allocateRequest= "AllocateCameraRenderTargetTextures";
const char* const k_freeRequest= "FreeCameraRenderTargetTextures";
const char* const k_publishRequest= "PublishCameraRenderTargetTextures";

// The id of a request the stand-in makes itself starts with this, so its reply
// is never passed to the client. A client's ids are numbers.
const char* const k_ownRequestPrefix= "tap-";

std::string getString(const Json& object, const char* key)
{
	const auto found= object.find(key);
	return found != object.end() && found->is_string() ? found->get<std::string>() : std::string();
}

#ifndef _WIN32
// Whether something on this machine already listens on the port, asked by
// trying to take it. The address is asked for as reusable, which a port with a
// listener on it never is, so that connections of a server just closed, which
// the system holds on to for a minute, do not count.
bool isPortTaken(int port)
{
	const int probe= socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

	if (probe < 0)
	{
		return false;
	}

	const int isReusable= 1;
	sockaddr_in address= {};

	setsockopt(probe, SOL_SOCKET, SO_REUSEADDR, &isReusable, sizeof(isReusable));

	address.sin_family= AF_INET;
	address.sin_port= htons(uint16_t(port));
	inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);

	const bool isTaken= bind(probe, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0;

	close(probe);
	return isTaken;
}
#else
// Whether something on this machine already listens on the port. The
// websocket server binds in a way that Windows lets two programs share, so
// it would open beside an editor and take some of its clients. This asks for
// the port in the way nothing can share.
bool isPortTaken(int port)
{
	const SOCKET probe= socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

	if (probe == INVALID_SOCKET)
	{
		return false;
	}

	const BOOL isExclusive= TRUE;
	sockaddr_in address= {};

	address.sin_family= AF_INET;
	address.sin_port= htons(u_short(port));
	inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
	setsockopt(probe, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&isExclusive),
			   int(sizeof(isExclusive)));

	const bool isTaken= bind(probe, reinterpret_cast<const sockaddr*>(&address), int(sizeof(address))) != 0;

	closesocket(probe);
	return isTaken;
}
#endif

const Json& getObject(const Json& object, const char* key)
{
	static const Json empty= Json::object();
	const auto found= object.find(key);
	return found != object.end() && found->is_object() ? *found : empty;
}
} // namespace

ClientProxy::ClientProxy(int port, int httpPort, SendToEditor sendToEditor, OnPublish onPublish)
	: m_port(port)
	, m_httpPort(httpPort)
	, m_sendToEditor(std::move(sendToEditor))
	, m_onPublish(std::move(onPublish))
{
	m_status.port= port;
}

ClientProxy::~ClientProxy() { setEditorPresent(false); }

void ClientProxy::setEditorPresent(bool isPresent)
{
	std::unique_ptr<rtc::WebSocketServer> stoppedServer;
	std::shared_ptr<rtc::WebSocket> droppedClient;

	{
		std::lock_guard<std::mutex> lock(m_mutex);

		if (isPresent == (m_server != nullptr))
		{
			return;
		}

		if (isPresent)
		{
			rtc::WebSocketServer::Configuration configuration;

			configuration.port= uint16_t(m_port);
			// Only a client on this machine may connect
			configuration.bindAddress= "127.0.0.1";

			try
			{
				if (isPortTaken(m_port))
				{
					throw std::runtime_error("the port is in use");
				}

				m_server= std::make_unique<rtc::WebSocketServer>(configuration);
				m_server->onClient([this](std::shared_ptr<rtc::WebSocket> socket)
								   { onClientConnected(std::move(socket)); });
				m_status.isListening= true;
				m_status.listenError.clear();
			}
			catch (const std::exception& error)
			{
				m_server.reset();
				m_status.isListening= false;
				m_status.listenError= std::string("port ") + std::to_string(m_port)
									  + " could not be opened. A MikanXR editor on this machine holds it. ("
									  + error.what() + ")";
			}

			return;
		}

		stoppedServer= std::move(m_server);
		droppedClient= std::move(m_client);
		m_isClientOpen= false;
		m_isClientGreeted= false;
		m_isClientInitialized= false;
		m_connectedEvent.clear();
		clearUntakenPublishes();
		m_status.isListening= false;
		m_status.hasClient= false;
		m_status.clientId.clear();
		m_status.target= ClientTarget();
	}

	// Closed with the lock released, since closing runs the socket's callbacks.
	if (droppedClient)
	{
		droppedClient->close();
	}

	if (stoppedServer)
	{
		stoppedServer->stop();
	}
}

void ClientProxy::onClientConnected(std::shared_ptr<rtc::WebSocket> socket)
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);

		// One client at a time: the editor holds one connection for this tap.
		if (m_client)
		{
			socket->close();
			return;
		}

		m_client= socket;
		m_isClientOpen= socket->isOpen();
		m_isClientGreeted= false;
		m_status.hasClient= true;
	}

	// The callbacks hold the socket weakly, so the socket does not keep itself alive.
	const std::weak_ptr<rtc::WebSocket> weakSocket= socket;

	socket->onOpen(
		[this, weakSocket]
		{
			if (const std::shared_ptr<rtc::WebSocket> opened= weakSocket.lock())
			{
				std::lock_guard<std::mutex> lock(m_mutex);

				if (m_client == opened)
				{
					m_isClientOpen= true;
					greetClient();
				}
			}
		});

	socket->onClosed(
		[this, weakSocket]
		{
			if (const std::shared_ptr<rtc::WebSocket> closed= weakSocket.lock())
			{
				onClientGone(closed);
			}
		});

	socket->onMessage(
		[this, weakSocket](rtc::message_variant data)
		{
			const std::shared_ptr<rtc::WebSocket> from= weakSocket.lock();

			// A Mikan client speaks text. Anything else is not its traffic.
			if (from && std::holds_alternative<std::string>(data))
			{
				onClientMessage(from, std::get<std::string>(data));
			}
		});

	std::lock_guard<std::mutex> lock(m_mutex);

	if (m_client == socket && socket->isOpen())
	{
		m_isClientOpen= true;
		greetClient();
	}
}

void ClientProxy::greetClient()
{
	if (m_client && m_isClientOpen && !m_isClientGreeted && !m_connectedEvent.empty())
	{
		m_client->send(m_connectedEvent);
		m_isClientGreeted= true;
	}
}

void ClientProxy::onClientMessage(const std::shared_ptr<rtc::WebSocket>& socket, const std::string& message)
{
	bool isPublish= false;

	{
		std::lock_guard<std::mutex> lock(m_mutex);

		if (m_client != socket)
		{
			return;
		}

		const Json request= Json::parse(message, nullptr, false);

		if (request.is_object())
		{
			const std::string method= getString(request, "method");
			const Json& params= getObject(request, "params");

			if (method == k_initRequest)
			{
				m_status.clientId= getString(getObject(params, "clientInfo"), "clientId");
				m_isClientInitialized= !m_status.clientId.empty();
			}
			else if (method == k_allocateRequest)
			{
				const Json& descriptor= getObject(params, "descriptor");
				const std::string depthType= getString(descriptor, "depth_buffer_type");
				const std::string shadowType= getString(descriptor, "shadow_buffer_type");

				m_status.target.clientId= m_status.clientId;
				m_status.target.cameraId= params.value("camera_id", -1);
				m_status.target.hasDepth= !depthType.empty() && depthType != "NODEPTH";
				m_status.target.hasShadow= !shadowType.empty() && shadowType != "NOSHADOW";
			}
			else if (method == k_freeRequest || method == k_disposeRequest)
			{
				m_status.target= ClientTarget();
				m_isClientInitialized= m_isClientInitialized && method != k_disposeRequest;
			}
			else if (method == k_publishRequest)
			{
				// The video frame the client rendered for. A client that runs
				// free gives -1, and so does a request without one.
				const auto frameIndex= params.find("frame_index");

				isPublish= true;
				m_status.publishes++;
				m_untakenPublishes++;
				m_untakenFrameIndex=
					frameIndex != params.end() && frameIndex->is_number_integer() ? frameIndex->get<int64_t>() : -1;
				m_untakenPublishMicros= nowMicros();
			}
		}

		m_status.requestsForwarded++;
	}

	if (isPublish && m_onPublish)
	{
		m_onPublish();
	}

	m_sendToEditor(message);
}

void ClientProxy::onClientGone(const std::shared_ptr<rtc::WebSocket>& socket)
{
	std::string disposeRequest;

	{
		std::lock_guard<std::mutex> lock(m_mutex);

		if (m_client != socket)
		{
			return;
		}

		// The editor holds the client's render targets under this connection.
		// A client that went without saying so has them freed on its behalf.
		if (m_isClientInitialized)
		{
			Json request;

			request["jsonrpc"]= "2.0";
			request["method"]= k_disposeRequest;
			request["params"]= Json{{"clientId", m_status.clientId}};
			request["id"]= std::string(k_ownRequestPrefix) + std::to_string(m_nextOwnRequest++);
			disposeRequest= request.dump();
		}

		m_client.reset();
		m_isClientOpen= false;
		m_isClientGreeted= false;
		m_isClientInitialized= false;
		clearUntakenPublishes();
		m_status.hasClient= false;
		m_status.clientId.clear();
		m_status.target= ClientTarget();
	}

	if (!disposeRequest.empty())
	{
		m_sendToEditor(disposeRequest);
	}
}

void ClientProxy::onEditorMessage(const std::string& message)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	const Json parsed= Json::parse(message, nullptr, false);

	if (parsed.is_object())
	{
		// The reply to a request the stand-in made itself
		const auto id= parsed.find("id");

		if (id != parsed.end() && id->is_string() && id->get<std::string>().rfind(k_ownRequestPrefix, 0) == 0)
		{
			return;
		}

		// The editor says this once, when the link comes up, which is before
		// any client is here. It is kept for each client that connects, with
		// the HTTP port a client on this machine can reach.
		if (getString(parsed, "method") == k_connectedEvent)
		{
			Json event= parsed;

			event["params"]["httpPort"]= m_httpPort;
			m_connectedEvent= event.dump();
			greetClient();
			return;
		}
	}

	if (m_client && m_isClientOpen && m_isClientGreeted)
	{
		m_client->send(message);
	}
}

uint64_t ClientProxy::takePublishes()
{
	int64_t frameIndex= -1;
	int64_t publishMicros= 0;

	return takePublishes(frameIndex, publishMicros);
}

uint64_t ClientProxy::takePublishes(int64_t& outFrameIndex, int64_t& outPublishMicros)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	const uint64_t publishes= m_untakenPublishes;

	outFrameIndex= m_untakenFrameIndex;
	outPublishMicros= m_untakenPublishMicros;
	clearUntakenPublishes();
	return publishes;
}

void ClientProxy::clearUntakenPublishes()
{
	m_untakenPublishes= 0;
	m_untakenFrameIndex= -1;
	m_untakenPublishMicros= 0;
}

ClientProxyStatus ClientProxy::getStatus() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_status;
}
} // namespace mikantap::app
