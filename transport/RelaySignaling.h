#pragma once

#include "Signaling.h"

#include <memory>
#include <string>

namespace mikantap
{
// A member of one lobby on a relay server, reached over a websocket.
//
// It speaks the newest relay protocol it knows. When the relay it reaches
// speaks only an earlier one, it connects again speaking the one before, as
// often as it takes. A relay that cannot hold a lobby gives an ordinary one,
// and one with no way to ask for servers answers requestIceServers with none.
//
// It may be closed from inside one of its callbacks, and destroyed from any
// thread but the one its callbacks run on.
class RelaySignaling final : public ISignaling
{
public:
	explicit RelaySignaling(std::string relayUrl);
	~RelaySignaling() override;

	void setCallbacks(Callbacks callbacks) override;
	void createLobby(const std::string& memberName) override;
	void joinLobby(const std::string& code, const std::string& memberName) override;
	void openHeldLobby(const std::string& code, const std::string& secret, const std::string& memberName) override;
	void sendTo(uint64_t member, const std::string& payload) override;
	void requestIceServers() override;
	void close() override;

private:
	class Impl;
	std::unique_ptr<Impl> m_impl;
};
} // namespace mikantap
