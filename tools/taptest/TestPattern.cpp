#include "TestPattern.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace
{
constexpr int k_gradientPeriod= 1024;
constexpr int k_blockSize= 16;
constexpr int k_blockChangeFrames= 30;
constexpr int k_grainAmplitude= 12;

// A triangle wave from 48 to 176 over one period, so the gradient has no
// hard edge where it wraps.
uint8_t gradientValue(int position)
{
	const int phase= position & (k_gradientPeriod - 1);
	const int half= k_gradientPeriod / 2;
	const int ramp= phase < half ? phase : k_gradientPeriod - phase;
	return uint8_t(48 + ramp * 128 / half);
}

uint32_t hashBlock(uint32_t x, uint32_t y, uint32_t epoch)
{
	uint32_t value= x * 374761393u + y * 668265263u + epoch * 2246822519u;
	value= (value ^ (value >> 13)) * 1274126177u;
	return value ^ (value >> 16);
}

void fillRect(uint8_t* plane, int stride, int planeWidth, int planeHeight, int x, int y, int width, int height,
			  uint8_t value)
{
	const int x0= std::clamp(x, 0, planeWidth);
	const int x1= std::clamp(x + width, 0, planeWidth);
	const int y0= std::clamp(y, 0, planeHeight);
	const int y1= std::clamp(y + height, 0, planeHeight);

	for (int row= y0; row < y1 && x1 > x0; row++)
	{
		std::memset(plane + size_t(row) * stride + x0, value, size_t(x1 - x0));
	}
}

// A position that bounces between 0 and range as the frames advance.
int bounce(uint32_t frameIndex, int speed, int range)
{
	if (range <= 0)
	{
		return 0;
	}

	const int travelled= int((uint64_t(frameIndex) * uint64_t(speed)) % uint64_t(2 * range));
	return travelled < range ? travelled : 2 * range - travelled;
}
} // namespace

void generateTestPattern(uint32_t frameIndex, int width, int height, bool isAtlas, std::vector<uint8_t>& nv12)
{
	nv12.resize(nv12Bytes(width, height));

	uint8_t* luma= nv12.data();
	uint8_t* chroma= nv12.data() + size_t(width) * size_t(height);

	// The picture proper fills the whole frame, or the left half of an atlas.
	const int pictureWidth= isAtlas ? width / 2 : width;

	// A still gradient, brighter toward the bottom. The background does not
	// move, as the background behind an avatar does not: a background that
	// scrolled would cost an encoder bits on every block of every frame.
	std::vector<uint8_t> gradientRow(static_cast<size_t>(pictureWidth));

	for (int x= 0; x < pictureWidth; x++)
	{
		gradientRow[size_t(x)]= gradientValue(x);
	}

	for (int y= 0; y < height; y++)
	{
		uint8_t* row= luma + size_t(y) * width;
		const uint8_t lift= uint8_t(y * 48 / height);

		for (int x= 0; x < pictureWidth; x++)
		{
			row[x]= uint8_t(gradientRow[size_t(x)] + lift);
		}
	}

	// A patch of blocks that all change twice a second.
	const int patchWidth= (pictureWidth / 4) / k_blockSize * k_blockSize;
	const int patchHeight= (height / 4) / k_blockSize * k_blockSize;
	const int patchX= (pictureWidth - patchWidth) / 2;
	const int patchY= (height - patchHeight) / 2;
	const uint32_t epoch= frameIndex / k_blockChangeFrames;

	for (int by= 0; by < patchHeight / k_blockSize; by++)
	{
		for (int bx= 0; bx < patchWidth / k_blockSize; bx++)
		{
			const uint8_t value= uint8_t(32 + hashBlock(uint32_t(bx), uint32_t(by), epoch) % 192);
			fillRect(luma, width, pictureWidth, height, patchX + bx * k_blockSize, patchY + by * k_blockSize,
					 k_blockSize, k_blockSize, value);
		}
	}

	// Fresh grain over the patch every frame. Grain cannot be predicted from the
	// frame before, so it is what makes the picture cost bits: an encoder keeps
	// it at a high bitrate and smooths it away at a low one, as it would the
	// fine texture of real video.
	for (int y= 0; y < patchHeight; y++)
	{
		uint8_t* row= luma + size_t(patchY + y) * width + patchX;
		uint32_t state= hashBlock(uint32_t(y), frameIndex, 0x9E3779B9u) | 1u;

		for (int x= 0; x < patchWidth; x++)
		{
			state^= state << 13;
			state^= state >> 17;
			state^= state << 5;
			row[x]=
				uint8_t(std::clamp(int(row[x]) + int(state % (2 * k_grainAmplitude + 1)) - k_grainAmplitude, 0, 255));
		}
	}

	// Rectangles crossing the picture at different speeds.
	const int boxWidth= pictureWidth / 8;
	const int boxHeight= height / 6;

	fillRect(luma, width, pictureWidth, height, bounce(frameIndex, 7, pictureWidth - boxWidth),
			 bounce(frameIndex, 4, height - boxHeight), boxWidth, boxHeight, 235);
	fillRect(luma, width, pictureWidth, height, bounce(frameIndex + 200, 11, pictureWidth - boxWidth),
			 bounce(frameIndex + 90, 6, height - boxHeight), boxWidth, boxHeight, 20);
	fillRect(luma, width, pictureWidth, height, bounce(frameIndex + 500, 3, pictureWidth - boxWidth / 2),
			 bounce(frameIndex + 300, 9, height - boxHeight / 2), boxWidth / 2, boxHeight / 2, 128);

	// Chroma: a slow wash of color over the picture.
	for (int y= 0; y < height / 2; y++)
	{
		uint8_t* row= chroma + size_t(y) * width;
		const uint8_t v= uint8_t(96 + (y * 64 / (height / 2)));

		for (int x= 0; x < pictureWidth / 2; x++)
		{
			row[2 * x]= uint8_t(96 + (x & 63));
			row[2 * x + 1]= v;
		}
	}

	if (isAtlas)
	{
		// The matte: black, with one white shape that follows the first rectangle.
		for (int y= 0; y < height; y++)
		{
			std::memset(luma + size_t(y) * width + pictureWidth, 16, size_t(width - pictureWidth));
		}

		for (int y= 0; y < height / 2; y++)
		{
			std::memset(chroma + size_t(y) * width + pictureWidth, 128, size_t(width - pictureWidth));
		}

		const int matteWidth= pictureWidth / 3;
		const int matteHeight= height * 2 / 3;

		fillRect(luma, width, width, height, pictureWidth + bounce(frameIndex, 5, pictureWidth - matteWidth),
				 bounce(frameIndex, 2, height - matteHeight), matteWidth, matteHeight, 235);
	}
}

double lumaPsnr(const uint8_t* expected, int expectedStride, const uint8_t* actual, int actualStride, int width,
				int height)
{
	uint64_t squaredError= 0;

	for (int y= 0; y < height; y++)
	{
		const uint8_t* a= expected + size_t(y) * expectedStride;
		const uint8_t* b= actual + size_t(y) * actualStride;
		uint32_t rowError= 0;

		for (int x= 0; x < width; x++)
		{
			const int difference= int(a[x]) - int(b[x]);
			rowError+= uint32_t(difference * difference);
		}

		squaredError+= rowError;
	}

	if (squaredError == 0)
	{
		return 99.0;
	}

	const double meanSquaredError= double(squaredError) / (double(width) * double(height));
	return 10.0 * std::log10(255.0 * 255.0 / meanSquaredError);
}
