#include "Bench.h"

#include "Log.h"
#include "H264Bitstream.h"
#include "TestPattern.h"
#include "VideoCodec.h"

#ifdef _WIN32
#include <windows.h>

#include <timeapi.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace
{
// The window, in frames, over which the output rate is judged to have
// reached a new target, and how close counts.
constexpr int k_trackingWindowFrames= 30;
constexpr double k_trackingTolerance= 0.10;

struct FrameRecord
{
	int targetKbps= 0;
	bool wasEncoded= false;
	bool wasDropped= false;
	bool isKeyframe= false;
	size_t bytes= 0;
	// Below zero until the frame comes out of the decoder.
	double psnr= -1.0;
};

double percentile(std::vector<double> samples, double fraction)
{
	if (samples.empty())
	{
		return 0.0;
	}

	std::sort(samples.begin(), samples.end());
	return samples[std::min(samples.size() - 1, size_t(double(samples.size()) * fraction))];
}

double mean(const std::vector<double>& samples)
{
	double sum= 0.0;

	for (double sample : samples)
	{
		sum+= sample;
	}

	return samples.empty() ? 0.0 : sum / double(samples.size());
}

int targetAt(const Options& options, int second)
{
	int kbps= options.bitrateKbps;

	for (const auto& [stepSecond, stepKbps] : options.bitrateSteps)
	{
		if (second >= stepSecond)
		{
			kbps= stepKbps;
		}
	}

	return kbps;
}
} // namespace

int runBench(const Options& options)
{
	std::string error;

	std::unique_ptr<VideoEncoder> encoder= createVideoEncoder(options.encoderName, error);

	if (!encoder)
	{
		std::printf("encoder: %s\n", error.c_str());
		return 1;
	}

	EncoderSettings settings;
	settings.width= options.videoWidth;
	settings.height= options.videoHeight;
	settings.fps= options.fps;
	settings.bitrateKbps= targetAt(options, 0);
	settings.rateMode= options.rateMode;
	settings.bufferFrames= options.bufferFrames;
	settings.intraRefreshFrames= options.intraRefreshFrames;

	if (!encoder->open(settings, error))
	{
		std::printf("encoder: %s\n", error.c_str());
		return 1;
	}

	std::unique_ptr<VideoDecoder> decoder= createVideoDecoder(error);

	if (!decoder || !decoder->open(error))
	{
		std::printf("decoder: %s\n", error.c_str());
		return 1;
	}

	const int totalFrames= options.seconds * options.fps;
	std::vector<FrameRecord> records(static_cast<size_t>(totalFrames));
	std::vector<double> patternMs;
	std::vector<double> encodeMs;
	std::vector<double> decodeMs;
	std::vector<uint8_t> picture;
	std::vector<uint8_t> expected;
	int encoderHeldFrames= 0;
	int decoderHeldFrames= 0;
	int tagFailures= 0;
	int keyframesWithoutParameterSets= 0;

	const auto start= std::chrono::steady_clock::now();

#ifdef _WIN32
	// The default timer granularity would bunch paced frames together.
	timeBeginPeriod(1);
#endif

	for (int index= 0; index < totalFrames; index++)
	{
		if (options.isBenchPaced)
		{
			std::this_thread::sleep_until(start
										  + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
											  std::chrono::duration<double>(double(index) / double(options.fps))));
		}

		FrameRecord& record= records[size_t(index)];
		record.targetKbps= targetAt(options, index / options.fps);
		encoder->setBitrate(record.targetKbps);

		if (index == options.forceKeyframeAt)
		{
			encoder->requestKeyframe();
		}

		const int64_t patternStart= nowMicros();
		generateTestPattern(uint32_t(index), options.videoWidth, options.videoHeight, options.isAtlas, picture);
		const int64_t encodeStart= nowMicros();

		std::vector<EncodedFrame> encoded;

		if (!encoder->encode(picture.data(), uint32_t(index), encoded, error))
		{
			std::printf("encode failed at frame %d: %s\n", index, error.c_str());
			return 1;
		}

		const int64_t encodeEnd= nowMicros();
		patternMs.push_back(double(encodeStart - patternStart) / 1000.0);
		encodeMs.push_back(double(encodeEnd - encodeStart) / 1000.0);

		for (EncodedFrame& frame : encoded)
		{
			if (frame.frameIndex >= uint32_t(totalFrames))
			{
				continue;
			}

			encoderHeldFrames= std::max(encoderHeldFrames, index - int(frame.frameIndex));

			const AccessUnitInfo info= inspectAccessUnit(frame.data);
			FrameRecord& encodedRecord= records[frame.frameIndex];
			encodedRecord.wasEncoded= true;
			encodedRecord.isKeyframe= frame.isKeyframe;
			encodedRecord.bytes= frame.data.size();

			if (info.hasIdr && !(info.hasSps && info.hasPps))
			{
				keyframesWithoutParameterSets++;
			}

			// The tag has to survive being spliced in and read back out.
			const int64_t sendMicros= nowMicros();
			spliceFrameTag(frame.data, frame.frameIndex, sendMicros);

			uint32_t readIndex= 0;
			int64_t readMicros= 0;

			if (!readFrameTag(frame.data.data(), frame.data.size(), readIndex, readMicros)
				|| readIndex != frame.frameIndex || readMicros != sendMicros)
			{
				tagFailures++;
			}

			if (int(frame.frameIndex) == options.dropFrameAt)
			{
				encodedRecord.wasDropped= true;
				continue;
			}

			std::vector<DecodedFrame> decoded;
			const int64_t decodeStart= nowMicros();

			if (!decoder->decode(frame.data.data(), frame.data.size(), frame.frameIndex, decoded, error))
			{
				std::printf("decode failed at frame %u: %s\n", frame.frameIndex, error.c_str());
				return 1;
			}

			decodeMs.push_back(double(nowMicros() - decodeStart) / 1000.0);

			for (const DecodedFrame& shown : decoded)
			{
				if (shown.frameIndex >= uint32_t(totalFrames) || shown.width != options.videoWidth
					|| shown.height != options.videoHeight)
				{
					continue;
				}

				decoderHeldFrames= std::max(decoderHeldFrames, int(frame.frameIndex) - int(shown.frameIndex));

				generateTestPattern(shown.frameIndex, options.videoWidth, options.videoHeight, options.isAtlas,
									expected);
				records[shown.frameIndex].psnr= lumaPsnr(expected.data(), options.videoWidth, shown.luma.data(),
														 shown.width, shown.width, shown.height);
			}
		}
	}

	// What the run usually scores, and so what counts as a wrong picture.
	std::vector<double> scores;
	std::vector<double> normalBytes;

	for (const FrameRecord& record : records)
	{
		if (record.psnr >= 0.0)
		{
			scores.push_back(record.psnr);
		}

		if (record.wasEncoded && !record.isKeyframe)
		{
			normalBytes.push_back(double(record.bytes));
		}
	}

#ifdef _WIN32
	timeEndPeriod(1);
#endif

	// The score of an undamaged picture. Taken high in the range, so a run where
	// most pictures are damaged still measures against the good ones.
	const double usualScore= percentile(scores, 0.9);
	const double usualNormalBytes= percentile(normalBytes, 0.5);

	std::printf("\n==== bench: %s ====\n", options.encoderName.c_str());
	std::printf("  encoder            %s\n", encoder->describe().c_str());
	std::printf("  picture            %dx%d%s at %d fps, %d frames, %s\n", options.videoWidth, options.videoHeight,
				options.isAtlas ? " atlas" : "", options.fps, totalFrames,
				options.isBenchPaced ? "fed at the frame rate" : "fed as fast as possible");
	std::printf("  pattern            %.2f ms a frame\n", mean(patternMs));
	std::printf("  encode             p50 %.2f  p99 %.2f  max %.2f ms, so up to %.0f fps\n", percentile(encodeMs, 0.5),
				percentile(encodeMs, 0.99), percentile(encodeMs, 1.0), 1000.0 / std::max(mean(encodeMs), 0.001));
	std::printf("  decode             p50 %.2f  p99 %.2f  max %.2f ms\n", percentile(decodeMs, 0.5),
				percentile(decodeMs, 0.99), percentile(decodeMs, 1.0));
	std::printf("  frames held back   encoder %d, decoder %d\n", encoderHeldFrames, decoderHeldFrames);
	std::printf("  frame tag          %d failed the round trip\n", tagFailures);
	std::printf("  parameter sets     %d keyframes came without them\n", keyframesWithoutParameterSets);
	std::printf("  normal frame       %.0f bytes (median)\n", usualNormalBytes);

	int keyframes= 0;

	for (int index= 0; index < totalFrames; index++)
	{
		const FrameRecord& record= records[size_t(index)];

		if (record.isKeyframe && keyframes++ < 8)
		{
			std::printf("  keyframe           frame %d, %zu bytes, %.1f times a normal frame%s\n", index, record.bytes,
						usualNormalBytes > 0.0 ? double(record.bytes) / usualNormalBytes : 0.0,
						options.forceKeyframeAt >= 0 && index >= options.forceKeyframeAt
							? (" (asked for at " + std::to_string(options.forceKeyframeAt) + ")").c_str()
							: "");
		}
	}

	std::printf("  keyframes          %d in all\n", keyframes);

	// How long the output takes to follow each change of target.
	for (const auto& [stepSecond, stepKbps] : options.bitrateSteps)
	{
		const int stepFrame= stepSecond * options.fps;

		if (stepSecond == 0 || stepFrame + k_trackingWindowFrames >= totalFrames)
		{
			continue;
		}

		int settledAfter= -1;

		for (int windowStart= stepFrame; windowStart + k_trackingWindowFrames <= totalFrames; windowStart++)
		{
			size_t bytes= 0;

			for (int index= windowStart; index < windowStart + k_trackingWindowFrames; index++)
			{
				bytes+= records[size_t(index)].bytes;
			}

			const double kbps= double(bytes) * 8.0 / 1000.0 * double(options.fps) / double(k_trackingWindowFrames);

			if (std::fabs(kbps - double(stepKbps)) <= double(stepKbps) * k_trackingTolerance)
			{
				settledAfter= windowStart - stepFrame;
				break;
			}
		}

		if (settledAfter >= 0)
		{
			std::printf("  bitrate step       to %d kbps at second %d: within 10%% after %d frames\n", stepKbps,
						stepSecond, settledAfter);
		}
		else
		{
			std::printf("  bitrate step       to %d kbps at second %d: never within 10%%\n", stepKbps, stepSecond);
		}
	}

	int wrongFrames= 0;
	int firstWrong= -1;
	int lastWrong= -1;
	int neverShown= 0;

	for (int index= 0; index < totalFrames; index++)
	{
		const FrameRecord& record= records[size_t(index)];

		if (record.psnr < 0.0)
		{
			neverShown++;
			continue;
		}

		if (isPictureWrong(record.psnr, usualScore))
		{
			wrongFrames++;
			firstWrong= firstWrong < 0 ? index : firstWrong;
			lastWrong= index;
		}
	}

	std::printf("  picture score      usual %.1f dB, lowest %.1f dB\n", usualScore, percentile(scores, 0.0));
	std::printf("  never shown        %d frames%s\n", neverShown,
				options.dropFrameAt >= 0 ? (" (frame " + std::to_string(options.dropFrameAt) + " was dropped)").c_str()
										 : "");

	if (wrongFrames > 0)
	{
		std::printf("  wrong pictures     %d frames, from frame %d to frame %d\n", wrongFrames, firstWrong, lastWrong);
	}
	else
	{
		std::printf("  wrong pictures     none\n");
	}

	std::printf("\n  second  target  actual  largest  keyframes  lowest score  wrong\n");

	for (int second= 0; second < options.seconds; second++)
	{
		size_t bytes= 0;
		size_t largest= 0;
		int secondKeyframes= 0;
		int secondWrong= 0;
		double lowest= 99.0;

		for (int index= second * options.fps; index < (second + 1) * options.fps; index++)
		{
			const FrameRecord& record= records[size_t(index)];
			bytes+= record.bytes;
			largest= std::max(largest, record.bytes);
			secondKeyframes+= record.isKeyframe ? 1 : 0;

			if (record.psnr >= 0.0)
			{
				lowest= std::min(lowest, record.psnr);
				secondWrong+= isPictureWrong(record.psnr, usualScore) ? 1 : 0;
			}
		}

		std::printf("  %6d  %6d  %6.0f  %7zu  %9d  %12.1f  %5d\n", second,
					records[size_t(second * options.fps)].targetKbps, double(bytes) * 8.0 / 1000.0, largest,
					secondKeyframes, lowest, secondWrong);
	}

	std::fflush(stdout);
	return 0;
}
