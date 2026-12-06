#pragma once

#include <cstdint>
#include <deque>

namespace mikantap
{
// When each frame finished arriving, for timing the link itself.
//
// A frame's packets all carry one RTP timestamp. The time kept for a frame
// is the arrival of its last packet on its first pass: of the packets that
// came on the stream itself and not as a retransmission, the one with the
// highest sequence number. That is the frame's last packet whenever that
// packet was not lost, and the last one that got through when it was. The
// time is taken before packets are put back in order.
//
// So the time holds everything the link did to the frame, the time its own
// packets took to drain through a bottleneck included. It holds nothing of
// the wait for a lost packet to be sent again, which is not time spent on
// the link. When the whole frame is handed on, however long it waited, this
// time is what is paired with the send time in the frame's tag.
//
// A frame that arrived only as retransmissions has no first pass. It keeps
// the arrival of the first retransmission.
//
// One thread only.
class ArrivalTimes
{
public:
	// Called for every packet as it arrives.
	void note(uint32_t rtpTimestamp, uint16_t sequence, int64_t arrivalMicros, bool isRetransmission)
	{
		for (auto entry= m_entries.rbegin(); entry != m_entries.rend(); ++entry)
		{
			if (entry->rtpTimestamp != rtpTimestamp)
			{
				continue;
			}

			if (isRetransmission)
			{
				return;
			}

			// Sequence numbers wrap, so later is judged by the signed gap.
			if (!entry->hasFirstPass || int16_t(uint16_t(sequence - entry->sequence)) > 0)
			{
				entry->hasFirstPass= true;
				entry->sequence= sequence;
				entry->arrivalMicros= arrivalMicros;
			}

			return;
		}

		m_entries.push_back(Entry{rtpTimestamp, sequence, arrivalMicros, !isRetransmission});

		// A frame that never comes out must not hold its entry forever.
		if (m_entries.size() > k_maxEntries)
		{
			m_entries.pop_front();
		}
	}

	// The arrival time kept for a frame, which is then forgotten along with
	// every frame noted before it. False when none was kept.
	bool take(uint32_t rtpTimestamp, int64_t& arrivalMicros)
	{
		for (size_t index= 0; index < m_entries.size(); index++)
		{
			if (m_entries[index].rtpTimestamp == rtpTimestamp)
			{
				arrivalMicros= m_entries[index].arrivalMicros;
				m_entries.erase(m_entries.begin(), m_entries.begin() + ptrdiff_t(index) + 1);
				return true;
			}
		}

		return false;
	}

	size_t size() const { return m_entries.size(); }

private:
	struct Entry
	{
		uint32_t rtpTimestamp;
		uint16_t sequence;
		int64_t arrivalMicros;
		bool hasFirstPass;
	};

	// Several seconds of frames at any frame rate in use
	static constexpr size_t k_maxEntries= 1024;

	std::deque<Entry> m_entries;
};
} // namespace mikantap
