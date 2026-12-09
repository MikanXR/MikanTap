#include "Check.h"
#include "ClientProxy.h"

#include <nlohmann/json.hpp>
#include <rtc/rtc.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <variant>
#include <vector>

using namespace mikantap::app;
using Json= nlohmann::json;

// The stand-in for the editor, with a websocket client playing the Mikan
// client and the test playing the editor at the far end of the link.

namespace
{
constexpr int k_port= 47811;
constexpr int k_httpPort= 4321;
constexpr int k_timeoutMs= 5000;

// What the stand-in passed on to the editor
struct Editor
{
	std::mutex mutex;
	std::vector<std::string> received;

	ClientProxy::SendToEditor getSender()
	{
		return [this](const std::string& message)
		{
			std::lock_guard<std::mutex> lock(mutex);
			received.push_back(message);
			return true;
		};
	}

	std::vector<std::string> take()
	{
		std::lock_guard<std::mutex> lock(mutex);
		std::vector<std::string> taken;

		taken.swap(received);
		return taken;
	}

	size_t count()
	{
		std::lock_guard<std::mutex> lock(mutex);
		return received.size();
	}
};

// A Mikan client, as far as its socket goes
struct Client
{
	std::mutex mutex;
	std::vector<std::string> received;
	bool isOpen= false;
	bool isClosed= false;
	std::shared_ptr<rtc::WebSocket> socket;

	explicit Client(int port)
	{
		rtc::WebSocket::Configuration configuration;

		// The subprotocol a Mikan client offers
		configuration.protocols= {"Mikan-1"};
		// A refused connection is the end of it, with no second try
		configuration.maxOutstandingPings= 0;
		socket= std::make_shared<rtc::WebSocket>(configuration);

		socket->onOpen(
			[this]
			{
				std::lock_guard<std::mutex> lock(mutex);
				isOpen= true;
			});
		socket->onClosed(
			[this]
			{
				std::lock_guard<std::mutex> lock(mutex);
				isClosed= true;
			});
		socket->onError(
			[this](std::string)
			{
				std::lock_guard<std::mutex> lock(mutex);
				isClosed= true;
			});
		socket->onMessage(
			[this](rtc::message_variant data)
			{
				if (std::holds_alternative<std::string>(data))
				{
					std::lock_guard<std::mutex> lock(mutex);
					received.push_back(std::get<std::string>(data));
				}
			});

		socket->open("ws://127.0.0.1:" + std::to_string(port));
	}

	~Client()
	{
		socket->resetCallbacks();
		socket->close();
	}

	bool waitUntilOpen()
	{
		return waitFor(
			[this]
			{
				std::lock_guard<std::mutex> lock(mutex);
				return isOpen;
			},
			k_timeoutMs);
	}

	bool waitUntilClosed()
	{
		return waitFor(
			[this]
			{
				std::lock_guard<std::mutex> lock(mutex);
				return isClosed;
			},
			k_timeoutMs);
	}

	bool waitForMessages(size_t count)
	{
		return waitFor(
			[&]
			{
				std::lock_guard<std::mutex> lock(mutex);
				return received.size() >= count;
			},
			k_timeoutMs);
	}

	std::vector<std::string> take()
	{
		std::lock_guard<std::mutex> lock(mutex);
		std::vector<std::string> taken;

		taken.swap(received);
		return taken;
	}
};

std::string makeRequest(const char* method, const Json& params, int id)
{
	return Json{{"jsonrpc", "2.0"}, {"method", method}, {"params", params}, {"id", id}}.dump();
}

const std::string k_connectedEvent=
	Json{{"jsonrpc", "2.0"},
		 {"method", "MikanConnectedEvent"},
		 {"params", {{"httpPort", 8090}, {"isClientCompatible", true}, {"serverVersion", {{"version", 1}}}}}}
		.dump();

void testClientTraffic()
{
	std::printf("a client's requests, replies and events\n");

	Editor editor;
	std::atomic<int> publishesTold{0};
	ClientProxy proxy(k_port, k_httpPort, editor.getSender(), [&publishesTold] { publishesTold++; });

	// No editor, so no stand-in for one
	CHECK(!proxy.getStatus().isListening);

	proxy.setEditorPresent(true);
	CHECK(proxy.getStatus().isListening);
	CHECK(proxy.getStatus().listenError.empty());

	Client client(k_port);

	CHECK(client.waitUntilOpen());
	CHECK(waitFor([&] { return proxy.getStatus().hasClient; }, k_timeoutMs));

	// The editor has not said hello yet, so neither has the stand-in. An
	// event from the editor before that is not the client's to see either.
	proxy.onEditorMessage(Json{{"jsonrpc", "2.0"}, {"method", "MikanAppStageChangedEvent"}, {"params", {}}}.dump());
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	CHECK(client.take().empty());

	// The editor's hello reaches the client with this machine's HTTP port.
	proxy.onEditorMessage(k_connectedEvent);
	CHECK(client.waitForMessages(1));

	{
		const std::vector<std::string> greeting= client.take();

		CHECK(greeting.size() == 1);

		if (greeting.size() == 1)
		{
			const Json event= Json::parse(greeting[0], nullptr, false);

			CHECK(event.value("method", "") == "MikanConnectedEvent");
			CHECK(event["params"].value("httpPort", 0) == k_httpPort);
			CHECK(event["params"].value("isClientCompatible", false));
		}
	}

	// Requests go to the editor as they were sent, and the stand-in reads
	// where the client's pictures will be.
	const std::string init= makeRequest("InitClientRequest", {{"clientInfo", {{"clientId", "TestClient"}}}}, 1);
	const std::string allocate= makeRequest("AllocateCameraRenderTargetTextures",
											{{"camera_id", 1002},
											 {"descriptor",
											  {{"color_buffer_type", "BGRA32"},
											   {"depth_buffer_type", "PACK_DEPTH_RGBA"},
											   {"shadow_buffer_type", "NOSHADOW"}}}},
											2);

	client.socket->send(init);
	client.socket->send(allocate);
	CHECK(waitFor([&] { return editor.count() >= 2; }, k_timeoutMs));
	CHECK(editor.take() == (std::vector<std::string>{init, allocate}));

	{
		const ClientProxyStatus status= proxy.getStatus();

		CHECK(status.clientId == "TestClient");
		CHECK(status.target.isSet());
		CHECK(status.target.cameraId == 1002);
		CHECK(status.target.hasDepth && !status.target.hasShadow);
		CHECK(status.target.getSenderPrefix() == "TestClient_camera1002");
		CHECK(status.requestsForwarded == 2);
	}

	// Each publish is counted once.
	const std::string publish=
		makeRequest("PublishCameraRenderTargetTextures", {{"camera_id", 1002}, {"frame_index", -1}}, 3);

	CHECK(proxy.takePublishes() == 0);
	client.socket->send(publish);
	client.socket->send(publish);
	CHECK(waitFor([&] { return editor.count() >= 2; }, k_timeoutMs));
	CHECK(proxy.takePublishes() == 2);
	CHECK(proxy.takePublishes() == 0);
	// Each publish is told as it passes, and nothing else is.
	CHECK(publishesTold.load() == 2);
	editor.take();

	// With the count comes the newest publish: its frame index and when it
	// passed through. Several in one take give the last one's.
	{
		int64_t frameIndex= 0;
		int64_t publishMicros= -1;

		CHECK(proxy.takePublishes(frameIndex, publishMicros) == 0);
		CHECK(frameIndex == -1 && publishMicros == 0);

		client.socket->send(
			makeRequest("PublishCameraRenderTargetTextures", {{"camera_id", 1002}, {"frame_index", 41}}, 5));
		client.socket->send(
			makeRequest("PublishCameraRenderTargetTextures", {{"camera_id", 1002}, {"frame_index", 42}}, 6));
		CHECK(waitFor([&] { return editor.count() >= 2; }, k_timeoutMs));
		CHECK(proxy.takePublishes(frameIndex, publishMicros) == 2);
		CHECK(frameIndex == 42);
		CHECK(publishMicros > 0);
		editor.take();

		// A client that runs free says -1.
		frameIndex= 0;
		client.socket->send(publish);
		CHECK(waitFor([&] { return editor.count() >= 1; }, k_timeoutMs));
		CHECK(proxy.takePublishes(frameIndex, publishMicros) == 1);
		CHECK(frameIndex == -1);
		editor.take();

		// A publish that names no frame reads as one that runs free.
		frameIndex= 0;
		client.socket->send(makeRequest("PublishCameraRenderTargetTextures", {{"camera_id", 1002}}, 7));
		CHECK(waitFor([&] { return editor.count() >= 1; }, k_timeoutMs));
		CHECK(proxy.takePublishes(frameIndex, publishMicros) == 1);
		CHECK(frameIndex == -1);
		CHECK(publishMicros > 0);
		editor.take();
	}

	// Replies and events come back as the editor sent them.
	const std::string reply= Json{{"jsonrpc", "2.0"}, {"id", 2}, {"result", Json::object()}}.dump();
	const std::string event=
		Json{{"jsonrpc", "2.0"}, {"method", "MikanCameraNewPropertiesEvent"}, {"params", {{"camera_id", 1002}}}}.dump();

	proxy.onEditorMessage(reply);
	proxy.onEditorMessage(event);
	// The reply to a request the stand-in made itself is not the client's.
	proxy.onEditorMessage(Json{{"jsonrpc", "2.0"}, {"id", "tap-1"}, {"result", Json::object()}}.dump());
	CHECK(client.waitForMessages(2));
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	CHECK(client.take() == (std::vector<std::string>{reply, event}));

	// A second client is turned away, and the first is not disturbed.
	{
		Client second(k_port);

		CHECK(second.waitUntilClosed());
	}

	CHECK(proxy.getStatus().hasClient);
	CHECK(proxy.getStatus().clientId == "TestClient");

	// A freed render target is no longer where pictures are.
	client.socket->send(makeRequest("FreeCameraRenderTargetTextures", {{"camera_id", 1002}}, 4));
	CHECK(waitFor([&] { return !proxy.getStatus().target.isSet(); }, k_timeoutMs));
	editor.take();

	// A client that goes without saying so is disposed of on its behalf.
	client.socket->close();
	CHECK(waitFor([&] { return !proxy.getStatus().hasClient; }, k_timeoutMs));
	CHECK(waitFor([&] { return editor.count() >= 1; }, k_timeoutMs));

	{
		const std::vector<std::string> sent= editor.take();

		CHECK(sent.size() == 1);

		if (sent.size() == 1)
		{
			const Json dispose= Json::parse(sent[0], nullptr, false);

			CHECK(dispose.value("method", "") == "DisposeClientRequest");
			CHECK(dispose["params"].value("clientId", "") == "TestClient");
			CHECK(dispose["id"].is_string() && dispose["id"].get<std::string>().rfind("tap-", 0) == 0);
		}
	}

	CHECK(proxy.getStatus().clientId.empty());
}

void testSecondClientAfterFirst()
{
	std::printf("the next client is greeted as the first was\n");

	Editor editor;
	ClientProxy proxy(k_port, k_httpPort, editor.getSender());

	proxy.setEditorPresent(true);
	proxy.onEditorMessage(k_connectedEvent);

	for (int round= 0; round < 2; round++)
	{
		Client client(k_port);

		CHECK(client.waitUntilOpen());
		// The hello was kept from when the link came up.
		CHECK(client.waitForMessages(1));
		client.socket->close();
		CHECK(waitFor([&] { return !proxy.getStatus().hasClient; }, k_timeoutMs));
	}

	// Neither said who it was, so there was nothing to dispose of.
	CHECK(editor.count() == 0);
}

void testEditorGone()
{
	std::printf("the editor goes\n");

	Editor editor;
	ClientProxy proxy(k_port, k_httpPort, editor.getSender());

	proxy.setEditorPresent(true);
	proxy.onEditorMessage(k_connectedEvent);

	Client client(k_port);

	CHECK(client.waitUntilOpen());
	CHECK(client.waitForMessages(1));
	client.socket->send(makeRequest("InitClientRequest", {{"clientInfo", {{"clientId", "TestClient"}}}}, 1));
	CHECK(waitFor([&] { return proxy.getStatus().clientId == "TestClient"; }, k_timeoutMs));

	// With the editor goes the client's connection, and the stand-in.
	proxy.setEditorPresent(false);
	CHECK(client.waitUntilClosed());
	CHECK(!proxy.getStatus().isListening);
	CHECK(!proxy.getStatus().hasClient);

	Client late(k_port);

	CHECK(late.waitUntilClosed());

	// The editor is back: the stand-in listens again, and says hello only
	// once the editor has said it again.
	proxy.setEditorPresent(true);

	Client next(k_port);

	CHECK(next.waitUntilOpen());
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	CHECK(next.take().empty());
	proxy.onEditorMessage(k_connectedEvent);
	CHECK(next.waitForMessages(1));
}

void testPortTaken()
{
	std::printf("the port is taken\n");

	Editor editor;
	ClientProxy first(k_port, k_httpPort, editor.getSender());
	ClientProxy second(k_port, k_httpPort, editor.getSender());

	first.setEditorPresent(true);
	second.setEditorPresent(true);

	CHECK(first.getStatus().isListening);
	CHECK(!second.getStatus().isListening);
	std::printf("  %s\n", second.getStatus().listenError.c_str());
	CHECK(!second.getStatus().listenError.empty());
}
} // namespace

int main()
{
	testClientTraffic();
	testSecondClientAfterFirst();
	testEditorGone();
	testPortTaken();
	return finishTests("test_client_proxy");
}
