#include "TapVideo.h"

#include "GpuAtlas.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <future>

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
// A W by H picture's color and alpha into the top of an atlas whose luma rows
// are atlasWidth wide: color in the left W columns, alpha in the next W.
void packColorAndAlpha(const RgbaPictureView& picture, int width, int height, uint8_t* luma, uint8_t* chroma,
					   int atlasWidth)
{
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
}

// The top of a decoded atlas back into a width by height picture
void unpackColorAndAlpha(const uint8_t* luma, int lumaStrideBytes, const uint8_t* chroma, int chromaStrideBytes,
						 int width, int height, RgbaPicture& outPicture)
{
	outPicture.width= width;
	outPicture.height= height;
	outPicture.pixels.resize(size_t(width) * size_t(height) * 4);

	std::vector<uint8_t> cbRow(static_cast<size_t>(width));
	std::vector<uint8_t> crRow(static_cast<size_t>(width));
	std::vector<uint32_t> rowPixels(static_cast<size_t>(width));

	for (int y= 0; y < height; y++)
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
}

// -- The client atlas's data tiles ----

// The fine tile's wave has this many rising and falling runs over the range
constexpr int k_fineRuns= 16;
// 255 to the fourth power: a packed depth holds four digits in base 255
constexpr double k_depthDigitScale= 4228250625.0;
// A depth at or past this holds no surface
constexpr float k_noSurface= 0.999f;
// How many tile samples past the drawn ones take their depth
constexpr int k_fillReach= 12;

inline uint8_t unitToLuma(float unit)
{
	const float clamped= unit < 0.f ? 0.f : (unit > 1.f ? 1.f : unit);
	return uint8_t(16.f + clamped * 219.f + 0.5f);
}

inline float lumaToUnit(uint8_t luma)
{
	const float unit= (float(luma) - 16.f) / 219.f;
	return unit < 0.f ? 0.f : (unit > 1.f ? 1.f : unit);
}

inline float fineOf(float depth)
{
	const float phase= depth * float(k_fineRuns);
	const int run= int(phase);
	const float along= phase - float(run);
	return (run & 1) == 0 ? along : 1.f - along;
}

// The point on the wave that reads `fine` and lies nearest the coarse value
float depthFromTiles(float coarse, float fine)
{
	const int coarseRun= std::min(k_fineRuns - 1, int(coarse * float(k_fineRuns)));
	float best= coarse;
	float bestDistance= 2.f;

	for (int run= std::max(0, coarseRun - 1); run <= std::min(k_fineRuns - 1, coarseRun + 1); run++)
	{
		const float along= (run & 1) == 0 ? fine : 1.f - fine;
		const float candidate= (float(run) + along) / float(k_fineRuns);
		const float distance= candidate > coarse ? candidate - coarse : coarse - candidate;

		if (distance < bestDistance)
		{
			bestDistance= distance;
			best= candidate;
		}
	}

	return best;
}

// The packed depth for every pair of coarse and fine luma, worked out once
const std::vector<uint32_t>& depthOfLumaTable()
{
	static const std::vector<uint32_t> table= []
	{
		std::vector<uint32_t> packed(size_t(256) * 256);

		for (int coarse= 0; coarse < 256; coarse++)
		{
			for (int fine= 0; fine < 256; fine++)
			{
				uint8_t rgba[4];

				packClientDepth(depthFromTiles(lumaToUnit(uint8_t(coarse)), lumaToUnit(uint8_t(fine))), rgba);
				std::memcpy(&packed[size_t(coarse) * 256 + size_t(fine)], rgba, 4);
			}
		}

		return packed;
	}();

	return table;
}

// A packed depth's bytes as one number that orders as the depth does
inline uint32_t depthKey(const uint8_t* rgba)
{
	uint32_t pixel;

	std::memcpy(&pixel, rgba, 4);
	return (pixel << 24) | ((pixel & 0xFF00u) << 8) | ((pixel >> 8) & 0xFF00u) | (pixel >> 24);
}

// The nearest depth of a 2 by 2 block, over all four pixels and over those
// whose color has any alpha
inline void scanBlock(const uint8_t* upperDepth, const uint8_t* lowerDepth, const uint8_t* upperColor,
					  const uint8_t* lowerColor, uint32_t& outNearestAny, uint32_t& outNearestDrawn)
{
	const uint32_t keys[4]= {depthKey(upperDepth), depthKey(upperDepth + 4), depthKey(lowerDepth),
							 depthKey(lowerDepth + 4)};
	const uint8_t alphas[4]= {upperColor[3], upperColor[7], lowerColor[3], lowerColor[7]};
	uint32_t nearestAny= 0xFFFFFFFFu;
	uint32_t nearestDrawn= 0xFFFFFFFFu;

	for (int index= 0; index < 4; index++)
	{
		nearestAny= std::min(nearestAny, keys[index]);
		nearestDrawn= std::min(nearestDrawn, alphas[index] > 0 ? keys[index] : 0xFFFFFFFFu);
	}

	outNearestAny= nearestAny;
	outNearestDrawn= nearestDrawn;
}

inline float depthOfKey(uint32_t key)
{
	const uint8_t rgba[4]= {uint8_t(key >> 24), uint8_t(key >> 16), uint8_t(key >> 8), uint8_t(key)};
	return unpackClientDepth(rgba);
}

// The client's depth as a tileWidth by tileHeight tile. Each sample is the
// nearest pixel of its block that the client drew color on. A sample with no
// drawn pixel keeps the block's own nearest depth, unless drawn samples lie
// within k_fillReach of it: then it takes their depth, so the codec meets no
// step at the edge of what was drawn, where a step would smear into it.
void buildDepthTile(const RgbaPictureView& depth, const RgbaPictureView& color, int tileWidth, int tileHeight,
					std::vector<float>& tile)
{
	tile.assign(size_t(tileWidth) * size_t(tileHeight), 1.f);

	if (depth.pixels == nullptr || depth.width <= 0 || depth.height <= 0)
	{
		return;
	}

	std::vector<uint8_t> isFilled(tile.size(), 0);
	int left= tileWidth;
	int top= tileHeight;
	int right= -1;
	int bottom= -1;

	// Where each tile column's block begins in the depth buffer, and where
	// each depth column's alpha is in the color picture
	std::vector<int> firstColumns(size_t(tileWidth) + 1);
	std::vector<size_t> alphaOffsets(static_cast<size_t>(depth.width));

	for (int x= 0; x <= tileWidth; x++)
	{
		firstColumns[size_t(x)]= x * depth.width / tileWidth;
	}

	for (int column= 0; column < depth.width; column++)
	{
		alphaOffsets[size_t(column)]= size_t(column * color.width / depth.width) * 4 + 3;
	}

	// The usual case: depth is color's size, and a tile sample is a 2 by 2 block
	const bool isHalfOfBoth= depth.width == tileWidth * 2 && depth.height == tileHeight * 2
							 && color.width == depth.width && color.height == depth.height;

	for (int y= 0; y < tileHeight; y++)
	{
		const int firstRow= y * depth.height / tileHeight;
		const int endRow= std::max(firstRow + 1, (y + 1) * depth.height / tileHeight);

		for (int x= 0; x < tileWidth; x++)
		{
			const int firstColumn= firstColumns[size_t(x)];
			const int endColumn= std::max(firstColumn + 1, firstColumns[size_t(x) + 1]);
			uint32_t nearestDrawn= 0xFFFFFFFFu;
			uint32_t nearestAny= 0xFFFFFFFFu;

			if (isHalfOfBoth)
			{
				const uint8_t* upperDepth= depth.pixels + ptrdiff_t(y) * 2 * depth.strideBytes + size_t(x) * 8;
				const uint8_t* upperColor= color.pixels + ptrdiff_t(y) * 2 * color.strideBytes + size_t(x) * 8;

				scanBlock(upperDepth, upperDepth + depth.strideBytes, upperColor, upperColor + color.strideBytes,
						  nearestAny, nearestDrawn);
			}

			for (int row= firstRow; row < endRow && !isHalfOfBoth; row++)
			{
				const uint8_t* depthRow= depth.pixels + ptrdiff_t(row) * depth.strideBytes;
				const uint8_t* colorRow=
					color.pixels + ptrdiff_t(row * color.height / depth.height) * color.strideBytes;

				for (int column= firstColumn; column < endColumn; column++)
				{
					const uint32_t key= depthKey(depthRow + size_t(column) * 4);

					nearestAny= std::min(nearestAny, key);
					nearestDrawn=
						std::min(nearestDrawn, colorRow[alphaOffsets[size_t(column)]] > 0 ? key : 0xFFFFFFFFu);
				}
			}

			const size_t sample= size_t(y) * size_t(tileWidth) + size_t(x);
			const float drawnDepth= nearestDrawn == 0xFFFFFFFFu ? 1.f : depthOfKey(nearestDrawn);

			if (drawnDepth < k_noSurface)
			{
				tile[sample]= drawnDepth;
				isFilled[sample]= 1;
				left= std::min(left, x);
				right= std::max(right, x);
				top= std::min(top, y);
				bottom= std::max(bottom, y);
			}
			else
			{
				tile[sample]= std::min(1.f, depthOfKey(nearestAny));
			}
		}
	}

	if (right < 0)
	{
		return;
	}

	// Each pass fills the samples that touch a filled one, from the state the
	// pass began with. Only the box around what is filled so far can change.
	std::vector<size_t> reached;
	std::vector<float> reachedDepth;

	for (int pass= 0; pass < k_fillReach; pass++)
	{
		left= std::max(0, left - 1);
		top= std::max(0, top - 1);
		right= std::min(tileWidth - 1, right + 1);
		bottom= std::min(tileHeight - 1, bottom + 1);
		reached.clear();
		reachedDepth.clear();

		for (int y= top; y <= bottom; y++)
		{
			for (int x= left; x <= right; x++)
			{
				const size_t sample= size_t(y) * size_t(tileWidth) + size_t(x);

				if (isFilled[sample] != 0)
				{
					continue;
				}

				float sum= 0.f;
				int count= 0;

				if (x > 0 && isFilled[sample - 1] != 0)
				{
					sum+= tile[sample - 1];
					count++;
				}

				if (x + 1 < tileWidth && isFilled[sample + 1] != 0)
				{
					sum+= tile[sample + 1];
					count++;
				}

				if (y > 0 && isFilled[sample - size_t(tileWidth)] != 0)
				{
					sum+= tile[sample - size_t(tileWidth)];
					count++;
				}

				if (y + 1 < tileHeight && isFilled[sample + size_t(tileWidth)] != 0)
				{
					sum+= tile[sample + size_t(tileWidth)];
					count++;
				}

				if (count > 0)
				{
					reached.push_back(sample);
					reachedDepth.push_back(sum / float(count));
				}
			}
		}

		for (size_t index= 0; index < reached.size(); index++)
		{
			tile[reached[index]]= reachedDepth[index];
			isFilled[reached[index]]= 1;
		}
	}
}

bool isUsable(const RgbaPictureView& picture)
{
	return picture.pixels != nullptr && picture.width > 0 && picture.height > 0
		   && picture.strideBytes >= picture.width * 4;
}
// The strip under a client atlas's picture: coarse depth, fine depth, shadow
// and one unused tile, into rows of atlasWidth luma starting at strip
void packClientStrip(const ClientPictureView& picture, uint8_t* strip, int atlasWidth, int tileWidth, int tileHeight)
{
	std::vector<float> depthTile;

	buildDepthTile(picture.depth, picture.color, tileWidth, tileHeight, depthTile);

	for (int y= 0; y < tileHeight; y++)
	{
		uint8_t* row= strip + size_t(y) * size_t(atlasWidth);
		const float* depthRow= depthTile.data() + size_t(y) * size_t(tileWidth);

		for (int x= 0; x < tileWidth; x++)
		{
			row[x]= unitToLuma(depthRow[x]);
			row[tileWidth + x]= unitToLuma(fineOf(depthRow[x]));
		}

		uint8_t* shadowRow= row + size_t(tileWidth) * 2;

		if (picture.shadow.pixels != nullptr)
		{
			const uint8_t* source=
				picture.shadow.pixels + ptrdiff_t(y * picture.shadow.height / tileHeight) * picture.shadow.strideBytes;

			// A shadow is carried by its red channel, as a brightness. The
			// step from one sample to the next is in 16.16 fixed point.
			const uint32_t step= uint32_t((uint64_t(picture.shadow.width) << 16) / uint64_t(tileWidth));

			for (int x= 0; x < tileWidth; x++)
			{
				shadowRow[x]= uint8_t(
					(k_alphaToLuma * int(source[size_t((uint32_t(x) * step) >> 16) * 4]) + (16 << 16) + k_half) >> 16);
			}
		}
		else
		{
			std::fill(shadowRow, shadowRow + tileWidth, uint8_t(235));
		}

		// The last quarter of the strip is unused.
		std::fill(shadowRow + tileWidth, shadowRow + size_t(tileWidth) * 2, uint8_t(16));
	}
}
} // namespace

const char* getStreamFormat(StreamLayout layout)
{
	return layout == StreamLayout::client ? k_clientAtlasStreamFormat : k_atlasStreamFormat;
}

void packClientDepth(float depth, uint8_t* outRgba)
{
	// The client API's packing comes to the depth's first four digits in base
	// 255, the most significant in red.
	const double clamped= depth < 0.f ? 0.0 : (depth > 0.999999f ? 0.999999 : double(depth));
	uint32_t digits= uint32_t(clamped * k_depthDigitScale);

	outRgba[3]= uint8_t(digits % 255);
	digits/= 255;
	outRgba[2]= uint8_t(digits % 255);
	digits/= 255;
	outRgba[1]= uint8_t(digits % 255);
	outRgba[0]= uint8_t(digits / 255);
}

float unpackClientDepth(const uint8_t* rgba)
{
	const uint32_t digits=
		((uint32_t(rgba[0]) * 255 + uint32_t(rgba[1])) * 255 + uint32_t(rgba[2])) * 255 + uint32_t(rgba[3]);

	return float(double(digits) * (1.0 / k_depthDigitScale));
}

bool packAtlas(const RgbaPictureView& picture, std::vector<uint8_t>& nv12, int& outAtlasWidth, int& outAtlasHeight)
{
	// An odd side loses its last column or row.
	const int width= picture.width & ~1;
	const int height= picture.height & ~1;

	if (!isUsable(picture) || width <= 0 || height <= 0 || picture.width > k_maxPictureWidth)
	{
		return false;
	}

	const int atlasWidth= width * 2;
	const size_t lumaBytes= size_t(atlasWidth) * size_t(height);

	nv12.resize(lumaBytes + lumaBytes / 2);
	packColorAndAlpha(picture, width, height, nv12.data(), nv12.data() + lumaBytes, atlasWidth);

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

	unpackColorAndAlpha(luma, lumaStrideBytes, chroma, chromaStrideBytes, atlasWidth / 2, atlasHeight, outPicture);
	return true;
}

bool packClientAtlas(const ClientPictureView& picture, std::vector<uint8_t>& nv12, int& outAtlasWidth,
					 int& outAtlasHeight)
{
	// The tiles are half the picture's size and must themselves be even.
	const int width= picture.color.width & ~3;
	const int height= picture.color.height & ~3;

	if (!isUsable(picture.color) || width <= 0 || height <= 0 || picture.color.width > k_maxPictureWidth
		|| (picture.depth.pixels != nullptr && !isUsable(picture.depth))
		|| (picture.shadow.pixels != nullptr && !isUsable(picture.shadow)))
	{
		return false;
	}

	const int atlasWidth= width * 2;
	const int tileWidth= width / 2;
	const int tileHeight= height / 2;
	const int atlasHeight= height + tileHeight;
	const size_t lumaBytes= size_t(atlasWidth) * size_t(atlasHeight);

	nv12.resize(lumaBytes + lumaBytes / 2);

	uint8_t* luma= nv12.data();
	uint8_t* chroma= nv12.data() + lumaBytes;

	// The strip is built on another thread while this one packs the picture
	// above it. The two write rows of the atlas that do not overlap.
	std::future<void> strip= std::async(
		std::launch::async, [&]
		{ packClientStrip(picture, luma + size_t(height) * size_t(atlasWidth), atlasWidth, tileWidth, tileHeight); });

	packColorAndAlpha(picture.color, width, height, luma, chroma, atlasWidth);

	// The strip carries numbers, not color.
	std::fill(chroma + size_t(atlasWidth) * size_t(height / 2), chroma + lumaBytes / 2, uint8_t(128));
	strip.get();

	outAtlasWidth= atlasWidth;
	outAtlasHeight= atlasHeight;
	return true;
}

bool unpackClientAtlas(const uint8_t* luma, int lumaStrideBytes, const uint8_t* chroma, int chromaStrideBytes,
					   int atlasWidth, int atlasHeight, ClientPicture& outPicture)
{
	// Four even tile widths across, and a picture's height and half again down.
	if (luma == nullptr || chroma == nullptr || atlasWidth <= 0 || atlasHeight <= 0 || atlasWidth % 8 != 0
		|| atlasHeight % 6 != 0 || atlasWidth / 2 > k_maxPictureWidth || lumaStrideBytes < atlasWidth
		|| chromaStrideBytes < atlasWidth)
	{
		return false;
	}

	const int width= atlasWidth / 2;
	const int height= atlasHeight / 3 * 2;
	const int tileWidth= width / 2;
	const int tileHeight= height / 2;

	unpackColorAndAlpha(luma, lumaStrideBytes, chroma, chromaStrideBytes, width, height, outPicture.color);

	outPicture.depth.width= tileWidth;
	outPicture.depth.height= tileHeight;
	outPicture.depth.pixels.resize(size_t(tileWidth) * size_t(tileHeight) * 4);
	outPicture.shadow.width= tileWidth;
	outPicture.shadow.height= tileHeight;
	outPicture.shadow.pixels.resize(outPicture.depth.pixels.size());

	const uint32_t* depthOfLuma= depthOfLumaTable().data();
	std::vector<uint32_t> depthPixels(static_cast<size_t>(tileWidth));
	std::vector<uint32_t> shadowPixels(static_cast<size_t>(tileWidth));

	for (int y= 0; y < tileHeight; y++)
	{
		const uint8_t* row= luma + ptrdiff_t(height + y) * lumaStrideBytes;

		for (int x= 0; x < tileWidth; x++)
		{
			const uint32_t shade=
				uint32_t(clampToByte(((int(row[tileWidth * 2 + x]) - 16) * k_lumaToRange + k_half) >> 16));

			depthPixels[size_t(x)]= depthOfLuma[size_t(row[x]) * 256 + size_t(row[tileWidth + x])];
			shadowPixels[size_t(x)]= shade | (shade << 8) | (shade << 16) | 0xFF000000u;
		}

		std::memcpy(outPicture.depth.pixels.data() + size_t(y) * size_t(tileWidth) * 4, depthPixels.data(),
					size_t(tileWidth) * 4);
		std::memcpy(outPicture.shadow.pixels.data() + size_t(y) * size_t(tileWidth) * 4, shadowPixels.data(),
					size_t(tileWidth) * 4);
	}

	return true;
}

// Here and not with the pass that draws the atlas, since every platform sizes
// an atlas the same way
bool GpuAtlas::getSize(StreamLayout layout, int colorWidth, int colorHeight, int maxPictureWidth, GpuAtlasSize& outSize)
{
	if (colorWidth <= 0 || colorHeight <= 0)
	{
		return false;
	}

	int width= colorWidth;
	int height= colorHeight;
	const int widest= maxPictureWidth > 0 && maxPictureWidth < k_maxPictureWidth ? maxPictureWidth : k_maxPictureWidth;

	if (width > widest)
	{
		height= height * widest / width;
		width= widest;
	}

	const int trim= layout == StreamLayout::client ? ~3 : ~1;

	width&= trim;
	height&= trim;

	if (width <= 0 || height <= 0)
	{
		return false;
	}

	outSize.pictureWidth= width;
	outSize.pictureHeight= height;
	outSize.atlasWidth= width * 2;
	outSize.atlasHeight= layout == StreamLayout::client ? height + height / 2 : height;
	return true;
}
} // namespace mikantap
