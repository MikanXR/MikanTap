#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace mikantap
{
// The bitrate an encoder has to be asked for so that its frames add up to the
// link's target.
//
// An encoder is opened at a nominal frame rate and gives each frame that share
// of a second's bits. Pictures that arrive slower than the nominal rate each
// still get one nominal frame's share, so the stream runs under its target by
// the same ratio: a third of it at 20 pictures a second into a 60 a second
// encoder. Asking the encoder for more by that ratio gives each frame its
// share of the real second.
//
// Fed once per submitted picture, from the thread that submits.
class EncoderBudget
{
public:
	// A source this much slower than nominal is the slowest the budget follows.
	// Past it the encoder would be asked for a bitrate beyond what it accepts.
	static constexpr double k_largestScale= 6.0;
	// A gap this long is a pause in the pictures, not their rate.
	static constexpr int64_t k_pauseMicros= 500000;
	// A change of the asked bitrate smaller than this share is not worth an
	// encoder reconfiguration.
	static constexpr double k_smallestChange= 0.05;

	explicit EncoderBudget(int nominalFps)
		: m_nominalIntervalMicros(1000000.0 / double(std::max(1, nominalFps)))
		, m_intervalMicros(m_nominalIntervalMicros)
	{
	}

	// Notes that a picture is submitted now.
	void addPicture(int64_t nowMicros)
	{
		if (m_hasLastPicture)
		{
			const int64_t interval= nowMicros - m_lastPictureMicros;

			if (interval > 0 && interval < k_pauseMicros)
			{
				// Pictures coming faster are followed at once, so the encoder is
				// never left asked for more than the link's target. Pictures
				// coming slower are followed gradually, so one late picture
				// does not raise the budget.
				const double blend= double(interval) < m_intervalMicros ? k_fasterBlend : k_slowerBlend;

				m_intervalMicros+= (double(interval) - m_intervalMicros) * blend;
				m_intervalMicros=
					std::clamp(m_intervalMicros, m_nominalIntervalMicros, m_nominalIntervalMicros * k_largestScale);
			}
		}

		m_lastPictureMicros= nowMicros;
		m_hasLastPicture= true;
	}

	// Pictures per second as lately measured, never above the nominal rate
	double getPictureRate() const { return 1000000.0 / m_intervalMicros; }

	// The bitrate to ask the encoder for, given the link's target. It keeps its
	// last answer until the right one has moved far enough to be worth a change.
	int getEncoderKbps(int targetKbps)
	{
		const double scale= m_intervalMicros / m_nominalIntervalMicros;
		const int wanted= int(std::lround(double(targetKbps) * scale));
		const bool isTargetNew= targetKbps != m_lastTargetKbps;
		const bool isFarOff= std::abs(wanted - m_lastEncoderKbps) > int(double(m_lastEncoderKbps) * k_smallestChange);

		if (isTargetNew || isFarOff)
		{
			m_lastTargetKbps= targetKbps;
			m_lastEncoderKbps= wanted;
		}

		return m_lastEncoderKbps;
	}

private:
	static constexpr double k_fasterBlend= 0.5;
	static constexpr double k_slowerBlend= 1.0 / 16.0;

	const double m_nominalIntervalMicros;
	double m_intervalMicros;
	int64_t m_lastPictureMicros= 0;
	bool m_hasLastPicture= false;
	int m_lastTargetKbps= 0;
	int m_lastEncoderKbps= 0;
};
} // namespace mikantap
