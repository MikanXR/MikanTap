#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

namespace mikantap
{
// Decides, on the receiving end, what bitrate the sender should use.
//
// It watches how long frames take to cross the link. Send and arrival times come
// from two unrelated clocks, so only the change in transit time means anything:
// transit above the lowest seen lately is time spent queued at the bottleneck. A
// growing queue is the earliest sign of sending too fast, well before any loss.
//
// The arrival time it is given has to be when the last of the frame's packets
// came off the link, not when the frame was handed on in order: time spent
// waiting for a lost packet to be sent again is not time spent on the link.
//
// Frames are fed from one thread. tick() runs every 100 ms on another.
class RateController
{
public:
	struct Settings
	{
		int floorKbps= 300;
		int ceilingKbps= 8000;
		int startKbps= 1000;
		// Queue delay above this backs off, below lowDelayMs allows growth.
		int highDelayMs= 50;
		int lowDelayMs= 15;
		// Share of packets lost above which to back off, and below which to grow.
		double highLoss= 0.10;
		double lowLoss= 0.02;
		// A back-off sets the target to this share of what is arriving.
		double backoffFactor= 0.85;
		int holdAfterBackoffMs= 300;
		// Growth per second. Fast applies while the target is well under the rate
		// the link last proved it could carry, or before any back-off. Slow
		// applies near that rate. Probe applies once slow growth has gone
		// probeAfterMs without a back-off, since the link may have improved.
		double fastGrowthPerSecond= 1.5;
		double slowGrowthPerSecond= 1.04;
		// Between the two delay thresholds a queue is standing but not growing.
		// The target eases down at this rate per second until it empties.
		double easePerSecond= 0.97;
		double probeGrowthPerSecond= 1.25;
		int probeAfterMs= 5000;
		double nearCapacityShare= 0.9;
		// The target never runs further than this ahead of what is arriving. It
		// has to leave room for an encoder that sends well under its target on
		// an easy picture, or the target could never grow.
		double maxOverReceiveRate= 3.0;
		// How far back the lowest transit time is remembered.
		int baselineWindowMs= 10000;
		// This long with no frame at all counts as congestion.
		int starvedMs= 300;
		// Queue delay past which a retransmission would arrive too late to use.
		int resendTooLateMs= 100;
	};

	static constexpr int k_tickMs= 100;

	explicit RateController(const Settings& settings)
		: m_settings(settings)
		, m_targetKbps(double(settings.startKbps))
	{
	}

	void addFrame(int64_t sendMicros, int64_t arrivalMicros, size_t bytes)
	{
		std::lock_guard<std::mutex> lock(m_mutex);

		m_tickBytes+= bytes;
		m_tickFrames++;
		m_tickMinTransit= std::min(m_tickMinTransit, arrivalMicros - sendMicros);
	}

	// Advances one tick and returns the target in bits per second. The packet
	// counts are running totals.
	uint32_t tick(int64_t nowMicros, uint64_t packetsReceived, uint64_t packetsLost)
	{
		std::lock_guard<std::mutex> lock(m_mutex);

		const double tickSeconds= double(k_tickMs) / 1000.0;
		const bool hasFrames= m_tickFrames > 0;

		// Receive rate over the last five ticks.
		m_recentBytes.push_back(m_tickBytes);

		if (m_recentBytes.size() > 5)
		{
			m_recentBytes.pop_front();
		}

		uint64_t recentBytes= 0;

		for (uint64_t bytes : m_recentBytes)
		{
			recentBytes+= bytes;
		}

		const double receiveKbps= double(recentBytes) * 8.0 / 1000.0 / (double(m_recentBytes.size()) * tickSeconds);

		// The highest receive rate of the last two seconds. A sender repaying a
		// keyframe sends under its target for a while, which must not read as the
		// link carrying less.
		m_recentRates.push_back(receiveKbps);

		if (m_recentRates.size() > 20)
		{
			m_recentRates.pop_front();
		}

		const double peakReceiveKbps= *std::max_element(m_recentRates.begin(), m_recentRates.end());

		// Queue delay: this tick's lowest transit over the lowest seen lately.
		double queueDelayMs= m_lastQueueDelayMs;

		if (hasFrames)
		{
			m_transitHistory.push_back(m_tickMinTransit);

			while (int(m_transitHistory.size()) > m_settings.baselineWindowMs / k_tickMs)
			{
				m_transitHistory.pop_front();
			}

			const int64_t baseline= *std::min_element(m_transitHistory.begin(), m_transitHistory.end());
			queueDelayMs= double(m_tickMinTransit - baseline) / 1000.0;
			m_lastFrameMicros= nowMicros;
			m_hasSeenFrame= true;
		}

		const uint64_t receivedDelta= packetsReceived - m_lastPacketsReceived;
		const uint64_t lostDelta= packetsLost - m_lastPacketsLost;
		m_lastPacketsReceived= packetsReceived;
		m_lastPacketsLost= packetsLost;

		const double loss= receivedDelta + lostDelta > 0 ? double(lostDelta) / double(receivedDelta + lostDelta) : 0.0;

		const bool isStarved= m_hasSeenFrame && nowMicros - m_lastFrameMicros >= int64_t(m_settings.starvedMs) * 1000;
		const bool isHolding= nowMicros < m_holdUntilMicros;
		const bool isDelayHigh= queueDelayMs > double(m_settings.highDelayMs);
		// After a back-off the queue takes a while to empty. While it is
		// shrinking, a high reading is the last back-off still working.
		const bool isDraining= m_isDraining && isDelayHigh && queueDelayMs <= m_lastQueueDelayMs;
		const char* state= "hold";

		if (!isDelayHigh)
		{
			m_isDraining= false;
		}

		if (!m_hasSeenFrame)
		{
			state= "wait";
		}
		else if (isHolding)
		{
			state= "hold";
		}
		else if (isDraining && !isStarved && loss <= m_settings.highLoss)
		{
			state= "drain";
		}
		else if (isStarved || isDelayHigh || loss > m_settings.highLoss)
		{
			// What arrived just before the back-off is what the link can carry.
			if (!isStarved && receiveKbps > 0.0)
			{
				m_capacityKbps= m_capacityKbps > 0.0 ? 0.5 * m_capacityKbps + 0.5 * receiveKbps : receiveKbps;
			}

			// With nothing arriving there is no rate to scale, so halve instead.
			m_targetKbps=
				isStarved ? m_targetKbps * 0.5 : std::min(m_targetKbps, receiveKbps * m_settings.backoffFactor);
			m_holdUntilMicros= nowMicros + int64_t(m_settings.holdAfterBackoffMs) * 1000;
			m_lastBackoffMicros= nowMicros;
			m_isDraining= true;
			m_backoffs++;
			state= isStarved ? "starved" : (loss > m_settings.highLoss ? "loss" : "delay");
		}
		else if (queueDelayMs < double(m_settings.lowDelayMs) && loss < m_settings.lowLoss)
		{
			double perSecond= m_settings.fastGrowthPerSecond;

			if (m_capacityKbps > 0.0 && m_targetKbps >= m_capacityKbps * m_settings.nearCapacityShare)
			{
				const bool isProbing= nowMicros - m_lastBackoffMicros >= int64_t(m_settings.probeAfterMs) * 1000;
				perSecond= isProbing ? m_settings.probeGrowthPerSecond : m_settings.slowGrowthPerSecond;
			}

			m_targetKbps*= 1.0 + (perSecond - 1.0) * tickSeconds;
			m_targetKbps= std::min(
				m_targetKbps, std::max(peakReceiveKbps * m_settings.maxOverReceiveRate, double(m_settings.startKbps)));
			state= "grow";
		}
		else if (loss < m_settings.lowLoss)
		{
			m_targetKbps*= 1.0 - (1.0 - m_settings.easePerSecond) * tickSeconds;
			state= "ease";
		}

		m_targetKbps= std::clamp(m_targetKbps, double(m_settings.floorKbps), double(m_settings.ceilingKbps));
		m_areResendsUseless=
			m_hasSeenFrame
			&& (isStarved || loss > m_settings.highLoss || queueDelayMs > double(m_settings.resendTooLateMs));
		m_lastQueueDelayMs= queueDelayMs;

		// One timeline row per second, holding the worst queue delay and loss in it.
		m_rowQueueDelayMs= std::max(m_rowQueueDelayMs, queueDelayMs);
		m_rowLoss= std::max(m_rowLoss, loss);
		m_rowFrames+= m_tickFrames;
		m_rowBytes+= m_tickBytes;

		if (++m_rowTicks >= 1000 / k_tickMs)
		{
			m_rows.push_back(Row{int(m_rows.size()), m_targetKbps, double(m_rowBytes) * 8.0 / 1000.0, m_rowQueueDelayMs,
								 m_rowLoss * 100.0, m_rowFrames, state});
			m_rowTicks= 0;
			m_rowQueueDelayMs= 0.0;
			m_rowLoss= 0.0;
			m_rowFrames= 0;
			m_rowBytes= 0;
		}

		m_tickBytes= 0;
		m_tickFrames= 0;
		m_tickMinTransit= std::numeric_limits<int64_t>::max();

		return uint32_t(m_targetKbps * 1000.0);
	}

	// Whether a retransmission asked for now would be wasted: the queue is longer
	// than the receiver waits for one, or the link is dropping heavily, so a
	// resend would arrive too late and add to the load.
	bool areResendsUseless() const
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return m_areResendsUseless;
	}

	uint64_t backoffs() const
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return m_backoffs;
	}

	std::string report() const
	{
		std::lock_guard<std::mutex> lock(m_mutex);

		char text[160];
		std::snprintf(text, sizeof(text), "final target %.0f kbps, %llu back-offs", m_targetKbps,
					  (unsigned long long)m_backoffs);
		return text;
	}

	bool writeTimeline(const std::string& path) const
	{
		std::lock_guard<std::mutex> lock(m_mutex);

		std::FILE* file= std::fopen(path.c_str(), "w");

		if (file == nullptr)
		{
			return false;
		}

		std::fprintf(file, "second,target_kbps,receive_kbps,queue_delay_ms,loss_percent,frames,state\n");

		for (const Row& row : m_rows)
		{
			std::fprintf(file, "%d,%.0f,%.0f,%.1f,%.2f,%llu,%s\n", row.second, row.targetKbps, row.receiveKbps,
						 row.queueDelayMs, row.lossPercent, (unsigned long long)row.frames, row.state);
		}

		std::fclose(file);
		return true;
	}

private:
	struct Row
	{
		int second;
		double targetKbps;
		double receiveKbps;
		double queueDelayMs;
		double lossPercent;
		uint64_t frames;
		const char* state;
	};

	const Settings m_settings;

	mutable std::mutex m_mutex;

	double m_targetKbps;
	// The rate the link last proved it could carry. 0 before any back-off.
	double m_capacityKbps= 0.0;
	uint64_t m_backoffs= 0;
	int64_t m_holdUntilMicros= 0;
	int64_t m_lastBackoffMicros= 0;
	bool m_isDraining= false;
	bool m_areResendsUseless= false;

	uint64_t m_tickBytes= 0;
	uint64_t m_tickFrames= 0;
	int64_t m_tickMinTransit= std::numeric_limits<int64_t>::max();

	std::deque<uint64_t> m_recentBytes;
	std::deque<double> m_recentRates;
	std::deque<int64_t> m_transitHistory;
	double m_lastQueueDelayMs= 0.0;
	bool m_hasSeenFrame= false;
	int64_t m_lastFrameMicros= 0;

	uint64_t m_lastPacketsReceived= 0;
	uint64_t m_lastPacketsLost= 0;

	std::vector<Row> m_rows;
	int m_rowTicks= 0;
	double m_rowQueueDelayMs= 0.0;
	double m_rowLoss= 0.0;
	uint64_t m_rowFrames= 0;
	uint64_t m_rowBytes= 0;
};
} // namespace mikantap
