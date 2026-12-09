#include "Check.h"
#include "RelaySignaling.h"

#include <atomic>
#include <mutex>
#include <string>

using namespace mikantap;

namespace
{
// What one signaling reported when it closed
struct Closed
{
	std::atomic<int> count{0};
	std::mutex mutex;
	std::string reason;
};

void watchClosed(RelaySignaling& signaling, Closed& closed)
{
	ISignaling::Callbacks callbacks;

	callbacks.onClosed= [&closed](const std::string& reason, SignalingCloseKind)
	{
		{
			std::lock_guard<std::mutex> lock(closed.mutex);
			closed.reason= reason;
		}

		closed.count++;
	};

	signaling.setCallbacks(std::move(callbacks));
}

std::string reasonOf(Closed& closed)
{
	std::lock_guard<std::mutex> lock(closed.mutex);
	return closed.reason;
}

// The socket refuses an address it cannot use before it connects to anything.
void testRefusedAddress(const char* name, const std::string& relayUrl)
{
	std::printf("%s\n", name);

	Closed closed;
	RelaySignaling signaling(relayUrl);

	watchClosed(signaling, closed);
	signaling.createLobby("test");

	CHECK(waitFor([&closed] { return closed.count > 0; }, 5000));
	CHECK(reasonOf(closed).find("the connection to the relay failed") == 0);

	// Closed once, and a second request on a closed signaling does nothing.
	signaling.createLobby("test");
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	CHECK(closed.count == 1);

	signaling.close();
}

// Nothing listens on the port, so the socket opens and then fails to connect.
void testNothingListening()
{
	std::printf("nothing listening\n");

	Closed closed;
	RelaySignaling signaling("ws://127.0.0.1:9");

	watchClosed(signaling, closed);
	signaling.joinLobby("ABCDEF", "test");

	CHECK(waitFor([&closed] { return closed.count > 0; }, 20000));
	CHECK(reasonOf(closed).find("TCP connection failed") != std::string::npos);
	CHECK(closed.count == 1);
}

// Destroyed while the socket is still connecting
void testDestroyedWhileConnecting()
{
	std::printf("destroyed while connecting\n");

	Closed closed;

	{
		RelaySignaling signaling("ws://127.0.0.1:9");

		watchClosed(signaling, closed);
		signaling.createLobby("test");
	}

	CHECK(closed.count == 0);
}
} // namespace

int main()
{
	testRefusedAddress("a scheme that is not a websocket's", "http://127.0.0.1:9");
	testRefusedAddress("an address with no host", "ws://");
	testNothingListening();
	testDestroyedWhileConnecting();

	return finishTests("test_relay_signaling");
}
