#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mikantap
{
// One server a peer connection may use to find a path to the other end.
struct IceServer
{
	enum class Kind : uint8_t
	{
		stun= 0,
		turnUdp= 1,
		turnTcp= 2,
		turnTls= 3,
	};

	Kind kind= Kind::stun;
	std::string host;
	uint16_t port= 0;
	// Empty for a STUN server
	std::string username;
	std::string credential;
};

// A member's place in a lobby, as it stood when the member entered it
struct LobbyEntry
{
	uint64_t ownId= 0;
	uint64_t ownerId= 0;
	// The code another member types to join
	std::string code;
	// True when the lobby's code stays its owner's after the owner leaves
	bool isHeld= false;
	std::vector<uint64_t> otherMembers;
};

// Why a lobby closed, where the member can act on it
enum class SignalingCloseKind
{
	other,
	// The lobby is a held one and its owner is not in it. It can be joined
	// once the owner has opened it again.
	ownerAway,
};

// How two ends find each other and trade the few messages that set up a peer
// connection. One object is one member of one lobby.
//
// Every callback runs on a thread the implementation owns, never inside a call
// the owner made into it.
class ISignaling
{
public:
	struct Callbacks
	{
		std::function<void(const LobbyEntry& entry)> onEntered;
		std::function<void(uint64_t member)> onMemberJoined;
		std::function<void(uint64_t member)> onMemberLeft;
		// A payload another member addressed to this one, exactly as it was sent
		std::function<void(uint64_t fromMember, const std::string& payload)> onPayload;
		// The answer to requestIceServers. Empty when the lobby has none to give.
		std::function<void(const std::vector<IceServer>& servers)> onIceServers;
		// The lobby is gone or the connection to it ended. Nothing follows this.
		std::function<void(const std::string& reason, SignalingCloseKind kind)> onClosed;
	};

	virtual ~ISignaling()= default;

	virtual void setCallbacks(Callbacks callbacks)= 0;

	// One of these starts the session. onEntered follows, or onClosed.
	virtual void createLobby(const std::string& memberName)= 0;
	virtual void joinLobby(const std::string& code, const std::string& memberName)= 0;

	// Opens a lobby whose code is held for the secret, 64 hexadecimal
	// characters the owner keeps and shows no one. With a code, the lobby held
	// under that code is opened again when it is still held for the secret.
	// With no code, or one no longer held, a new held lobby is opened.
	// LobbyEntry::code says which code it is, and LobbyEntry::isHeld is false
	// where the lobbies cannot be held, which leaves an ordinary lobby.
	virtual void openHeldLobby(const std::string& code, const std::string& secret, const std::string& memberName)= 0;

	// Delivered in order, and never dropped while both members are in the lobby
	virtual void sendTo(uint64_t member, const std::string& payload)= 0;

	// Asks the lobby for servers, TURN among them. onIceServers follows.
	virtual void requestIceServers()= 0;

	virtual void close()= 0;
};
} // namespace mikantap
