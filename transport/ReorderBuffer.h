#pragma once

#include "RtpBytes.h"

#include <rtc/rtc.hpp>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace mikantap
{
// Hands RTP packets on in sequence order. A packet that arrives early waits
// for the ones before it. A packet still missing after a short delay is asked
// for again with an RTCP generic NACK, and one missing past the hold time is
// given up so the stream moves on.
//
// It keeps no clock of its own: every call is given the time. Its owner calls
// release and takeRequest when a packet arrives and on a timer between
// arrivals, so a late packet is handed on at once and a give-up does not wait
// for the next arrival. It has to be fed retransmissions already unwrapped,
// under the number of the packet they repeat.
//
// insert, release and takeRequest belong to one thread. The counters and
// setRequestsEnabled may be used from any.
class ReorderBuffer
{
public:
	// nackDelayMs below zero never asks for a retransmission.
	ReorderBuffer(int holdMs, int nackDelayMs, int nackRepeatMs)
		: m_holdMicros(int64_t(holdMs) * 1000)
		, m_nackDelayMicros(int64_t(nackDelayMs) * 1000)
		, m_nackRepeatMicros(int64_t(nackRepeatMs) * 1000)
	{
	}

	void insert(rtc::message_ptr message, int64_t nowMicros)
	{
		const rtc::Message& packet= *message;
		const uint16_t sequence= rtpSequence(packet);

		m_mediaSsrc= rtpSsrc(packet);

		if (!m_hasStarted)
		{
			m_hasStarted= true;
			m_highest= sequence;
			m_next= sequence;
		}

		const int64_t extended= extend(sequence);

		if (extended < m_next || m_packets.count(extended) != 0)
		{
			// Already handed on, already given up, or a duplicate.
			m_tooLate++;
			return;
		}

		// Every number skipped over on the way to a new highest is now missing.
		for (int64_t gap= m_highest + 1; gap < extended; gap++)
		{
			m_missing[gap]= Missing{nowMicros, 0};
		}

		if (extended > m_highest)
		{
			m_highest= extended;
		}

		const auto missing= m_missing.find(extended);

		if (missing != m_missing.end())
		{
			if (missing->second.lastRequestMicros != 0)
			{
				m_filledAfterAsking++;
			}
			else
			{
				m_filledUnasked++;
			}

			m_missing.erase(missing);
		}

		if (extended != m_next)
		{
			m_heldPackets++;
		}

		m_packets.emplace(extended, std::move(message));
	}

	// Appends every packet that is next in order, giving up on those missing
	// longer than the hold time.
	void release(rtc::message_vector& released, int64_t nowMicros)
	{
		while (m_hasStarted && m_next <= m_highest)
		{
			const auto packet= m_packets.find(m_next);

			if (packet != m_packets.end())
			{
				released.push_back(std::move(packet->second));
				m_packets.erase(packet);
				m_next++;
				continue;
			}

			const auto missing= m_missing.find(m_next);

			if (missing != m_missing.end() && nowMicros - missing->second.noticedMicros < m_holdMicros)
			{
				break;
			}

			if (missing != m_missing.end())
			{
				m_missing.erase(missing);
				m_givenUp++;
			}

			m_next++;
		}
	}

	// The retransmission request that is due, as one RTCP packet, or null
	// when none is.
	rtc::message_ptr takeRequest(int64_t nowMicros)
	{
		if (m_nackDelayMicros < 0 || !m_areRequestsEnabled)
		{
			return nullptr;
		}

		std::vector<uint16_t> due;

		for (auto& [sequence, missing] : m_missing)
		{
			const bool isOldEnough= nowMicros - missing.noticedMicros >= m_nackDelayMicros;
			const bool isRepeatDue=
				missing.lastRequestMicros == 0 || nowMicros - missing.lastRequestMicros >= m_nackRepeatMicros;

			if (isOldEnough && isRepeatDue)
			{
				missing.lastRequestMicros= nowMicros;
				due.push_back(uint16_t(sequence));
			}
		}

		if (due.empty())
		{
			return nullptr;
		}

		// Each entry names one sequence number and flags any of the 16 after it.
		std::vector<std::pair<uint16_t, uint16_t>> entries;

		for (uint16_t sequence : due)
		{
			if (!entries.empty())
			{
				const uint16_t offset= uint16_t(sequence - entries.back().first);

				if (offset >= 1 && offset <= 16)
				{
					entries.back().second|= uint16_t(1u << (offset - 1));
					continue;
				}
			}

			entries.emplace_back(sequence, uint16_t(0));
		}

		const size_t size= 12 + 4 * entries.size();
		auto message= rtc::make_message(size, rtc::Message::Control);
		auto* bytes= reinterpret_cast<uint8_t*>(message->data());
		const uint16_t lengthWords= uint16_t(size / 4 - 1);

		bytes[0]= 0x81; // version 2, feedback format 1: generic NACK
		bytes[1]= 205;  // transport layer feedback
		bytes[2]= uint8_t(lengthWords >> 8);
		bytes[3]= uint8_t(lengthWords);
		writeU32(bytes + 4, k_ownSsrc);
		writeU32(bytes + 8, m_mediaSsrc);

		size_t offset= 12;

		for (const auto& [sequence, bitmask] : entries)
		{
			bytes[offset + 0]= uint8_t(sequence >> 8);
			bytes[offset + 1]= uint8_t(sequence);
			bytes[offset + 2]= uint8_t(bitmask >> 8);
			bytes[offset + 3]= uint8_t(bitmask);
			offset+= 4;
		}

		m_requestsSent++;
		return message;
	}

	// True while a packet is held or missing, so the timer has work to do.
	bool hasPending() const { return !m_packets.empty() || !m_missing.empty(); }

	// Turns retransmission requests off and on while running.
	void setRequestsEnabled(bool isEnabled) { m_areRequestsEnabled= isEnabled; }

	// Packets given up, as a running total. Each one leaves a frame damaged.
	uint64_t givenUpPackets() const { return m_givenUp.load(); }

	// Packets that had to be asked for or were given up, as a running total.
	// Packets that were only out of order are not in it.
	uint64_t lostPackets() const { return m_filledAfterAsking.load() + m_givenUp.load(); }

	uint64_t requestsSent() const { return m_requestsSent.load(); }

	std::string report() const
	{
		char text[256];
		std::snprintf(text, sizeof(text),
					  "%llu arrived early and waited, %llu filled without asking, %llu filled after asking, "
					  "%llu given up, %llu too late, %llu requests sent",
					  (unsigned long long)m_heldPackets.load(), (unsigned long long)m_filledUnasked.load(),
					  (unsigned long long)m_filledAfterAsking.load(), (unsigned long long)m_givenUp.load(),
					  (unsigned long long)m_tooLate.load(), (unsigned long long)m_requestsSent.load());
		return text;
	}

private:
	struct Missing
	{
		int64_t noticedMicros= 0;
		int64_t lastRequestMicros= 0;
	};

	// Widens a 16-bit sequence number using the highest one seen, so order
	// survives the wrap at 65536.
	int64_t extend(uint16_t sequence) const
	{
		const int64_t delta= int16_t(uint16_t(sequence - uint16_t(m_highest)));
		return m_highest + delta;
	}

	static void writeU32(uint8_t* bytes, uint32_t value)
	{
		bytes[0]= uint8_t(value >> 24);
		bytes[1]= uint8_t(value >> 16);
		bytes[2]= uint8_t(value >> 8);
		bytes[3]= uint8_t(value);
	}

	static constexpr uint32_t k_ownSsrc= 1;

	const int64_t m_holdMicros;
	const int64_t m_nackDelayMicros;
	const int64_t m_nackRepeatMicros;

	bool m_hasStarted= false;
	// The next sequence number to hand on, and the highest seen, both widened.
	int64_t m_next= 0;
	int64_t m_highest= 0;
	uint32_t m_mediaSsrc= 0;
	std::map<int64_t, rtc::message_ptr> m_packets;
	std::map<int64_t, Missing> m_missing;

	std::atomic<bool> m_areRequestsEnabled{true};
	std::atomic<uint64_t> m_heldPackets{0};
	std::atomic<uint64_t> m_filledUnasked{0};
	std::atomic<uint64_t> m_filledAfterAsking{0};
	std::atomic<uint64_t> m_givenUp{0};
	std::atomic<uint64_t> m_tooLate{0};
	std::atomic<uint64_t> m_requestsSent{0};
};
} // namespace mikantap
