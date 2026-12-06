#include "Check.h"
#include "RgbaTestPicture.h"

#include <cstdint>
#include <cstring>
#include <vector>

using namespace mikantap;

namespace
{
const uint8_t* pixelAt(const std::vector<uint8_t>& pixels, int width, int x, int y)
{
	return pixels.data() + (size_t(y) * size_t(width) + size_t(x)) * 4;
}

// The frame index written into a picture's blocks is the one read back.
void testFrameIndexRoundTrip()
{
	std::printf("frame index round trip\n");

	const int width= 1280;
	const int height= 720;
	std::vector<uint8_t> pixels;

	for (const uint32_t frameIndex : {0u, 1u, 2u, 179u, 0x5555u, 0xAAAAu, 0x8000u, 0xFFFFu, 0x10000u, 0x12345u})
	{
		generateRgbaTestPicture(frameIndex, width, height, pixels);
		CHECK(pixels.size() == size_t(width) * size_t(height) * 4);
		CHECK(readRgbaTestPictureFrameIndex(pixels.data(), width, height, width * 4) == int(frameIndex & 0xFFFFu));
	}

	// Rows further apart than the picture is wide read the same.
	const int paddedStride= width * 4 + 64;
	std::vector<uint8_t> padded(size_t(paddedStride) * size_t(height), uint8_t(0x80));

	generateRgbaTestPicture(0x1234u, width, height, pixels);

	for (int y= 0; y < height; y++)
	{
		std::memcpy(padded.data() + size_t(y) * paddedStride, pixels.data() + size_t(y) * width * 4, size_t(width) * 4);
	}

	CHECK(readRgbaTestPictureFrameIndex(padded.data(), width, height, paddedStride) == 0x1234);

	// A picture with gray where a block should be has no frame index.
	std::memset(pixels.data(), 0x80, size_t(width) * 4 * k_testPictureBlockSize);
	CHECK(readRgbaTestPictureFrameIndex(pixels.data(), width, height, width * 4) == -1);

	// Nor has one too small to hold the blocks.
	generateRgbaTestPicture(5, 256, 256, pixels);
	CHECK(readRgbaTestPictureFrameIndex(pixels.data(), 256, 256, 256 * 4) == -1);
}

// Each part of the picture has the alpha and the color its layout says.
void testParts()
{
	std::printf("parts\n");

	const int width= 1280;
	const int height= 720;
	std::vector<uint8_t> pixels;
	std::vector<uint8_t> again;

	for (const uint32_t frameIndex : {0u, 37u, 240u, 1000u})
	{
		const RgbaTestPictureLayout layout= getRgbaTestPictureLayout(frameIndex, width, height);

		generateRgbaTestPicture(frameIndex, width, height, pixels);
		generateRgbaTestPicture(frameIndex, width, height, again);
		CHECK(pixels == again);

		CHECK(layout.rectangle.left >= 0 && layout.rectangle.right <= width);
		CHECK(layout.rectangle.top >= layout.blocks.bottom && layout.rectangle.bottom <= layout.band.top);

		const uint8_t* inRectangle= pixelAt(pixels, width, layout.rectangle.left + 8, layout.rectangle.top + 8);
		CHECK(inRectangle[3] == 255);
		CHECK(std::memcmp(inRectangle, layout.rectangleColor, 3) == 0);

		const uint8_t* inBand= pixelAt(pixels, width, width / 2, (layout.band.top + layout.band.bottom) / 2);
		CHECK(inBand[3] == k_testPictureBandAlpha);
		CHECK(std::memcmp(inBand, layout.bandColor, 3) == 0);

		const uint8_t* inBlocks= pixelAt(pixels, width, 4, 4);
		CHECK(inBlocks[3] == 255);

		// Between the blocks and the rectangle, and at the bottom, nothing.
		const uint8_t nothing[4]= {0, 0, 0, 0};
		CHECK(std::memcmp(pixelAt(pixels, width, width / 2, layout.blocks.bottom + 8), nothing, 4) == 0);
		CHECK(std::memcmp(pixelAt(pixels, width, width / 2, height - 1), nothing, 4) == 0);
	}

	// The rectangle moves.
	CHECK(getRgbaTestPictureLayout(0, width, height).rectangle.left
		  != getRgbaTestPictureLayout(1, width, height).rectangle.left);
}
} // namespace

int main()
{
	testFrameIndexRoundTrip();
	testParts();
	return finishTests("test_rgba_test_picture");
}
