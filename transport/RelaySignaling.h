#pragma once

#include "Signaling.h"

#include <memory>
#include <string>

namespace mikantap
{
// A member of one lobby on a relay server, reached over a websocket.
//
// It speaks the newest relay protocol it knows. When the relay it reaches
// only speaks the one before, which has no way to ask for servers, it
// connects again speaking that and answers requestIceServers with none.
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
	void sendTo(uint64_t member, const std::string& payload) override;
	void requestIceServers() override;
	void close() override;

private:
	class Impl;
	std::unique_ptr<Impl> m_impl;
};
} // namespace mikantap
