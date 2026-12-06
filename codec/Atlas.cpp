#include "TapVideo.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>

// The loops that touch every pixel are written for the compiler's vectorizer:
// plain integer arithmetic, every array read and written one element after the
// next, no branches, and pointers that are promised not to overlap. To get
// that, a row of RGBA crosses them as one 32-bit value a pixel, copied in or
// out of a row buffer, with red in the low byte.

namespace mikantap
{
namespace
{
static_assert(std::endian::native == std::endian::little, "a pixel is read as a 32-bit value with red in the low byte");

// BT.709 limited range in 16.16 fixed point. Luma spans 16 to 235 and chroma
// 16 to 240. Each row of coefficients sums to the range's scale exactly, so
// white lands on 235 and gray on chroma 128.
constexpr int k_lumaFromRed= 11966;
constexpr int k_lumaFromGreen= 40254;
constexpr int k_lumaFromBlue= 4064;

constexpr int k_cbFromRed= -6596;
constexpr int k_cbFromGreen= -22188;
constexpr int k_cbFromBlue= 28784;

constexpr int k_crFromRed= 28784;
constexpr int k_crFromGreen= -26145;
constexpr int k_crFromBlue= -2639;

// 219 / 255 and its inverse
constexpr int k_alphaToLuma= 56284;
constexpr int k_lumaToRange= 76309;

constexpr int k_redFromCr= 117489;
constexpr int k_greenFromCb= 13975;
constexpr int k_greenFromCr= 34925;
constexpr int k_blueFromCb= 138438;

constexpr int k_half= 1 << 15;

inline int clampToByte(int value)
{
	value= value < 0 ? 0 : value;
	return value > 255 ? 255 : value;
}

// One picture row to one atlas luma row: color on the left, alpha on the
// right. Limited range results cannot leave 16 to 235, so nothing is clamped.
void packLumaRow(const uint32_t* __restrict pixels, uint8_t* __restrict colorLuma, uint8_t* __restrict alphaLuma,
				 int width)
{
	for (int x= 0; x < width; x++)
	{
		const uint32_t pixel= pixels[x];
		const int red= int(pixel & 0xFF);
		const int green= int((pixel >> 8) & 0xFF);
		const int blue= int((pixel >> 16) & 0xFF);
		const int alpha= int(pixel >> 24);

		colorLuma[x]= uint8_t(
			(k_lumaFromRed * red + k_lumaFromGreen * green + k_lumaFromBlue * blue + (16 << 16) + k_half) >> 16);
		alphaLuma[x]= uint8_t((k_alphaToLuma * alpha + (16 << 16) + k_half) >> 16);
	}
}

// Two picture rows to one atlas chroma row. Each chroma sample is the average
// of a 2 by 2 block, so the sums carry two more bits than one pixel does.
// This runs once for every four pixels, and is left as it reads best.
void packChromaRow(const uint8_t* upper, const uint8_t* lower, uint8_t* chroma, int width)
{
	const int pairs= width / 2;

	for (int pair= 0; pair < pairs; pair++)
	{
		const uint8_t* a= upper + pair * 8;
		const uint8_t* b= lower + pair * 8;
		const int red= a[0] + a[4] + b[0] + b[4];
		const int green= a[1] + a[5] + b[1] + b[5];
		const int blue= a[2] + a[6] + b[2] + b[6];

		chroma[pair * 2 + 0]=
			uint8_t((k_cbFromRed * red + k_cbFromGreen * green + k_cbFromBlue * blue + (128 << 18) + (1 << 17)) >> 18);
		chroma[pair * 2 + 1]=
			uint8_t((k_crFromRed * red + k_crFromGreen * green + k_crFromBlue * blue + (128 << 18) + (1 << 17)) >> 18);
	}
}

// One chroma row spread to one value a pixel: a chroma sample colors the two
// pixels above it.
void spreadChromaRow(const uint8_t* chroma, uint8_t* cb, uint8_t* cr, int width)
{
	for (int x= 0; x < width; x+= 2)
	{
		cb[x]= chroma[x];
		cb[x + 1]= chroma[x];
		cr[x]= chroma[x + 1];
		cr[x + 1]= chroma[x + 1];
	}
}

// One atlas row back to one picture row
void unpackRow(const uint8_t* __restrict colorLuma, const uint8_t* __restrict alphaLuma, const uint8_t* __restrict cb,
			   const uint8_t* __restrict cr, uint32_t* __restrict pixels, int width)
{
	for (int x= 0; x < width; x++)
	{
		const int luma= (int(colorLuma[x]) - 16) * k_lumaToRange + k_half;
		const int blueness= int(cb[x]) - 128;
		const int redness= int(cr[x]) - 128;
		const int red= clampToByte((luma + k_redFromCr * redness) >> 16);
		const int green= clampToByte((luma - k_greenFromCb * blueness - k_greenFromCr * redness) >> 16);
		const int blue= clampToByte((luma + k_blueFromCb * blueness) >> 16);
		const int alpha= clampToByte(((int(alphaLuma[x]) - 16) * k_lumaToRange + k_half) >> 16);

		pixels[x]= uint32_t(red) | (uint32_t(green) << 8) | (uint32_t(blue) << 16) | (uint32_t(alpha) << 24);
	}
}
} // namespace

bool packAtlas(const RgbaPictureView& picture, std::vector<uint8_t>& nv12, int& outAtlasWidth, int& outAtlasHeight)
{
	// An odd side loses its last column or row.
	const int width= picture.width & ~1;
	const int height= picture.height & ~1;

	if (picture.pixels == nullptr || width <= 0 || height <= 0 || picture.width > k_maxPictureWidth
		|| picture.strideBytes < picture.width * 4)
	{
		return false;
	}

	const int atlasWidth= width * 2;
	const size_t lumaBytes= size_t(atlasWidth) * size_t(height);

	nv12.resize(lumaBytes + lumaBytes / 2);

	uint8_t* luma= nv12.data();
	uint8_t* chroma= nv12.data() + lumaBytes;
	std::vector<uint32_t> rowPixels(static_cast<size_t>(width));

	for (int y= 0; y < height; y++)
	{
		const uint8_t* row= picture.pixels + ptrdiff_t(y) * picture.strideBytes;
		uint8_t* lumaRow= luma + size_t(y) * atlasWidth;

		std::memcpy(rowPixels.data(), row, size_t(width) * 4);
		packLumaRow(rowPixels.data(), lumaRow, lumaRow + width, width);
	}

	for (int y= 0; y < height; y+= 2)
	{
		const uint8_t* upper= picture.pixels + ptrdiff_t(y) * picture.strideBytes;
		uint8_t* chromaRow= chroma + size_t(y / 2) * atlasWidth;

		packChromaRow(upper, upper + picture.strideBytes, chromaRow, width);

		// The alpha half has no color.
		std::fill(chromaRow + width, chromaRow + atlasWidth, uint8_t(128));
	}

	outAtlasWidth= atlasWidth;
	outAtlasHeight= height;
	return true;
}

bool unpackAtlas(const uint8_t* luma, int lumaStrideBytes, const uint8_t* chroma, int chromaStrideBytes, int atlasWidth,
				 int atlasHeight, RgbaPicture& outPicture)
{
	// An atlas is two even widths side by side and an even number of rows.
	if (luma == nullptr || chroma == nullptr || atlasWidth <= 0 || atlasHeight <= 0 || atlasWidth % 4 != 0
		|| atlasHeight % 2 != 0 || atlasWidth / 2 > k_maxPictureWidth || lumaStrideBytes < atlasWidth
		|| chromaStrideBytes < atlasWidth)
	{
		return false;
	}

	const int width= atlasWidth / 2;

	outPicture.width= width;
	outPicture.height= atlasHeight;
	outPicture.pixels.resize(size_t(width) * size_t(atlasHeight) * 4);

	std::vector<uint8_t> cbRow(static_cast<size_t>(width));
	std::vector<uint8_t> crRow(static_cast<size_t>(width));
	std::vector<uint32_t> rowPixels(static_cast<size_t>(width));

	for (int y= 0; y < atlasHeight; y++)
	{
		const uint8_t* lumaRow= luma + ptrdiff_t(y) * lumaStrideBytes;

		// Two rows of the picture share one row of chroma.
		if (y % 2 == 0)
		{
			spreadChromaRow(chroma + ptrdiff_t(y / 2) * chromaStrideBytes, cbRow.data(), crRow.data(), width);
		}

		unpackRow(lumaRow, lumaRow + width, cbRow.data(), crRow.data(), rowPixels.data(), width);
		std::memcpy(outPicture.pixels.data() + size_t(y) * width * 4, rowPixels.data(), size_t(width) * 4);
	}

	return true;
}
} // namespace mikantap
