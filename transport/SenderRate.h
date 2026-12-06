#pragma once

#include <algorithm>
#include <cstdint>

namespace mikantap
{
// The rate the sending end holds. It follows what the receiving end asks for,
// between a floor and a ceiling. A second with no request at all means the
// link is failing in a way the receiving end cannot report, so the rate is
// halved, and again each further second, down to the floor.
//
// It keeps no clock of its own: every call is given the time. One thread only.
class SenderRate
{
public:
	static constexpr int64_t k_silenceMicros= 1000000;

	SenderRate(int startKbps, int floorKbps, int ceilingKbps)
		: m_floorKbps(std::max(1, floorKbps))
		, m_ceilingKbps(std::max(m_floorKbps, ceilingKbps))
		, m_targetKbps(std::clamp(startKbps, m_floorKbps, m_ceilingKbps))
	{
	}

	// Starts the wait for the first request.
	void start(int64_t nowMicros)
	{
		m_hasStarted= true;
		m_lastWordMicros= nowMicros;
	}

	// A request from the receiving end. True when the target changed.
	bool onRequest(int kbps, int64_t nowMicros)
	{
		const int target= std::clamp(kbps, m_floorKbps, m_ceilingKbps);
		const bool hasChanged= target != m_targetKbps;

		m_lastWordMicros= nowMicros;
		m_targetKbps= target;
		return hasChanged;
	}

	// Called often. True when silence cut the target.
	bool onTimer(int64_t nowMicros)
	{
		if (!m_hasStarted || nowMicros - m_lastWordMicros < k_silenceMicros)
		{
			return false;
		}

		const int target= std::max(m_floorKbps, m_targetKbps / 2);
		const bool hasChanged= target != m_targetKbps;

		// The next cut is a further second away.
		m_lastWordMicros= nowMicros;
		m_targetKbps= target;
		m_silenceCuts+= hasChanged ? 1 : 0;
		return hasChanged;
	}

	int targetKbps() const { return m_targetKbps; }
	int floorKbps() const { return m_floorKbps; }
	bool isAtFloor() const { return m_targetKbps <= m_floorKbps; }
	uint64_t silenceCuts() const { return m_silenceCuts; }

private:
	const int m_floorKbps;
	const int m_ceilingKbps;
	int m_targetKbps;
	bool m_hasStarted= false;
	int64_t m_lastWordMicros= 0;
	uint64_t m_silenceCuts= 0;
};
} // namespace mikantap
