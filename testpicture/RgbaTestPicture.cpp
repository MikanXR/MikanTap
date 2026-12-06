#include "RgbaTestPicture.h"

#include <algorithm>
#include <cstddef>

namespace mikantap
{
namespace
{
// Pixels the rectangle moves each frame
constexpr int k_rectangleStep= 4;

// A block is read from its middle, clear of whatever a codec or a scaler did
// to its edges.
constexpr int k_blockReadMargin= 10;
// Mean brightness below the first is black and above the second is white
constexpr int k_blackBelow= 64;
constexpr int k_whiteAbove= 192;

void fillArea(std::vector<uint8_t>& pixels, int width, const TestPictureArea& area, uint8_t red, uint8_t green,
			  uint8_t blue, uint8_t alpha)
{
	for (int y= area.top; y < area.bottom; y++)
	{
		uint8_t* row= pixels.data() + (size_t(y) * size_t(width) + size_t(area.left)) * 4;

		for (int x= area.left; x < area.right; x++)
		{
			row[0]= red;
			row[1]= green;
			row[2]= blue;
			row[3]= alpha;
			row+= 4;
		}
	}
}
} // namespace

RgbaTestPictureLayout getRgbaTestPictureLayout(uint32_t frameIndex, int width, int height)
{
	RgbaTestPictureLayout layout;

	if (width >= k_testPictureBlockCount * k_testPictureBlockSize && height >= k_testPictureBlockSize)
	{
		layout.blocks= TestPictureArea{0, 0, k_testPictureBlockCount * k_testPictureBlockSize, k_testPictureBlockSize};
	}

	// The rectangle is a quarter of the picture each way and sits in the
	// second quarter down, below the blocks and above the band. It crosses
	// the picture and comes back.
	const int rectangleWidth= width / 4;
	const int travel= std::max(1, width - rectangleWidth);
	const int position= int((uint64_t(frameIndex) * k_rectangleStep) % uint64_t(travel * 2));
	const int left= position < travel ? position : travel * 2 - position;

	layout.rectangle= TestPictureArea{left, height / 4, left + rectangleWidth, height / 2};
	layout.rectangleColor[0]= 220;
	layout.rectangleColor[1]= 60;
	layout.rectangleColor[2]= 40;

	layout.band= TestPictureArea{0, height * 5 / 8, width, height * 7 / 8};
	layout.bandColor[0]= 40;
	layout.bandColor[1]= 200;
	layout.bandColor[2]= 120;
	return layout;
}

void generateRgbaTestPicture(uint32_t frameIndex, int width, int height, std::vector<uint8_t>& pixels)
{
	const RgbaTestPictureLayout layout= getRgbaTestPictureLayout(frameIndex, width, height);

	pixels.assign(size_t(width) * size_t(height) * 4, uint8_t(0));

	fillArea(pixels, width, layout.rectangle, layout.rectangleColor[0], layout.rectangleColor[1],
			 layout.rectangleColor[2], 255);
	fillArea(pixels, width, layout.band, layout.bandColor[0], layout.bandColor[1], layout.bandColor[2],
			 k_testPictureBandAlpha);

	if (layout.blocks.right > layout.blocks.left)
	{
		for (int block= 0; block < k_testPictureBlockCount; block++)
		{
			const bool isSet= ((frameIndex >> (k_testPictureBlockCount - 1 - block)) & 1u) != 0;
			const uint8_t shade= isSet ? 255 : 0;
			const TestPictureArea area{block * k_testPictureBlockSize, 0, (block + 1) * k_testPictureBlockSize,
									   k_testPictureBlockSize};

			fillArea(pixels, width, area, shade, shade, shade, 255);
		}
	}
}

int readRgbaTestPictureFrameIndex(const uint8_t* pixels, int width, int height, int strideBytes)
{
	if (pixels == nullptr || width < k_testPictureBlockCount * k_testPictureBlockSize
		|| height < k_testPictureBlockSize)
	{
		return -1;
	}

	int frameIndex= 0;

	for (int block= 0; block < k_testPictureBlockCount; block++)
	{
		int sum= 0;
		int count= 0;

		for (int y= k_blockReadMargin; y < k_testPictureBlockSize - k_blockReadMargin; y++)
		{
			const uint8_t* row= pixels + ptrdiff_t(y) * strideBytes;

			for (int x= k_blockReadMargin; x < k_testPictureBlockSize - k_blockReadMargin; x++)
			{
				const uint8_t* pixel= row + size_t(block * k_testPictureBlockSize + x) * 4;

				sum+= pixel[0] + pixel[1] + pixel[2];
				count+= 3;
			}
		}

		const int mean= sum / count;

		if (mean > k_blackBelow && mean < k_whiteAbove)
		{
			return -1;
		}

		frameIndex= (frameIndex << 1) | (mean >= k_whiteAbove ? 1 : 0);
	}

	return frameIndex;
}
} // namespace mikantap
