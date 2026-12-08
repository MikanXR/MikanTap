#include "InMemorySignaling.h"

#include "RelayFrames.h"
#include "Worker.h"

#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace mikantap
{
namespace
{
constexpr size_t k_memberCap= 2;

struct Member
{
	ISignaling::Callbacks callbacks;
	// Empty until the member is in a lobby
	std::string lobbyCode;
	// Nothing more is delivered once this is set.
	bool isClosed= false;
	// True while the hub's thread is inside one of this member's callbacks
	bool isInCallback= false;
};

// A held lobby keeps its entry, with no owner and no members, after its owner
// leaves, until its secret opens it again or its hold lapses.
struct Lobby
{
	uint64_t ownerId= 0;
	std::vector<uint64_t> members;
	// Empty for a lobby that is not held
	std::string holdSecret;
};
} // namespace

struct InMemorySignalingHub::State
{
	std::mutex mutex;
	std::condition_variable callbackDone;
	std::map<uint64_t, Member> members;
	std::map<std::string, Lobby> lobbies;
	uint64_t nextMemberId= 1;
	uint64_t nextLobbyId= 1;
	// Declared last, so it stops before anything its tasks use is destroyed.
	Worker worker;

	// Runs one of a member's callbacks on the hub's thread, unless the member
	// has closed. pick takes the member's callbacks and returns the call to make.
	template <typename Pick>
	void deliver(uint64_t memberId, Pick pick)
	{
		std::function<void()> call;

		{
			std::lock_guard<std::mutex> lock(mutex);
			const auto member= members.find(memberId);

			if (member == members.end() || member->second.isClosed)
			{
				return;
			}

			call= pick(member->second.callbacks);

			if (!call)
			{
				return;
			}

			member->second.isInCallback= true;
		}

		call();

		{
			std::lock_guard<std::mutex> lock(mutex);
			const auto member= members.find(memberId);

			if (member != members.end())
			{
				member->second.isInCallback= false;
			}
		}

		callbackDone.notify_all();
	}

	// Tells a member its lobby is gone and stops delivering to it.
	void deliverClosed(uint64_t memberId, const std::string& reason, SignalingCloseKind kind= SignalingCloseKind::other)
	{
		deliver(memberId,
				[&reason, kind](const ISignaling::Callbacks& callbacks) -> std::function<void()>
				{
					if (!callbacks.onClosed)
					{
						return {};
					}

					return [onClosed= callbacks.onClosed, reason, kind] { onClosed(reason, kind); };
				});

		std::lock_guard<std::mutex> lock(mutex);
		const auto member= members.find(memberId);

		if (member != members.end())
		{
			member->second.isClosed= true;
			member->second.lobbyCode.clear();
		}
	}

	// Takes a member out of its lobby, and closes the lobby when it owned it.
	// Hub thread only.
	void leaveLobby(uint64_t memberId, const std::string& lobbyCode)
	{
		std::vector<uint64_t> others;
		bool wasOwner= false;

		{
			std::lock_guard<std::mutex> lock(mutex);
			const auto lobby= lobbies.find(lobbyCode);

			if (lobby == lobbies.end())
			{
				return;
			}

			wasOwner= lobby->second.ownerId == memberId;

			for (uint64_t other : lobby->second.members)
			{
				if (other != memberId)
				{
					others.push_back(other);
				}
			}

			if (!wasOwner)
			{
				lobby->second.members= others;
			}
			else if (lobby->second.holdSecret.empty())
			{
				lobbies.erase(lobby);
			}
			else
			{
				lobby->second.ownerId= 0;
				lobby->second.members.clear();
			}
		}

		for (uint64_t other : others)
		{
			if (wasOwner)
			{
				deliverClosed(other, "the lobby's owner left");
			}
			else
			{
				deliver(other,
						[memberId](const ISignaling::Callbacks& callbacks) -> std::function<void()>
						{
							if (!callbacks.onMemberLeft)
							{
								return {};
							}

							return [onMemberLeft= callbacks.onMemberLeft, memberId] { onMemberLeft(memberId); };
						});
			}
		}
	}
};

namespace
{
class InMemoryMember final : public ISignaling
{
public:
	InMemoryMember(std::shared_ptr<InMemorySignalingHub::State> state, uint64_t id)
		: m_state(std::move(state))
		, m_id(id)
	{
	}

	~InMemoryMember() override
	{
		close();

		std::lock_guard<std::mutex> lock(m_state->mutex);
		m_state->members.erase(m_id);
	}

	void setCallbacks(Callbacks callbacks) override
	{
		std::lock_guard<std::mutex> lock(m_state->mutex);
		const auto member= m_state->members.find(m_id);

		if (member != m_state->members.end())
		{
			member->second.callbacks= std::move(callbacks);
		}
	}

	void createLobby(const std::string&) override
	{
		m_state->worker.post(
			[state= m_state.get(), id= m_id]
			{
				LobbyEntry entry;

				{
					std::lock_guard<std::mutex> lock(state->mutex);
					const auto member= state->members.find(id);

					if (member == state->members.end() || member->second.isClosed || !member->second.lobbyCode.empty())
					{
						return;
					}

					entry.ownId= id;
					entry.ownerId= id;
					entry.code= relay::codeOfLobby(state->nextLobbyId++);
					member->second.lobbyCode= entry.code;
					state->lobbies[entry.code]= Lobby{id, {id}};
				}

				deliverEntered(state, id, entry);
			});
	}

	void openHeldLobby(const std::string& code, const std::string& secret, const std::string&) override
	{
		m_state->worker.post(
			[state= m_state.get(), id= m_id, code, secret]
			{
				LobbyEntry entry;
				uint8_t parsed[relay::k_secretSize];

				if (!relay::parseSecret(secret, parsed))
				{
					state->deliverClosed(id, "the lobby's secret is not 64 hexadecimal characters");
					return;
				}

				{
					std::lock_guard<std::mutex> lock(state->mutex);
					const auto member= state->members.find(id);

					if (member == state->members.end() || member->second.isClosed || !member->second.lobbyCode.empty())
					{
						return;
					}

					const auto held= state->lobbies.find(code);

					// The code is this secret's while its owner is away, and
					// no one's to take otherwise.
					entry.code=
						held != state->lobbies.end() && held->second.ownerId == 0 && held->second.holdSecret == secret
							? code
							: relay::codeOfLobby(state->nextLobbyId++);
					entry.ownId= id;
					entry.ownerId= id;
					entry.isHeld= true;
					member->second.lobbyCode= entry.code;
					state->lobbies[entry.code]= Lobby{id, {id}, secret};
				}

				deliverEntered(state, id, entry);
			});
	}

	void joinLobby(const std::string& code, const std::string&) override
	{
		m_state->worker.post(
			[state= m_state.get(), id= m_id, code]
			{
				LobbyEntry entry;
				std::string refusal;
				SignalingCloseKind refusalKind= SignalingCloseKind::other;

				{
					std::lock_guard<std::mutex> lock(state->mutex);
					const auto member= state->members.find(id);

					if (member == state->members.end() || member->second.isClosed || !member->second.lobbyCode.empty())
					{
						return;
					}

					const auto lobby= state->lobbies.find(code);

					if (lobby == state->lobbies.end())
					{
						refusal= "no open lobby holds the code " + code;
					}
					else if (lobby->second.ownerId == 0)
					{
						refusal= "the lobby's owner is away";
						refusalKind= SignalingCloseKind::ownerAway;
					}
					else if (lobby->second.members.size() >= k_memberCap)
					{
						refusal= "the lobby is full";
					}
					else
					{
						entry.ownId= id;
						entry.ownerId= lobby->second.ownerId;
						entry.code= code;
						entry.isHeld= !lobby->second.holdSecret.empty();
						entry.otherMembers= lobby->second.members;
						lobby->second.members.push_back(id);
						member->second.lobbyCode= code;
					}
				}

				if (!refusal.empty())
				{
					state->deliverClosed(id, refusal, refusalKind);
					return;
				}

				deliverEntered(state, id, entry);

				for (uint64_t other : entry.otherMembers)
				{
					state->deliver(other,
								   [id](const Callbacks& callbacks) -> std::function<void()>
								   {
									   if (!callbacks.onMemberJoined)
									   {
										   return {};
									   }

									   return [onMemberJoined= callbacks.onMemberJoined, id] { onMemberJoined(id); };
								   });
				}
			});
	}

	void sendTo(uint64_t member, const std::string& payload) override
	{
		std::string lobbyCode;

		{
			std::lock_guard<std::mutex> lock(m_state->mutex);
			const auto from= m_state->members.find(m_id);

			if (from == m_state->members.end() || from->second.isClosed || from->second.lobbyCode.empty())
			{
				return;
			}

			lobbyCode= from->second.lobbyCode;
		}

		// The sender was in the lobby when it sent, which is all that is asked
		// of it: a payload sent just before a close still arrives.
		m_state->worker.post(
			[state= m_state.get(), id= m_id, member, payload, lobbyCode]
			{
				{
					std::lock_guard<std::mutex> lock(state->mutex);
					const auto to= state->members.find(member);

					if (to == state->members.end() || to->second.lobbyCode != lobbyCode)
					{
						return;
					}
				}

				state->deliver(member,
							   [id, &payload](const Callbacks& callbacks) -> std::function<void()>
							   {
								   if (!callbacks.onPayload)
								   {
									   return {};
								   }

								   return [onPayload= callbacks.onPayload, id, payload] { onPayload(id, payload); };
							   });
			});
	}

	void requestIceServers() override
	{
		m_state->worker.post(
			[state= m_state.get(), id= m_id]
			{
				state->deliver(id,
							   [](const Callbacks& callbacks) -> std::function<void()>
							   {
								   if (!callbacks.onIceServers)
								   {
									   return {};
								   }

								   return [onIceServers= callbacks.onIceServers] { onIceServers({}); };
							   });
			});
	}

	void close() override
	{
		std::string lobbyCode;

		{
			std::unique_lock<std::mutex> lock(m_state->mutex);
			const auto member= m_state->members.find(m_id);

			if (member != m_state->members.end() && !member->second.isClosed)
			{
				member->second.isClosed= true;
				lobbyCode= member->second.lobbyCode;
			}

			// No callback may be running once this returns, unless this is
			// the callback.
			if (!m_state->worker.isOwnThread())
			{
				m_state->callbackDone.wait(lock,
										   [this]
										   {
											   const auto waited= m_state->members.find(m_id);
											   return waited == m_state->members.end() || !waited->second.isInCallback;
										   });
			}
		}

		if (!lobbyCode.empty())
		{
			// Posted behind whatever this member sent, so the other member
			// hears those payloads first.
			m_state->worker.post([state= m_state.get(), id= m_id, lobbyCode] { state->leaveLobby(id, lobbyCode); });
		}
	}

private:
	static void deliverEntered(InMemorySignalingHub::State* state, uint64_t id, const LobbyEntry& entry)
	{
		state->deliver(id,
					   [&entry](const Callbacks& callbacks) -> std::function<void()>
					   {
						   if (!callbacks.onEntered)
						   {
							   return {};
						   }

						   return [onEntered= callbacks.onEntered, entry] { onEntered(entry); };
					   });
	}

	// Tasks on the hub's thread hold the state by plain pointer: the
	// state owns that thread and stops it before anything else goes.
	const std::shared_ptr<InMemorySignalingHub::State> m_state;
	const uint64_t m_id;
};
} // namespace

InMemorySignalingHub::InMemorySignalingHub()
	: m_state(std::make_shared<State>())
{
}

InMemorySignalingHub::~InMemorySignalingHub()
{
	m_state->worker.stop();
	m_state->worker.join();
}

std::unique_ptr<ISignaling> InMemorySignalingHub::createMember()
{
	uint64_t id= 0;

	{
		std::lock_guard<std::mutex> lock(m_state->mutex);
		id= m_state->nextMemberId++;
		m_state->members[id];
	}

	return std::make_unique<InMemoryMember>(m_state, id);
}

void InMemorySignalingHub::lapseHold(const std::string& code)
{
	// Posted behind an owner's leaving that is still on its way, so the hold
	// it leaves is the one that lapses.
	m_state->worker.post(
		[state= m_state.get(), code]
		{
			std::lock_guard<std::mutex> lock(state->mutex);
			const auto lobby= state->lobbies.find(code);

			if (lobby != state->lobbies.end() && lobby->second.ownerId == 0)
			{
				state->lobbies.erase(lobby);
			}
		});
}
} // namespace mikantap
