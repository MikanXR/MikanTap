#pragma once

#include "Clock.h"
#include "RtpBytes.h"

#include <rtc/rtc.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

namespace mikantap
{
// Stands in for a slow link in front of the receiver. Arriving RTP packets join a
// bounded queue that drains at the link's rate, so sending too fast first delays
// packets and then drops them, as a real bottleneck does. Retransmissions cross it
// like any other packet. RTCP passes untouched.
//
// It runs only when packets arrive, so a queued packet leaves on a later arrival.
// Chain it last on the receiving track, since the incoming direction runs the
// chain from its end.
class LinkEmulator final : public rtc::MediaHandler
{
public:
	// steps holds (second, kbps) pairs, the first at second 0, counted from the
	// first packet. queueMs is the queue's depth as time at the current rate.
	LinkEmulator(std::vector<std::pair<int, int>> steps, int queueMs)
		: m_steps(std::move(steps))
		, m_queueMs(queueMs)
	{
	}

	void incoming(rtc::message_vector& messages, const rtc::message_callback&) override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		const int64_t now= nowMicros();

		if (!m_hasStarted)
		{
			m_hasStarted= true;
			m_startMicros= now;
			m_lastMicros= now;
		}

		while (m_nextStep < m_steps.size() && now - m_startMicros >= int64_t(m_steps[m_nextStep].first) * 1000000)
		{
			m_kbps= m_steps[m_nextStep].second;
			m_nextStep++;
		}

		const double bytesPerSecond= double(m_kbps) * 125.0;
		// Enough allowance for one frame's packets at a sustainable rate to pass
		// at once, and never less than two packets.
		const double burstBytes= std::max(bytesPerSecond * 0.025, 3000.0);
		const double maxQueueBytes= bytesPerSecond * double(m_queueMs) / 1000.0;

		m_allowanceBytes= std::min(m_allowanceBytes + double(now - m_lastMicros) / 1e6 * bytesPerSecond, burstBytes);
		m_lastMicros= now;

		rtc::message_vector passed;
		passed.reserve(messages.size());

		for (auto& message : messages)
		{
			if (!isRtpPacket(*message))
			{
				passed.push_back(std::move(message));
			}
			else if (double(m_queueBytes + message->size()) > maxQueueBytes)
			{
				m_droppedPackets++;
			}
			else
			{
				m_queueBytes+= message->size();
				m_queue.push_back(std::move(message));
			}
		}

		while (!m_queue.empty() && m_allowanceBytes >= double(m_queue.front()->size()))
		{
			m_allowanceBytes-= double(m_queue.front()->size());
			m_queueBytes-= m_queue.front()->size();
			passed.push_back(std::move(m_queue.front()));
			m_queue.pop_front();
		}

		messages.swap(passed);
	}

	uint64_t droppedPackets() const { return m_droppedPackets; }

private:
	const std::vector<std::pair<int, int>> m_steps;
	const int m_queueMs;

	std::mutex m_mutex;
	bool m_hasStarted= false;
	int64_t m_startMicros= 0;
	int64_t m_lastMicros= 0;
	size_t m_nextStep= 0;
	int m_kbps= 0;
	double m_allowanceBytes= 0.0;
	std::deque<rtc::message_ptr> m_queue;
	size_t m_queueBytes= 0;
	std::atomic<uint64_t> m_droppedPackets{0};
};
} // namespace mikantap
