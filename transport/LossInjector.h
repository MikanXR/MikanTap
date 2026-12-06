#pragma once

#include "RtpBytes.h"

#include <rtc/rtc.hpp>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <random>

namespace mikantap
{
// Drops a set share of incoming RTP packets before any other handler sees them,
// standing in for a lossy link, and counts packets the network delivered out of
// order. RTCP passes untouched. Chain it last on the receiving track, since the
// incoming direction runs the chain from its end, but before the link emulator
// where one is in use.
class LossInjector final : public rtc::MediaHandler
{
public:
	LossInjector(double dropPercent, uint32_t seed)
		: m_dropFraction(dropPercent / 100.0)
		, m_generator(seed)
	{
	}

	void incoming(rtc::message_vector& messages, const rtc::message_callback&) override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		rtc::message_vector kept;
		kept.reserve(messages.size());

		for (auto& message : messages)
		{
			if (!isRtpPacket(*message))
			{
				kept.push_back(std::move(message));
				continue;
			}

			m_rtpPackets++;

			// A packet numbered below the highest seen so far arrived out of order.
			const uint16_t sequence= rtpSequence(*message);
			const uint32_t ssrc= rtpSsrc(*message);

			// Only the first stream seen is counted. Retransmissions use another
			// stream with its own numbering.
			if (!m_hasSequence)
			{
				m_hasSequence= true;
				m_countedSsrc= ssrc;
				m_highestSequence= sequence;
			}
			else if (ssrc == m_countedSsrc)
			{
				if (int16_t(sequence - m_highestSequence) < 0)
				{
					m_reorderedPackets++;
				}
				else
				{
					m_highestSequence= sequence;
				}
			}

			if (m_dropFraction > 0.0 && m_distribution(m_generator) < m_dropFraction)
			{
				m_droppedPackets++;
				continue;
			}

			kept.push_back(std::move(message));
		}

		messages.swap(kept);
	}

	uint64_t rtpPackets() const { return m_rtpPackets; }
	uint64_t droppedPackets() const { return m_droppedPackets; }
	uint64_t reorderedPackets() const { return m_reorderedPackets; }

private:
	const double m_dropFraction;
	std::mutex m_mutex;
	std::mt19937 m_generator;
	std::uniform_real_distribution<double> m_distribution{0.0, 1.0};
	std::atomic<uint64_t> m_rtpPackets{0};
	std::atomic<uint64_t> m_droppedPackets{0};
	std::atomic<uint64_t> m_reorderedPackets{0};
	bool m_hasSequence= false;
	uint16_t m_highestSequence= 0;
	uint32_t m_countedSsrc= 0;
};
} // namespace mikantap
