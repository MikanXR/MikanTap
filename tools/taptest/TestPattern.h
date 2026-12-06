#pragma once

#include <cstdint>
#include <vector>

// A moving test picture in NV12, fully determined by the frame index, so the
// receiving end can rebuild any frame and compare it with what it decoded.
//
// The picture has a still gradient background, moving rectangles, and a patch of
// blocks that change twice a second under fresh grain every frame. With isAtlas
// the right half is a matte instead: a white shape moving on black, as a Spout
// mode color-and-alpha frame would have.

// The NV12 size for a picture: a full luma plane, then half as much chroma.
inline size_t nv12Bytes(int width, int height) { return size_t(width) * size_t(height) * 3 / 2; }

void generateTestPattern(uint32_t frameIndex, int width, int height, bool isAtlas, std::vector<uint8_t>& nv12);

// Whether a decoded picture is visibly wrong, given its score and the score an
// undamaged picture gets in the same run. A picture decoded from a damaged
// reference scores in the low twenties or below, far under any quality an
// encoder chooses, so the line sits well clear of an encoder's ordinary dips.
inline bool isPictureWrong(double psnr, double usualPsnr)
{
	const double line= usualPsnr - 10.0 < 32.0 ? usualPsnr - 10.0 : 32.0;
	return psnr < line;
}

// Peak signal-to-noise ratio between two luma planes, in decibels. Identical
// planes score 99.
double lumaPsnr(const uint8_t* expected, int expectedStride, const uint8_t* actual, int actualStride, int width,
				int height);
