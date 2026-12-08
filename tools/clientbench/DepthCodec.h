#pragma once

#include <cstdint>
#include <vector>

// Candidate ways to carry a client's depth through an 8-bit luma plane, for
// measuring. Depth here is always the client's normalized value: 0 at the
// camera's near plane, 1 at its far plane.

// The client packs normalized depth across the four bytes of an RGBA8 pixel
inline float unpackClientDepth(const uint8_t* rgba)
{
	return float(rgba[0]) / 255.f + float(rgba[1]) / (255.f * 255.f) + float(rgba[2]) / (255.f * 65025.f)
		   + float(rgba[3]) / (255.f * 16581375.f);
}

// Data tiles keep to the limited range, as the alpha tile does, so an encoder
// that clips to it changes nothing
constexpr int k_lumaFloor= 16;
constexpr int k_lumaSpan= 219;

inline uint8_t toLuma(float unit)
{
	const float clamped= unit < 0.f ? 0.f : (unit > 1.f ? 1.f : unit);
	return uint8_t(float(k_lumaFloor) + clamped * float(k_lumaSpan) + 0.5f);
}

inline float fromLuma(uint8_t luma)
{
	const float unit= (float(luma) - float(k_lumaFloor)) / float(k_lumaSpan);
	return unit < 0.f ? 0.f : (unit > 1.f ? 1.f : unit);
}

// The fine tile: depth as a triangle wave of `segments` rising and falling
// runs over the range. A wave has no jump for the codec to smear, and a
// reading that lands in the wrong run is wrong by no more than twice the
// coarse error that put it there.
inline float fineOf(float depth, int segments)
{
	const float phase= depth * float(segments);
	const int run= int(phase);
	const float along= phase - float(run);
	return (run & 1) == 0 ? along : 1.f - along;
}

// Depth from a coarse and a fine reading: the point on the wave that reads
// `fine` and lies nearest the coarse value
float depthFromTiles(float coarse, float fine, int segments);

enum class DownsampleRule
{
	// The top left sample of each 2x2 block
	point,
	// The nearest of each 2x2 block, so a thin near object keeps its depth
	nearest,
};

// width by height depth to (width / 2) by (height / 2)
void downsampleDepth(const std::vector<float>& depth, int width, int height, DownsampleRule rule,
					 std::vector<float>& outDepth);

// Where the 3x3 neighborhood of the coarse reading spans more than
// `jump`, the codec has smeared two surfaces together and the rebuilt value
// belongs to neither. Those pixels take the nearest value of the neighborhood.
void applyNearestAtEdges(const std::vector<float>& coarse, int width, int height, float jump,
						 std::vector<float>& depth);
