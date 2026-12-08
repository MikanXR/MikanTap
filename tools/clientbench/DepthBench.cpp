#include "Commands.h"

#include "DepthCodec.h"
#include "Recording.h"
#include "TapVideo.h"
#include "VideoCodec.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace
{
// Frames before this one are left out of the scores, while the encoder's rate
// control settles
constexpr int k_settleFrames= 30;
// One frame in this many is scored
constexpr int k_scoreEvery= 6;
// A recorded depth step wider than this, across a 3x3 neighborhood, is an edge
constexpr float k_edgeJump= 0.01f;
// The coarse step that the receiver's edge rule acts on
constexpr float k_ruleJump= 0.02f;
// An error past this share of the range is counted as gross
constexpr float k_grossError= 0.005f;
constexpr float k_behindError= 0.0025f;

enum class Tiles
{
	halfPoint,
	halfNearest,
	// Half size, each sample the nearest drawn pixel of its block, and the
	// samples around the drawn ones filled with their depth
	halfFilled,
	full,
};

// Where a recording's surfaces sit in the range can be moved, to measure a
// client whose scene is nearer or farther. A pixel with no surface stays at
// the far plane.
float s_depthGain= 1.f;
float s_depthOffset= 0.f;
constexpr float k_noSurface= 0.999f;
bool s_skipCodec= false;

float readDepth(const uint8_t* rgba)
{
	const float depth= unpackClientDepth(rgba);
	return depth >= k_noSurface ? 1.f : std::min(k_noSurface, depth * s_depthGain + s_depthOffset);
}

// How many samples past the drawn ones take their depth
constexpr int k_fillReach= 12;

// width by height depth to half that, keeping only what the client drew: each
// sample is the nearest drawn pixel of its 2x2 block. A sample with no drawn
// pixel within `reach` samples keeps its own depth. One nearer takes the
// depth of the drawn samples beside it, so the codec meets no step at the
// edge of what was drawn, where a step would smear into it.
void downsampleDrawnDepth(const std::vector<float>& depth, const uint8_t* colorRgba, int width, int height, int reach,
						  std::vector<float>& outDepth)
{
	const int halfWidth= width / 2;
	const int halfHeight= height / 2;
	std::vector<uint8_t> isFilled(size_t(halfWidth) * size_t(halfHeight), 0);

	outDepth.resize(isFilled.size());

	for (int y= 0; y < halfHeight; y++)
	{
		for (int x= 0; x < halfWidth; x++)
		{
			float nearestDrawn= 2.f;
			float nearestAny= 1.f;

			for (int dy= 0; dy < 2; dy++)
			{
				for (int dx= 0; dx < 2; dx++)
				{
					const size_t at= size_t(y * 2 + dy) * size_t(width) + size_t(x * 2 + dx);

					nearestAny= std::min(nearestAny, depth[at]);

					if (colorRgba[at * 4 + 3] > 0 && depth[at] < k_noSurface)
					{
						nearestDrawn= std::min(nearestDrawn, depth[at]);
					}
				}
			}

			const size_t sample= size_t(y) * size_t(halfWidth) + size_t(x);

			isFilled[sample]= nearestDrawn < 2.f ? 1 : 0;
			outDepth[sample]= nearestDrawn < 2.f ? nearestDrawn : nearestAny;
		}
	}

	std::vector<uint8_t> wasFilled;
	std::vector<float> before;

	for (int pass= 0; pass < reach; pass++)
	{
		wasFilled= isFilled;
		before= outDepth;

		for (int y= 0; y < halfHeight; y++)
		{
			for (int x= 0; x < halfWidth; x++)
			{
				const size_t sample= size_t(y) * size_t(halfWidth) + size_t(x);

				if (wasFilled[sample] != 0)
				{
					continue;
				}

				float sum= 0.f;
				int count= 0;

				for (const auto& [dx, dy] : {std::pair{-1, 0}, std::pair{1, 0}, std::pair{0, -1}, std::pair{0, 1}})
				{
					const int nx= x + dx;
					const int ny= y + dy;

					if (nx < 0 || ny < 0 || nx >= halfWidth || ny >= halfHeight)
					{
						continue;
					}

					const size_t neighbor= size_t(ny) * size_t(halfWidth) + size_t(nx);

					if (wasFilled[neighbor] != 0)
					{
						sum+= before[neighbor];
						count++;
					}
				}

				if (count > 0)
				{
					outDepth[sample]= sum / float(count);
					isFilled[sample]= 1;
				}
			}
		}
	}
}

const char* describe(Tiles tiles)
{
	switch (tiles)
	{
	case Tiles::halfPoint:
		return "half point  ";
	case Tiles::halfNearest:
		return "half nearest";
	case Tiles::halfFilled:
		return "half filled ";
	case Tiles::full:
		return "full        ";
	}

	return "";
}

// What a scored frame is compared against, worked out once
struct Truth
{
	std::vector<float> depth;
	// The spread of depth over each pixel's 3x3 neighborhood
	std::vector<float> spread;
	// The client drew something here
	std::vector<uint8_t> isVisible;
};

struct ErrorSet
{
	static constexpr int k_bins= 4000;
	static constexpr float k_binWidth= 0.00001f;

	uint64_t count= 0;
	double sum= 0.0;
	uint64_t gross= 0;
	uint64_t wrongSide= 0;
	// Rebuilt farther than recorded by more than k_behindError: the pixel can
	// drop behind something it stood in front of
	uint64_t behind= 0;
	std::vector<uint64_t> bins= std::vector<uint64_t>(k_bins + 1, 0);

	void add(float signedError, float spread)
	{
		const float error= std::fabs(signedError);

		behind+= signedError > k_behindError ? 1 : 0;
		count++;
		sum+= error;
		gross+= error > k_grossError ? 1 : 0;
		wrongSide+= error > spread * 0.5f ? 1 : 0;
		bins[size_t(std::min(float(k_bins), error / k_binWidth))]++;
	}

	double mean() const { return count == 0 ? 0.0 : sum / double(count); }

	double percentile(double fraction) const
	{
		uint64_t seen= 0;

		for (int bin= 0; bin <= k_bins; bin++)
		{
			seen+= bins[size_t(bin)];

			if (double(seen) >= double(count) * fraction)
			{
				return double(bin) * double(k_binWidth);
			}
		}

		return double(k_bins) * double(k_binWidth);
	}

	double share(uint64_t part) const { return count == 0 ? 0.0 : 100.0 * double(part) / double(count); }
};

struct Scores
{
	ErrorSet visible;
	ErrorSet visibleEdge;
};

void buildTruth(const RecordedStream& color, const RecordedStream& depth, int frame, bool scoreSurfaces, Truth& truth)
{
	const int width= depth.width;
	const int height= depth.height;
	const uint8_t* depthPixels= depth.frame(frame);
	const uint8_t* colorPixels= color.frame(frame);

	truth.depth.resize(size_t(width) * size_t(height));
	truth.spread.resize(truth.depth.size());
	truth.isVisible.resize(truth.depth.size());

	for (size_t at= 0; at < truth.depth.size(); at++)
	{
		truth.depth[at]= readDepth(depthPixels + at * 4);
		truth.isVisible[at]= truth.depth[at] < k_noSurface && (colorPixels[at * 4 + 3] > 0 || scoreSurfaces) ? 1 : 0;
	}

	for (int y= 0; y < height; y++)
	{
		for (int x= 0; x < width; x++)
		{
			float lowest= 1.f;
			float highest= 0.f;

			for (int dy= -1; dy <= 1; dy++)
			{
				const int row= std::clamp(y + dy, 0, height - 1);

				for (int dx= -1; dx <= 1; dx++)
				{
					const float value=
						truth.depth[size_t(row) * size_t(width) + size_t(std::clamp(x + dx, 0, width - 1))];

					lowest= std::min(lowest, value);
					highest= std::max(highest, value);
				}
			}

			truth.spread[size_t(y) * size_t(width) + size_t(x)]= highest - lowest;
		}
	}
}

// Scores a rebuilt depth tile against the recorded depth, the tile stretched
// to the picture's size by repeating samples
void score(const Truth& truth, int width, int height, const std::vector<float>& tile, int tileWidth, int scale,
		   Scores& scores)
{
	for (int y= 0; y < height; y++)
	{
		const float* tileRow= tile.data() + size_t(y / scale) * size_t(tileWidth);

		for (int x= 0; x < width; x++)
		{
			const size_t at= size_t(y) * size_t(width) + size_t(x);

			if (truth.isVisible[at] == 0)
			{
				continue;
			}

			const float error= tileRow[x / scale] - truth.depth[at];

			scores.visible.add(error, 1.f);

			if (truth.spread[at] > k_edgeJump)
			{
				scores.visibleEdge.add(error, truth.spread[at]);
			}
		}
	}
}

void writeTile(std::vector<uint8_t>& nv12, int atlasWidth, int left, int top, const std::vector<uint8_t>& tile,
			   int tileWidth, int tileHeight)
{
	for (int y= 0; y < tileHeight; y++)
	{
		std::memcpy(nv12.data() + size_t(top + y) * size_t(atlasWidth) + size_t(left),
					tile.data() + size_t(y) * size_t(tileWidth), size_t(tileWidth));
	}
}

void readTile(const DecodedFrame& frame, int left, int top, int tileWidth, int tileHeight, std::vector<float>& outTile)
{
	outTile.resize(size_t(tileWidth) * size_t(tileHeight));

	for (int y= 0; y < tileHeight; y++)
	{
		const uint8_t* row= frame.luma.data() + size_t(top + y) * size_t(frame.width) + size_t(left);

		for (int x= 0; x < tileWidth; x++)
		{
			outTile[size_t(y) * size_t(tileWidth) + size_t(x)]= fromLuma(row[x]);
		}
	}
}

struct RunResult
{
	bool isRun= false;
	double actualKbps= 0.0;
	double encodeMs= 0.0;
	double decodeMs= 0.0;
	int atlasWidth= 0;
	int atlasHeight= 0;
	Scores plain;
	Scores ruled;
};

int64_t nowMicros()
{
	return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
		.count();
}

RunResult runOne(const RecordedStream& color, const RecordedStream& depth, const RecordedStream& shadow,
				 const std::vector<Truth>& truths, const std::string& encoderName, Tiles tiles, int segments, int kbps,
				 int fps)
{
	RunResult result;
	std::string error;
	const int width= color.width;
	const int height= color.height;
	const int scale= tiles == Tiles::full ? 1 : 2;
	const int tileWidth= width / scale;
	const int tileHeight= height / scale;
	const int shadowWidth= width / 2;
	const int shadowHeight= height / 2;
	// Color and alpha on top. Below them the coarse and fine tiles, and the
	// shadow tile beside them when they are half size, under them when not.
	const int atlasWidth= width * 2;
	// Full size tiles leave no room for a shadow tile. Shadow would ride in
	// the chroma under them, which is half size already and otherwise unused.
	const int atlasHeight= height + tileHeight;

	std::unique_ptr<VideoEncoder> encoder= createVideoEncoder(encoderName, error);
	std::unique_ptr<VideoDecoder> decoder= createVideoDecoder(error);
	EncoderSettings settings;

	settings.width= atlasWidth;
	settings.height= atlasHeight;
	settings.fps= fps;
	settings.bitrateKbps= kbps;

	if (!encoder || !encoder->open(settings, error) || !decoder || !decoder->open(error))
	{
		std::printf("  %s %2d segments %5d kbps at %dx%d: %s\n", describe(tiles), segments, kbps, atlasWidth,
					atlasHeight, error.c_str());
		return result;
	}

	std::vector<uint8_t> top;
	std::vector<uint8_t> nv12(size_t(atlasWidth) * size_t(atlasHeight) * 3 / 2);
	std::vector<float> truthDepth(size_t(width) * size_t(height));
	std::vector<float> tileDepth;
	std::vector<uint8_t> coarseTile(size_t(tileWidth) * size_t(tileHeight));
	std::vector<uint8_t> fineTile(coarseTile.size());
	std::vector<uint8_t> shadowTile(size_t(shadowWidth) * size_t(shadowHeight));
	std::vector<float> coarse;
	std::vector<float> fine;
	std::vector<float> rebuilt;
	size_t bytes= 0;
	int framesCounted= 0;
	double encodeMicros= 0.0;
	double decodeMicros= 0.0;
	int decodes= 0;

	for (int frame= 0; frame < color.frameCount; frame++)
	{
		int topWidth= 0;
		int topHeight= 0;
		mikantap::RgbaPictureView view;

		view.pixels= color.frame(frame);
		view.width= width;
		view.height= height;
		view.strideBytes= width * 4;

		if (!mikantap::packAtlas(view, top, topWidth, topHeight) || topWidth != atlasWidth || topHeight != height)
		{
			std::printf("the color picture would not pack\n");
			return result;
		}

		// Luma: the packed top, then black. Chroma: the packed top's, then grey.
		std::fill(nv12.begin(), nv12.begin() + size_t(atlasWidth) * size_t(atlasHeight), uint8_t(k_lumaFloor));
		std::fill(nv12.begin() + size_t(atlasWidth) * size_t(atlasHeight), nv12.end(), uint8_t(128));
		std::memcpy(nv12.data(), top.data(), size_t(atlasWidth) * size_t(height));
		std::memcpy(nv12.data() + size_t(atlasWidth) * size_t(atlasHeight),
					top.data() + size_t(atlasWidth) * size_t(height), size_t(atlasWidth) * size_t(height) / 2);

		const uint8_t* depthPixels= depth.frame(frame);

		for (size_t at= 0; at < truthDepth.size(); at++)
		{
			truthDepth[at]= readDepth(depthPixels + at * 4);
		}

		const std::vector<float>* source= &truthDepth;

		if (tiles == Tiles::halfFilled)
		{
			downsampleDrawnDepth(truthDepth, color.frame(frame), width, height, k_fillReach, tileDepth);
			source= &tileDepth;
		}
		else if (tiles != Tiles::full)
		{
			downsampleDepth(truthDepth, width, height,
							tiles == Tiles::halfPoint ? DownsampleRule::point : DownsampleRule::nearest, tileDepth);
			source= &tileDepth;
		}

		for (size_t at= 0; at < coarseTile.size(); at++)
		{
			coarseTile[at]= toLuma((*source)[at]);
			fineTile[at]= toLuma(fineOf((*source)[at], segments));
		}

		const uint8_t* shadowPixels= shadow.frame(frame);

		for (int y= 0; y < shadowHeight; y++)
		{
			for (int x= 0; x < shadowWidth; x++)
			{
				const uint8_t* pixel= shadowPixels + (size_t(y) * 2 * size_t(shadow.width) + size_t(x) * 2) * 4;

				shadowTile[size_t(y) * size_t(shadowWidth) + size_t(x)]= toLuma(float(pixel[0]) / 255.f);
			}
		}

		writeTile(nv12, atlasWidth, 0, height, coarseTile, tileWidth, tileHeight);
		writeTile(nv12, atlasWidth, tileWidth, height, fineTile, tileWidth, tileHeight);

		if (tiles != Tiles::full)
		{
			writeTile(nv12, atlasWidth, tileWidth * 2, height, shadowTile, shadowWidth, shadowHeight);
		}

		std::vector<EncodedFrame> encoded;
		const int64_t encodeStart= nowMicros();

		if (!encoder->encode(nv12.data(), uint32_t(frame), encoded, error))
		{
			std::printf("encode failed at frame %d: %s\n", frame, error.c_str());
			return result;
		}

		encodeMicros+= double(nowMicros() - encodeStart);

		for (const EncodedFrame& unit : encoded)
		{
			if (int(unit.frameIndex) >= k_settleFrames)
			{
				bytes+= unit.data.size();
				framesCounted++;
			}

			std::vector<DecodedFrame> decoded;
			const int64_t decodeStart= nowMicros();

			if (!decoder->decode(unit.data.data(), unit.data.size(), unit.frameIndex, decoded, error))
			{
				std::printf("decode failed at frame %u: %s\n", unit.frameIndex, error.c_str());
				return result;
			}

			decodeMicros+= double(nowMicros() - decodeStart);
			decodes++;

			if (s_skipCodec && unit.frameIndex == uint32_t(frame))
			{
				// The atlas as it went in, to tell what the layout loses from
				// what the codec loses
				DecodedFrame untouched;

				untouched.frameIndex= unit.frameIndex;
				untouched.width= atlasWidth;
				untouched.height= atlasHeight;
				untouched.luma.assign(nv12.begin(), nv12.begin() + size_t(atlasWidth) * size_t(atlasHeight));
				decoded.clear();
				decoded.push_back(std::move(untouched));
			}

			for (const DecodedFrame& shown : decoded)
			{
				const int index= int(shown.frameIndex);

				if (index < k_settleFrames || index % k_scoreEvery != 0 || shown.width != atlasWidth
					|| shown.height < atlasHeight)
				{
					continue;
				}

				const Truth& truth= truths[size_t(index / k_scoreEvery)];

				readTile(shown, 0, height, tileWidth, tileHeight, coarse);
				readTile(shown, tileWidth, height, tileWidth, tileHeight, fine);
				rebuilt.resize(coarse.size());

				for (size_t at= 0; at < rebuilt.size(); at++)
				{
					rebuilt[at]= depthFromTiles(coarse[at], fine[at], segments);
				}

				score(truth, width, height, rebuilt, tileWidth, scale, result.plain);
				applyNearestAtEdges(coarse, tileWidth, tileHeight, k_ruleJump, rebuilt);
				score(truth, width, height, rebuilt, tileWidth, scale, result.ruled);
			}
		}
	}

	result.isRun= true;
	result.atlasWidth= atlasWidth;
	result.atlasHeight= atlasHeight;
	result.actualKbps= framesCounted == 0 ? 0.0 : double(bytes) * 8.0 / 1000.0 * double(fps) / double(framesCounted);
	result.encodeMs= encodeMicros / 1000.0 / double(std::max(1, color.frameCount));
	result.decodeMs= decodeMicros / 1000.0 / double(std::max(1, decodes));
	return result;
}

void printScores(const char* rule, const Scores& scores, double rangeMeters)
{
	const double toMm= rangeMeters * 1000.0;

	std::printf(
		"      %-8s  visible: mean %6.1f  p50 %6.1f  p99 %7.1f mm  gross %5.2f%%   edges: mean %7.1f  p99 %7.1f mm  "
		"wrong side %5.1f%%  behind %5.2f%%  (%llu px)\n",
		rule, scores.visible.mean() * toMm, scores.visible.percentile(0.5) * toMm,
		scores.visible.percentile(0.99) * toMm, scores.visible.share(scores.visible.gross),
		scores.visibleEdge.mean() * toMm, scores.visibleEdge.percentile(0.99) * toMm,
		scores.visibleEdge.share(scores.visibleEdge.wrongSide), scores.visible.share(scores.visible.behind),
		static_cast<unsigned long long>(scores.visibleEdge.count));
}
} // namespace

int runDepthBench(const DepthBenchOptions& options)
{
	RecordedStream color;
	RecordedStream depth;
	RecordedStream shadow;
	std::string error;

	if (!readStream(options.inDir + "/color.rgba", 0, options.frames, color, error)
		|| !readStream(options.inDir + "/depth.rgba", 0, options.frames, depth, error)
		|| !readStream(options.inDir + "/shadow.rgba", 0, options.frames, shadow, error))
	{
		std::printf("%s\n", error.c_str());
		return 1;
	}

	if (depth.width != color.width || depth.height != color.height || shadow.width != color.width
		|| shadow.height != color.height || depth.frameCount != color.frameCount
		|| shadow.frameCount != color.frameCount)
	{
		std::printf("the three recorded buffers differ in size or length\n");
		return 1;
	}

	s_skipCodec= options.skipCodec;
	s_depthGain= float(options.depthGain);
	s_depthOffset= float(options.depthOffset);

	std::vector<Truth> truths(size_t(color.frameCount / k_scoreEvery + 1));
	uint64_t visible= 0;
	uint64_t scored= 0;
	double nearest= 1.0;
	double farthest= 0.0;

	for (int frame= 0; frame < color.frameCount; frame+= k_scoreEvery)
	{
		Truth& truth= truths[size_t(frame / k_scoreEvery)];

		buildTruth(color, depth, frame, options.scoreSurfaces, truth);

		for (size_t at= 0; at < truth.depth.size(); at++)
		{
			scored++;

			if (truth.isVisible[at] != 0)
			{
				visible++;
				nearest= std::min(nearest, double(truth.depth[at]));
				farthest= std::max(farthest, double(truth.depth[at]));
			}
		}
	}

	std::printf("recording          %dx%d, %d frames at %d fps\n", color.width, color.height, color.frameCount,
				options.fps);
	std::printf("visible pixels     %.1f%% of the picture, depth from %.4f to %.4f of the range\n",
				100.0 * double(visible) / double(std::max<uint64_t>(1, scored)), nearest, farthest);
	std::printf("range              %.2f m, so one part in 256 is %.1f mm\n", options.rangeMeters,
				options.rangeMeters * 1000.0 / 256.0);
	std::printf("encoder            %s\n\n", options.encoderName.c_str());

	for (Tiles tiles : {Tiles::halfPoint, Tiles::halfNearest, Tiles::halfFilled, Tiles::full})
	{
		if (options.onlyFilledTiles && tiles != Tiles::halfFilled)
		{
			continue;
		}

		if (tiles == Tiles::full && !options.withFullTiles)
		{
			continue;
		}

		for (int segments : options.segments)
		{
			for (int kbps : options.kbps)
			{
				const RunResult result=
					runOne(color, depth, shadow, truths, options.encoderName, tiles, segments, kbps, options.fps);

				if (!result.isRun)
				{
					continue;
				}

				std::printf("  %s %2d segments %5d kbps  (%dx%d, actual %.0f kbps, encode %.1f ms, decode %.1f ms)\n",
							describe(tiles), segments, kbps, result.atlasWidth, result.atlasHeight, result.actualKbps,
							result.encodeMs, result.decodeMs);
				printScores("no rule", result.plain, options.rangeMeters);
				printScores("nearest", result.ruled, options.rangeMeters);
				std::fflush(stdout);
			}
		}
	}

	return 0;
}
