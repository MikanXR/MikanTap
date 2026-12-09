#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace rtc
{
class WebSocket;
class WebSocketServer;
} // namespace rtc

// The stand-in for the editor on this machine. A Mikan client connects to it
// by websocket as it would to an editor here. Every request the client sends
// goes to the real editor over the link, and every reply and event comes back.
// The stand-in reads a few of them on the way, to learn which Spout senders
// the client publishes its pictures on and when it has published.

namespace mikantap::app
{
// The port a MikanXR editor listens on, which is where a client looks for one
constexpr int k_editorClientPort= 8080;

// Where a client's pictures are
struct ClientTarget
{
	std::string clientId;
	int cameraId= -1;
	bool hasDepth= false;
	bool hasShadow= false;

	bool isSet() const { return !clientId.empty() && cameraId >= 0; }
	// The name the client's three senders share: <prefix>_color, _depth, _shadow
	std::string getSenderPrefix() const { return clientId + "_camera" + std::to_string(cameraId); }

	bool operator==(const ClientTarget& other) const
	{
		return clientId == other.clientId && cameraId == other.cameraId && hasDepth == other.hasDepth
			   && hasShadow == other.hasShadow;
	}
};

struct ClientProxyStatus
{
	bool isListening= false;
	// Why the port could not be opened. Empty when it could.
	std::string listenError;
	int port= 0;
	bool hasClient= false;
	// The client's name for itself, once it has said it
	std::string clientId;
	ClientTarget target;
	uint64_t requestsForwarded= 0;
	uint64_t publishes= 0;
};

class ClientProxy
{
public:
	// Sends one message to the editor. False when there is no link to send on.
	// Called from the stand-in's own threads, never while it holds its lock.
	using SendToEditor= std::function<bool(const std::string& message)>;

	// Told that the client has published, so its pictures can be read at once.
	// Called from the stand-in's own threads, never while it holds its lock.
	using OnPublish= std::function<void()>;

	// httpPort is what a client is told the editor's HTTP port is
	ClientProxy(int port, int httpPort, SendToEditor sendToEditor, OnPublish onPublish= nullptr);
	~ClientProxy();

	ClientProxy(const ClientProxy&)= delete;
	ClientProxy& operator=(const ClientProxy&)= delete;

	// The link to the editor came up or went down. The stand-in listens only
	// while it is up, so a client's own reconnecting finds it when the editor
	// is there. Going down closes the client's connection.
	void setEditorPresent(bool isPresent);

	// A message from the editor that is a client's traffic: a reply, or an event
	void onEditorMessage(const std::string& message);

	// How many times the client has published since the last call
	uint64_t takePublishes();

	// The same, with the newest of those publishes: the frame index the client
	// gave it, which is -1 when it gave none, and when it passed through, on
	// nowMicros(). -1 and 0 when there was no publish.
	uint64_t takePublishes(int64_t& outFrameIndex, int64_t& outPublishMicros);

	ClientProxyStatus getStatus() const;

private:
	void onClientConnected(std::shared_ptr<rtc::WebSocket> socket);
	void onClientMessage(const std::shared_ptr<rtc::WebSocket>& socket, const std::string& message);
	void onClientGone(const std::shared_ptr<rtc::WebSocket>& socket);
	// Sends the client what the editor said when the link came up, when both
	// are there. Called with m_mutex held.
	void greetClient();
	// Forgets the publishes nobody took. Called with m_mutex held.
	void clearUntakenPublishes();

	const int m_port;
	const int m_httpPort;
	const SendToEditor m_sendToEditor;
	const OnPublish m_onPublish;

	mutable std::mutex m_mutex;
	std::unique_ptr<rtc::WebSocketServer> m_server;
	std::shared_ptr<rtc::WebSocket> m_client;
	bool m_isClientOpen= false;
	bool m_isClientGreeted= false;
	// The client has said who it is, so the editor holds state under its name
	bool m_isClientInitialized= false;
	// The editor's connected event, with this machine's HTTP port in it
	std::string m_connectedEvent;
	ClientProxyStatus m_status;
	uint64_t m_untakenPublishes= 0;
	// The newest untaken publish: its frame index and when it passed through
	int64_t m_untakenFrameIndex= -1;
	int64_t m_untakenPublishMicros= 0;
	uint64_t m_nextOwnRequest= 1;
};
} // namespace mikantap::app
