#pragma once

#include <cstdint>
#include <vector>

// A moving RGBA test picture, fully determined by the frame index, so whoever
// receives one can tell which frame it is and what every pixel should be.
//
// The first row is the top row. The picture has:
// - a row of 16 opaque blocks in the top-left corner, each black or white,
//   that spell the low 16 bits of the frame index, highest bit on the left
// - an opaque rectangle of one color that moves from side to side
// - a band across the picture that is half transparent, with alpha 128
// - everything else fully transparent, with zero color

namespace mikantap
{
constexpr int k_testPictureBlockCount= 16;
constexpr int k_testPictureBlockSize= 32;
constexpr uint8_t k_testPictureBandAlpha= 128;

// A rectangle of pixels: left and top are inside, right and bottom are not
struct TestPictureArea
{
	int left= 0;
	int top= 0;
	int right= 0;
	int bottom= 0;
};

// Where the parts of one frame's picture are, and their colors
struct RgbaTestPictureLayout
{
	// Empty when the picture is too small to hold the blocks
	TestPictureArea blocks;
	TestPictureArea rectangle;
	TestPictureArea band;
	uint8_t rectangleColor[3]= {};
	uint8_t bandColor[3]= {};
};

RgbaTestPictureLayout getRgbaTestPictureLayout(uint32_t frameIndex, int width, int height);

// Fills pixels with the picture for a frame, rows packed with no padding.
void generateRgbaTestPicture(uint32_t frameIndex, int width, int height, std::vector<uint8_t>& pixels);

// Reads the blocks back out of a picture, which may have been through a video
// codec or be a screenshot of a composite. Only color is read, so the picture's
// alpha need not have survived. Returns the low 16 bits of the frame index, or
// -1 when the picture is too small to hold the blocks or a block is neither
// black nor white.
int readRgbaTestPictureFrameIndex(const uint8_t* pixels, int width, int height, int strideBytes);
} // namespace mikantap
