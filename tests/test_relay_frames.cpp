#include "Check.h"
#include "RelayFrames.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

using mikantap::IceServer;
namespace relay= mikantap::relay;

namespace
{
void appendU16(relay::Frame& frame, uint16_t value)
{
	frame.push_back(uint8_t(value));
	frame.push_back(uint8_t(value >> 8));
}

void appendU64(relay::Frame& frame, uint64_t value)
{
	for (int index= 0; index < 8; index++)
	{
		frame.push_back(uint8_t(value >> (8 * index)));
	}
}

void appendStr8(relay::Frame& frame, const std::string& text)
{
	frame.push_back(uint8_t(text.size()));
	frame.insert(frame.end(), text.begin(), text.end());
}

void appendStr16(relay::Frame& frame, const std::string& text)
{
	appendU16(frame, uint16_t(text.size()));
	frame.insert(frame.end(), text.begin(), text.end());
}

void appendServer(relay::Frame& frame, uint8_t kind, const std::string& host, uint16_t port,
				  const std::string& username, const std::string& credential)
{
	frame.push_back(kind);
	appendStr8(frame, host);
	appendU16(frame, port);
	appendStr8(frame, username);
	appendStr16(frame, credential);
}

void testTurnServers()
{
	// A credential longer than one length byte could hold
	const std::string longCredential(300, 'k');
	relay::Frame frame= {relay::k_frameTurnServers, 5};

	appendServer(frame, 0, "stun.example.org", 3478, "", "");
	appendServer(frame, 1, "turn.example.org", 3478, "user-a", "secret-a");
	// A kind this client does not know, which it has to pass over
	appendServer(frame, 9, "future.example.org", 1, "x", "y");
	appendServer(frame, 2, "turn.example.org", 80, "user-b", longCredential);
	appendServer(frame, 3, "turn.example.org", 5349, "user-c", "secret-c");

	std::vector<IceServer> servers;

	CHECK(relay::parseTurnServers(frame, servers));
	CHECK(servers.size() == 4);

	if (servers.size() == 4)
	{
		CHECK(servers[0].kind == IceServer::Kind::stun);
		CHECK(servers[0].host == "stun.example.org");
		CHECK(servers[0].port == 3478);
		CHECK(servers[0].username.empty() && servers[0].credential.empty());

		CHECK(servers[1].kind == IceServer::Kind::turnUdp);
		CHECK(servers[1].host == "turn.example.org");
		CHECK(servers[1].port == 3478);
		CHECK(servers[1].username == "user-a" && servers[1].credential == "secret-a");

		CHECK(servers[2].kind == IceServer::Kind::turnTcp);
		CHECK(servers[2].port == 80);
		CHECK(servers[2].username == "user-b" && servers[2].credential == longCredential);

		CHECK(servers[3].kind == IceServer::Kind::turnTls);
		CHECK(servers[3].port == 5349);
		CHECK(servers[3].username == "user-c" && servers[3].credential == "secret-c");
	}

	// An empty list is a good answer.
	CHECK(relay::parseTurnServers(relay::Frame{relay::k_frameTurnServers, 0}, servers));
	CHECK(servers.empty());

	// A frame cut short gives nothing, not the servers before the cut.
	relay::Frame cut(frame.begin(), frame.end() - 4);
	CHECK(!relay::parseTurnServers(cut, servers));
	CHECK(servers.empty());

	CHECK(!relay::parseTurnServers(relay::Frame{relay::k_frameWelcome, 0}, servers));
	CHECK(!relay::parseTurnServers(relay::Frame{}, servers));
}

void testHello()
{
	uint8_t secret[relay::k_secretSize];

	for (size_t index= 0; index < relay::k_secretSize; index++)
	{
		secret[index]= uint8_t(index + 1);
	}

	const relay::Frame hello= relay::buildHello(relay::k_turnProtocolVersion, secret, 2, "tap");

	CHECK(hello.size() == 1 + 2 + 32 + 1 + 1 + 3);

	if (hello.size() == 40)
	{
		CHECK(hello[0] == relay::k_frameHello);
		CHECK(hello[1] == 2 && hello[2] == 0);
		CHECK(hello[3] == 1 && hello[34] == 32);
		CHECK(hello[35] == 2);
		CHECK(hello[36] == 3);
		CHECK(std::string(hello.begin() + 37, hello.end()) == "tap");
	}

	CHECK(relay::buildHello(relay::k_oldestProtocolVersion, secret, 2, "tap")[1] == 1);
	// A name longer than the relay takes is cut to what it takes.
	CHECK(relay::buildHello(2, secret, 2, std::string(200, 'n')).size() == 1 + 2 + 32 + 1 + 1 + 63);

	// The version with held lobbies ends its hello with the flags, and the
	// versions before it take none, asked for or not.
	const relay::Frame held= relay::buildHello(relay::k_holdProtocolVersion, secret, 2, "tap", relay::k_helloFlagHold);
	const relay::Frame plain= relay::buildHello(relay::k_holdProtocolVersion, secret, 2, "tap");

	static_assert(relay::k_protocolVersion >= relay::k_holdProtocolVersion, "this client asks for held lobbies");
	CHECK(held.size() == hello.size() + 1 && plain.size() == hello.size() + 1);
	CHECK(held[1] == 3 && held.back() == relay::k_helloFlagHold);
	CHECK(plain.back() == 0);
	CHECK(std::equal(hello.begin() + 3, hello.end(), held.begin() + 3));
	CHECK(relay::buildHello(relay::k_turnProtocolVersion, secret, 2, "tap", relay::k_helloFlagHold) == hello);

	CHECK(relay::buildTurnRequest() == relay::Frame{relay::k_frameTurnRequest});
}

void testSecret()
{
	uint8_t secret[relay::k_secretSize]= {};
	std::string hex;

	for (size_t index= 0; index < relay::k_secretSize; index++)
	{
		hex+= index % 2 == 0 ? "0a" : "F1";
	}

	CHECK(relay::parseSecret(hex, secret));
	CHECK(secret[0] == 0x0A && secret[1] == 0xF1 && secret[31] == 0xF1);

	CHECK(!relay::parseSecret("", secret));
	CHECK(!relay::parseSecret(hex.substr(2), secret));
	CHECK(!relay::parseSecret(hex + "00", secret));

	hex[10]= 'g';
	CHECK(!relay::parseSecret(hex, secret));
}

void testWelcome()
{
	relay::Frame frame= {relay::k_frameWelcome};

	appendU16(frame, 2);
	appendU64(frame, 0x1111);
	// Lobby id 33 is the code 00000011.
	appendU64(frame, 33);
	appendU64(frame, 0x2222);
	frame.push_back(2);
	appendStr8(frame, "SEA");
	// Two members: the owner, with one key of data, and this one
	frame.push_back(2);
	appendU64(frame, 0x2222);
	appendStr8(frame, "host");
	frame.push_back(1);
	appendStr8(frame, "key");
	appendStr16(frame, "value");
	appendU64(frame, 0x1111);
	appendStr8(frame, "tap");
	frame.push_back(0);
	// The lobby's own data
	frame.push_back(0);

	relay::Welcome welcome;

	CHECK(relay::parseWelcome(frame, welcome));
	CHECK(welcome.version == 2);
	CHECK(welcome.entry.ownId == 0x1111);
	CHECK(welcome.entry.ownerId == 0x2222);
	CHECK(welcome.entry.code == "00000011");
	CHECK(welcome.dataCenter == "SEA");
	CHECK(welcome.entry.otherMembers == std::vector<uint64_t>{0x2222});
	CHECK(!welcome.entry.isHeld);

	relay::Frame cut(frame.begin(), frame.begin() + 30);
	CHECK(!relay::parseWelcome(cut, welcome));

	// The version with held lobbies ends its welcome with the flags.
	relay::Frame later= frame;

	later[1]= uint8_t(relay::k_holdProtocolVersion);
	CHECK(!relay::parseWelcome(later, welcome));

	later.push_back(relay::k_welcomeFlagHeld);
	CHECK(relay::parseWelcome(later, welcome));
	CHECK(welcome.version == relay::k_holdProtocolVersion);
	CHECK(welcome.entry.isHeld);
	CHECK(welcome.entry.code == "00000011");

	// A flag this client does not know changes nothing it reads.
	later.back()= 0x02;
	CHECK(relay::parseWelcome(later, welcome));
	CHECK(!welcome.entry.isHeld);
}

void testOtherFrames()
{
	// A payload crosses untouched, zero bytes and all.
	const std::string payload= std::string("O") + std::string(3, '\0') + "sdp";
	relay::Frame reliable= relay::buildReliable(0x0102030405060708ull, payload);

	CHECK(reliable.size() == 9 + payload.size());
	CHECK(reliable[0] == relay::k_frameReliable && reliable[1] == 0x08 && reliable[8] == 0x01);

	uint64_t member= 0;
	std::string text;

	CHECK(relay::parseReliable(reliable, member, text));
	CHECK(member == 0x0102030405060708ull);
	CHECK(text == payload);

	// A member that joins is named after its id, which this client skips.
	relay::Frame joined= {relay::k_frameMemberJoined};
	appendU64(joined, 77);
	appendStr8(joined, "tap");

	CHECK(relay::parseMember(joined, relay::k_frameMemberJoined, member) && member == 77);
	CHECK(!relay::parseMember(joined, relay::k_frameMemberLeft, member));

	relay::Frame closed= {relay::k_frameClosed, relay::k_closedBadVersion};
	appendStr8(closed, "bad_version");

	uint8_t code= 0;

	CHECK(relay::parseNotice(closed, relay::k_frameClosed, code, text));
	CHECK(code == relay::k_closedBadVersion && text == "bad_version");
	CHECK(!relay::parseNotice(closed, relay::k_frameError, code, text));

	CHECK(relay::codeOfLobby(0) == "00000000");
	CHECK(relay::codeOfLobby(0xFFFFFFFFFFull) == "ZZZZZZZZ");
}
} // namespace

int main()
{
	testTurnServers();
	testHello();
	testSecret();
	testWelcome();
	testOtherFrames();
	return finishTests("test_relay_frames");
}
