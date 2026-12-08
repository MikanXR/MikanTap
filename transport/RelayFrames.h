#pragma once

#include "Signaling.h"

#include <cstdint>
#include <string>
#include <vector>

// The relay's binary frames: one type byte, then little-endian fields.

namespace mikantap::relay
{
constexpr uint16_t k_protocolVersion= 3;
// The oldest version this client speaks, the first with servers to ask for,
// and the first with held lobbies
constexpr uint16_t k_oldestProtocolVersion= 1;
constexpr uint16_t k_turnProtocolVersion= 2;
constexpr uint16_t k_holdProtocolVersion= 3;

constexpr uint8_t k_frameHello= 0x01;
constexpr uint8_t k_frameTurnRequest= 0x04;
constexpr uint8_t k_frameReliable= 0x10;
constexpr uint8_t k_frameWelcome= 0x81;
constexpr uint8_t k_frameMemberJoined= 0x82;
constexpr uint8_t k_frameMemberLeft= 0x83;
constexpr uint8_t k_frameTurnServers= 0x86;
constexpr uint8_t k_frameClosed= 0x8E;
constexpr uint8_t k_frameError= 0x8F;

constexpr uint8_t k_closedBadVersion= 3;
constexpr uint8_t k_closedOwnerAway= 8;
constexpr uint8_t k_closedNotHeld= 9;
constexpr uint8_t k_errorTurnUnavailable= 3;

// The flags a hello and a welcome end with from the version with held lobbies
constexpr uint8_t k_helloFlagHold= 0x01;
constexpr uint8_t k_welcomeFlagHeld= 0x01;

constexpr size_t k_secretSize= 32;

using Frame= std::vector<uint8_t>;

// The flags are written from the version with held lobbies on, and left out
// of a hello of an earlier version.
Frame buildHello(uint16_t version, const uint8_t* secret, uint8_t memberCap, const std::string& name, uint8_t flags= 0);
Frame buildTurnRequest();
Frame buildReliable(uint64_t member, const std::string& payload);

struct Welcome
{
	uint16_t version= 0;
	LobbyEntry entry;
	std::string dataCenter;
};

// Each parser takes a whole frame, type byte included, and returns false
// when the frame is another type or ends short.
bool parseWelcome(const Frame& frame, Welcome& welcome);
bool parseMember(const Frame& frame, uint8_t type, uint64_t& member);
bool parseReliable(const Frame& frame, uint64_t& fromMember, std::string& payload);
// A server of a kind this client does not know is left out.
bool parseTurnServers(const Frame& frame, std::vector<IceServer>& servers);
// Reads a closed or an error frame.
bool parseNotice(const Frame& frame, uint8_t type, uint8_t& code, std::string& text);

// A lobby's code is its 40-bit id as 8 characters, most significant first.
std::string codeOfLobby(uint64_t lobbyId);

// Reads a member's secret from 64 hexadecimal characters into k_secretSize
// bytes. False when the text is anything else.
bool parseSecret(const std::string& hex, uint8_t* secret);
} // namespace mikantap::relay
