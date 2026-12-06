#include "Stats.h"

#include "TestPattern.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace
{
double percentile(const std::vector<double>& sorted, double fraction)
{
	if (sorted.empty())
	{
		return std::nan("");
	}

	const size_t index= std::min(sorted.size() - 1, size_t(double(sorted.size()) * fraction));
	return sorted[index];
}

void printDistribution(const char* label, std::vector<double> samples, const char* unit)
{
	std::sort(samples.begin(), samples.end());

	if (samples.empty())
	{
		std::printf("  %-28s n=0\n", label);
		return;
	}

	std::printf("  %-28s n=%-7zu p50=%8.2f  p95=%8.2f  p99=%8.2f  max=%8.2f %s\n", label, samples.size(),
				percentile(samples, 0.50), percentile(samples, 0.95), percentile(samples, 0.99), samples.back(), unit);
}
} // namespace

void ReceiverStats::addPicture(uint32_t frameIndex, double psnr, double decodeMs)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_decodeMillis.push_back(decodeMs);

	// The picture is nearly always one of the last few frames in.
	for (auto frame= m_frames.rbegin(); frame != m_frames.rend(); ++frame)
	{
		if (frame->frameIndex == frameIndex)
		{
			frame->psnr= psnr;
			return;
		}

		if (frame->frameIndex < frameIndex)
		{
			return;
		}
	}
}

void ReceiverStats::addPing(int64_t t0, int64_t senderMicros, int64_t t1)
{
	std::lock_guard<std::mutex> lock(m_mutex);

	const int64_t roundTrip= t1 - t0;
	m_roundTripMillis.push_back(double(roundTrip) / 1000.0);

	if (!m_hasOffset || roundTrip < m_bestRoundTripMicros)
	{
		m_hasOffset= true;
		m_bestRoundTripMicros= roundTrip;
		m_clockOffsetMicros= senderMicros - (t0 + t1) / 2;
	}
}

void ReceiverStats::addFrame(const mikantap::ReceivedFrameInfo& info, bool isComplete, size_t bytes,
							 int64_t arrivalMicros)
{
	std::lock_guard<std::mutex> lock(m_mutex);

	// The link hands frames over in order, so a jump in the index is frames
	// that never arrived.
	if (m_hasSeenFrame && info.frameIndex > m_lastFrameIndex)
	{
		m_missingFrames+= info.frameIndex - m_lastFrameIndex - 1;
	}

	m_hasSeenFrame= true;
	m_lastFrameIndex= info.frameIndex;

	m_frames.push_back(FrameRecord{info.frameIndex, info.isKeyframe, isComplete, info.isShowable, uint32_t(bytes),
								   info.sendMicros, arrivalMicros, -1.0});

	// A freeze runs from the first frame that may not be shown to the next one
	// that may.
	if (!info.isShowable && !m_isFrozen)
	{
		m_isFrozen= true;
		m_freezeStartMicros= arrivalMicros;
	}
	else if (info.isShowable && m_isFrozen)
	{
		m_isFrozen= false;
		m_freezeMillis.push_back(double(arrivalMicros - m_freezeStartMicros) / 1000.0);
	}
}

uint64_t ReceiverStats::framesSeen() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_frames.size();
}

void ReceiverStats::printSummary(const RunInfo& info) const
{
	std::lock_guard<std::mutex> lock(m_mutex);

	std::vector<double> latencyMillis;
	std::vector<double> keyframeLatencyMillis;
	uint64_t damaged= 0;
	uint64_t undecodable= 0;
	uint64_t keyframes= 0;
	uint64_t totalBytes= 0;

	for (const FrameRecord& frame : m_frames)
	{
		totalBytes+= frame.bytes;
		damaged+= frame.isComplete ? 0 : 1;
		undecodable+= frame.isDecodable ? 0 : 1;
		keyframes+= frame.isKeyframe ? 1 : 0;

		if (frame.isComplete && m_hasOffset)
		{
			const double latency= double(frame.arrivalMicros + m_clockOffsetMicros - frame.sendMicros) / 1000.0;
			latencyMillis.push_back(latency);

			if (frame.isKeyframe)
			{
				keyframeLatencyMillis.push_back(latency);
			}
		}
	}

	const uint64_t expected= m_frames.size() + m_missingFrames;
	const double seconds=
		m_frames.size() >= 2 ? double(m_frames.back().arrivalMicros - m_frames.front().arrivalMicros) / 1e6 : 0.0;
	const auto percentOf= [expected](uint64_t count)
	{ return expected > 0 ? 100.0 * double(count) / double(expected) : 0.0; };

	double freezeTotalMillis= 0.0;

	for (double freeze : m_freezeMillis)
	{
		freezeTotalMillis+= freeze;
	}

	// A freeze still open at the end counts up to the last frame seen.
	if (m_isFrozen && !m_frames.empty())
	{
		freezeTotalMillis+= double(m_frames.back().arrivalMicros - m_freezeStartMicros) / 1000.0;
	}

	std::printf("\n==== receiver summary ====\n");
	std::printf("  path                         %s\n", info.path.c_str());
	std::printf("  connect time                 %.2f s\n", info.connectSeconds);
	std::printf("  clock offset                 %.3f ms (from a %.3f ms round trip)\n",
				double(m_clockOffsetMicros) / 1000.0, double(m_bestRoundTripMicros) / 1000.0);
	std::printf("  frames                       %zu received of %llu expected, %llu keyframes\n", m_frames.size(),
				(unsigned long long)expected, (unsigned long long)keyframes);
	std::printf("  received bitrate             %.0f kbps over %.1f s\n",
				seconds > 0.0 ? double(totalBytes) * 8.0 / 1000.0 / seconds : 0.0, seconds);
	std::printf("  never arrived                %llu (%.3f%%)\n", (unsigned long long)m_missingFrames,
				percentOf(m_missingFrames));
	std::printf("  damaged                      %llu (%.3f%%), plus %llu with no readable tag\n",
				(unsigned long long)damaged, percentOf(damaged), (unsigned long long)info.untaggedFrames);
	std::printf("  undecodable                  %llu (%.3f%%), counting never arrived: %.3f%%\n",
				(unsigned long long)undecodable, percentOf(undecodable), percentOf(undecodable + m_missingFrames));
	std::printf("  late pieces                  %llu\n", (unsigned long long)info.lateFrames);
	std::printf("  rtp packets                  %llu seen, %llu dropped by injection (%.3f%%)\n",
				(unsigned long long)info.rtpPackets, (unsigned long long)info.droppedPackets,
				info.rtpPackets > 0 ? 100.0 * double(info.droppedPackets) / double(info.rtpPackets) : 0.0);
	std::printf("  out of order packets         %llu (%.3f%%)\n", (unsigned long long)info.reorderedPackets,
				info.rtpPackets > 0 ? 100.0 * double(info.reorderedPackets) / double(info.rtpPackets) : 0.0);
	std::printf("  reorder buffer               %s\n", info.reorderReport.c_str());
	std::printf("  emulated link                %llu packets dropped\n", (unsigned long long)info.linkDroppedPackets);
	std::printf("  rate control                 %s\n", info.rateReport.c_str());
	std::printf("  pings                        %zu answered of %llu sent\n", m_roundTripMillis.size(),
				(unsigned long long)info.pingsSent);
	std::printf("  keyframe requests            %llu\n", (unsigned long long)info.keyframeRequests);
	std::printf("  freezes                      %zu, %.1f ms in total (%.2f%% of the run)%s\n", m_freezeMillis.size(),
				freezeTotalMillis, seconds > 0.0 ? freezeTotalMillis / (seconds * 10.0) : 0.0,
				m_isFrozen ? ", still frozen at the end" : "");

	// Real video: how the decoded pictures scored against what they should show.
	std::vector<double> scores;

	for (const FrameRecord& frame : m_frames)
	{
		if (frame.psnr >= 0.0)
		{
			scores.push_back(frame.psnr);
		}
	}

	if (!scores.empty())
	{
		std::vector<double> sortedScores= scores;
		std::sort(sortedScores.begin(), sortedScores.end());

		// An undamaged picture's score, taken high in the range.
		const double usualScore= percentile(sortedScores, 0.9);
		uint64_t wrongPictures= 0;
		uint64_t wrongAndShown= 0;

		for (const FrameRecord& frame : m_frames)
		{
			if (frame.psnr >= 0.0 && isPictureWrong(frame.psnr, usualScore))
			{
				wrongPictures++;
				wrongAndShown+= frame.isDecodable ? 1 : 0;
			}
		}

		std::printf("  pictures                     %zu decoded, usual score %.1f dB, lowest %.1f dB\n", scores.size(),
					usualScore, sortedScores.front());
		std::printf("  wrong pictures               %llu (%.3f%%), of which %llu the receiver would have shown\n",
					(unsigned long long)wrongPictures, percentOf(wrongPictures), (unsigned long long)wrongAndShown);
		std::printf("  decoder                      %s\n", info.decoderReport.c_str());
		printDistribution("decode time", m_decodeMillis, "ms");
	}

	printDistribution("frame latency", latencyMillis, "ms");
	printDistribution("keyframe latency", keyframeLatencyMillis, "ms");
	printDistribution("data channel round trip", m_roundTripMillis, "ms");
	printDistribution("freeze duration", m_freezeMillis, "ms");

	if (!info.senderReport.empty())
	{
		std::printf("  sender                       %s\n", info.senderReport.c_str());
	}

	std::fflush(stdout);
}

bool ReceiverStats::writeCsv(const std::string& path) const
{
	std::lock_guard<std::mutex> lock(m_mutex);

	std::FILE* file= std::fopen(path.c_str(), "w");

	if (file == nullptr)
	{
		return false;
	}

	std::fprintf(file, "frame_index,keyframe,complete,decodable,bytes,send_us,arrival_us,latency_ms\n");

	for (const FrameRecord& frame : m_frames)
	{
		const double latency= double(frame.arrivalMicros + m_clockOffsetMicros - frame.sendMicros) / 1000.0;

		std::fprintf(file, "%u,%d,%d,%d,%u,%lld,%lld,%.3f\n", frame.frameIndex, frame.isKeyframe ? 1 : 0,
					 frame.isComplete ? 1 : 0, frame.isDecodable ? 1 : 0, frame.bytes, (long long)frame.sendMicros,
					 (long long)frame.arrivalMicros, latency);
	}

	std::fclose(file);
	return true;
}
