#include "DepthCodec.h"

#include <algorithm>
#include <cmath>

float depthFromTiles(float coarse, float fine, int segments)
{
	const int coarseRun= std::min(segments - 1, int(coarse * float(segments)));
	float best= coarse;
	float bestDistance= 2.f;

	for (int run= std::max(0, coarseRun - 1); run <= std::min(segments - 1, coarseRun + 1); run++)
	{
		const float along= (run & 1) == 0 ? fine : 1.f - fine;
		const float candidate= (float(run) + along) / float(segments);
		const float distance= std::fabs(candidate - coarse);

		if (distance < bestDistance)
		{
			bestDistance= distance;
			best= candidate;
		}
	}

	return best;
}

void downsampleDepth(const std::vector<float>& depth, int width, int height, DownsampleRule rule,
					 std::vector<float>& outDepth)
{
	const int halfWidth= width / 2;
	const int halfHeight= height / 2;

	outDepth.resize(size_t(halfWidth) * size_t(halfHeight));

	for (int y= 0; y < halfHeight; y++)
	{
		const float* top= depth.data() + size_t(y) * 2 * size_t(width);
		const float* bottom= top + width;
		float* out= outDepth.data() + size_t(y) * size_t(halfWidth);

		for (int x= 0; x < halfWidth; x++)
		{
			out[x]= rule == DownsampleRule::point
						? top[x * 2]
						: std::min(std::min(top[x * 2], top[x * 2 + 1]), std::min(bottom[x * 2], bottom[x * 2 + 1]));
		}
	}
}

void applyNearestAtEdges(const std::vector<float>& coarse, int width, int height, float jump, std::vector<float>& depth)
{
	const std::vector<float> rebuilt= depth;

	for (int y= 0; y < height; y++)
	{
		for (int x= 0; x < width; x++)
		{
			float lowest= 1.f;
			float highest= 0.f;
			float nearest= 1.f;

			for (int dy= -1; dy <= 1; dy++)
			{
				const int row= std::clamp(y + dy, 0, height - 1);

				for (int dx= -1; dx <= 1; dx++)
				{
					const size_t at= size_t(row) * size_t(width) + size_t(std::clamp(x + dx, 0, width - 1));

					lowest= std::min(lowest, coarse[at]);
					highest= std::max(highest, coarse[at]);
					nearest= std::min(nearest, rebuilt[at]);
				}
			}

			if (highest - lowest > jump)
			{
				depth[size_t(y) * size_t(width) + size_t(x)]= nearest;
			}
		}
	}
}
