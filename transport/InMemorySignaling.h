#pragma once

#include "Signaling.h"

#include <memory>

namespace mikantap
{
// Lobbies that live inside one process, for tests. Each member it hands out
// behaves as a member of a relay lobby does: codes, joins, ordered payloads,
// a lobby that closes for the other member when its owner closes, and a held
// lobby whose code stays its secret's while its owner is away. It has no
// servers to give, so requestIceServers is answered with none.
//
// Every member's callbacks run on one thread the hub owns. A member may be
// closed from inside one of its callbacks, and destroyed from any thread but
// that one. Members may outlive the hub, and then hear nothing more.
class InMemorySignalingHub
{
public:
	InMemorySignalingHub();
	~InMemorySignalingHub();

	std::unique_ptr<ISignaling> createMember();

	// Ends the hold on a code whose owner is away, as a relay does when the
	// hold's time runs out.
	void lapseHold(const std::string& code);

	struct State;

private:
	std::shared_ptr<State> m_state;
};
} // namespace mikantap
