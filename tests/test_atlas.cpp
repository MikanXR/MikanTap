#include "Check.h"
#include "TapVideo.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <vector>

using namespace mikantap;

namespace
{
// A picture with flat patches of many colors and alphas on its left three
// quarters, and on the rest a checkerboard of two colors, one pixel to a
// square, which is as hard on subsampled chroma as a picture gets.
constexpr int k_patchSize= 16;

struct Rgba
{
	uint8_t red;
	uint8_t green;
	uint8_t blue;
	uint8_t alpha;
};

Rgba patchColor(int patchX, int patchY)
{
	// The corners of the color cube and of the alpha range come first.
	const uint8_t levels[4]= {0, 255, 128, 37};
	const int index= patchX + patchY * 7;

	return Rgba{levels[index % 4], levels[(index / 4) % 4], levels[(index / 16) % 4], levels[(patchX + patchY) % 4]};
}

bool isCheckerColumn(int x, int width) { return x >= width * 3 / 4; }

Rgba sourcePixel(int x, int y, int width)
{
	if (isCheckerColumn(x, width))
	{
		return ((x + y) & 1) != 0 ? Rgba{200, 40, 40, uint8_t(x & 0xFF)} : Rgba{40, 40, 200, uint8_t(y & 0xFF)};
	}

	return patchColor(x / k_patchSize, y / k_patchSize);
}

std::vector<uint8_t> makePicture(int width, int height, int strideBytes)
{
	std::vector<uint8_t> pixels(size_t(strideBytes) * size_t(height), uint8_t(0xEE));

	for (int y= 0; y < height; y++)
	{
		for (int x= 0; x < width; x++)
		{
			const Rgba color= sourcePixel(x, y, width);
			uint8_t* pixel= pixels.data() + size_t(y) * strideBytes + size_t(x) * 4;

			pixel[0]= color.red;
			pixel[1]= color.green;
			pixel[2]= color.blue;
			pixel[3]= color.alpha;
		}
	}

	return pixels;
}

RgbaPictureView viewOf(const std::vector<uint8_t>& pixels, int width, int height, int strideBytes)
{
	RgbaPictureView view;

	view.pixels= pixels.data();
	view.width= width;
	view.height= height;
	view.strideBytes= strideBytes;
	return view;
}

bool unpackPacked(const std::vector<uint8_t>& nv12, int atlasWidth, int atlasHeight, RgbaPicture& picture)
{
	return unpackAtlas(nv12.data(), atlasWidth, nv12.data() + size_t(atlasWidth) * size_t(atlasHeight), atlasWidth,
					   atlasWidth, atlasHeight, picture);
}

// The bounds, and where they come from:
// - Alpha is not subsampled. It is rounded once onto the 220 levels of limited
//   range luma and once back, which moves it by at most 1.
// - A flat color is not hurt by subsampling either: a 2 by 2 block of one
//   color averages to that color. Luma and chroma are each rounded to a whole
//   level, half a level of luma is 0.6 of a color level and half a level of
//   chroma up to 1.1, and the way back rounds once more, so 3 covers it.
// - Where colors alternate from pixel to pixel each pixel gets the chroma of
//   the average, and keeps only its own brightness. The two checker colors
//   are 160 apart in red and in blue, so a pixel lands about half of that
//   away, and 96 leaves room for the clamp at the ends of the range.
constexpr int k_alphaBound= 1;
constexpr int k_flatColorBound= 3;
constexpr int k_edgeColorBound= 96;

void testRoundTrip()
{
	std::printf("round trip\n");

	const int width= 640;
	const int height= 368;
	// Rows further apart than the picture is wide
	const int strideBytes= width * 4 + 24;
	const std::vector<uint8_t> pixels= makePicture(width, height, strideBytes);

	std::vector<uint8_t> nv12;
	int atlasWidth= 0;
	int atlasHeight= 0;

	CHECK(packAtlas(viewOf(pixels, width, height, strideBytes), nv12, atlasWidth, atlasHeight));
	CHECK(atlasWidth == width * 2 && atlasHeight == height);
	CHECK(nv12.size() == size_t(atlasWidth) * size_t(atlasHeight) * 3 / 2);

	RgbaPicture picture;

	CHECK(unpackPacked(nv12, atlasWidth, atlasHeight, picture));
	CHECK(picture.width == width && picture.height == height);
	CHECK(picture.pixels.size() == size_t(width) * size_t(height) * 4);

	if (picture.pixels.size() != size_t(width) * size_t(height) * 4)
	{
		return;
	}

	int worstAlpha= 0;
	int worstFlatColor= 0;
	int worstEdgeColor= 0;

	for (int y= 0; y < height; y++)
	{
		for (int x= 0; x < width; x++)
		{
			const Rgba source= sourcePixel(x, y, width);
			const uint8_t* result= picture.pixels.data() + (size_t(y) * width + size_t(x)) * 4;
			const int colorError=
				std::max({std::abs(int(result[0]) - int(source.red)), std::abs(int(result[1]) - int(source.green)),
						  std::abs(int(result[2]) - int(source.blue))});

			worstAlpha= std::max(worstAlpha, std::abs(int(result[3]) - int(source.alpha)));

			if (isCheckerColumn(x, width))
			{
				worstEdgeColor= std::max(worstEdgeColor, colorError);
			}
			else
			{
				// Patches are a whole number of 2 by 2 blocks, so every
				// pixel of one is flat color.
				worstFlatColor= std::max(worstFlatColor, colorError);
			}
		}
	}

	std::printf("  worst error: alpha %d, flat color %d, color edges %d\n", worstAlpha, worstFlatColor, worstEdgeColor);

	CHECK(worstAlpha <= k_alphaBound);
	CHECK(worstFlatColor <= k_flatColorBound);
	CHECK(worstEdgeColor <= k_edgeColorBound);
}

// The atlas is laid out as the header says it is.
void testLayout()
{
	std::printf("layout\n");

	const int width= 8;
	const int height= 4;
	std::vector<uint8_t> pixels(size_t(width) * height * 4);

	// White at full alpha on the top two rows, black at alpha 128 below.
	for (int y= 0; y < height; y++)
	{
		for (int x= 0; x < width; x++)
		{
			uint8_t* pixel= pixels.data() + (size_t(y) * width + size_t(x)) * 4;
			const uint8_t shade= y < 2 ? 255 : 0;

			pixel[0]= shade;
			pixel[1]= shade;
			pixel[2]= shade;
			pixel[3]= y < 2 ? 255 : 128;
		}
	}

	std::vector<uint8_t> nv12;
	int atlasWidth= 0;
	int atlasHeight= 0;

	CHECK(packAtlas(viewOf(pixels, width, height, width * 4), nv12, atlasWidth, atlasHeight));
	CHECK(atlasWidth == 16 && atlasHeight == 4);

	if (nv12.size() != 16 * 4 * 3 / 2)
	{
		CHECK(false);
		return;
	}

	const uint8_t* luma= nv12.data();
	const uint8_t* chroma= nv12.data() + 16 * 4;

	// Color on the left: white is 235 and black is 16.
	CHECK(luma[0] == 235 && luma[7] == 235);
	CHECK(luma[16 * 3] == 16 && luma[16 * 3 + 7] == 16);
	// Alpha on the right: 16 + alpha * 219 / 255.
	CHECK(luma[8] == 235 && luma[15] == 235);
	CHECK(luma[16 * 3 + 8] == 126 && luma[16 * 3 + 15] == 126);

	// No color anywhere in this picture, and never any in the alpha half.
	for (int index= 0; index < 16 * 2; index++)
	{
		CHECK(chroma[index] == 128);
	}
}

// A picture with an odd side packs as the picture without its last column or row.
void testOddSizes()
{
	std::printf("odd sizes\n");

	const int width= 321;
	const int height= 201;
	const std::vector<uint8_t> pixels= makePicture(width, height, width * 4);

	std::vector<uint8_t> odd;
	std::vector<uint8_t> even;
	int atlasWidth= 0;
	int atlasHeight= 0;

	CHECK(packAtlas(viewOf(pixels, width, height, width * 4), odd, atlasWidth, atlasHeight));
	CHECK(atlasWidth == 640 && atlasHeight == 200);

	// The same storage read as one column and one row smaller
	CHECK(packAtlas(viewOf(pixels, width - 1, height - 1, width * 4), even, atlasWidth, atlasHeight));
	CHECK(atlasWidth == 640 && atlasHeight == 200);
	CHECK(odd == even);

	RgbaPicture picture;

	CHECK(unpackPacked(odd, atlasWidth, atlasHeight, picture));
	CHECK(picture.width == 320 && picture.height == 200);
}

void testRefusals()
{
	std::printf("refusals\n");

	std::vector<uint8_t> nv12;
	int atlasWidth= 0;
	int atlasHeight= 0;

	// The widest picture is taken and one wider is not.
	const std::vector<uint8_t> wide(size_t(k_maxPictureWidth + 2) * 4 * 4, uint8_t(0));

	CHECK(packAtlas(viewOf(wide, k_maxPictureWidth, 4, (k_maxPictureWidth + 2) * 4), nv12, atlasWidth, atlasHeight));
	CHECK(atlasWidth == k_maxPictureWidth * 2);
	CHECK(
		!packAtlas(viewOf(wide, k_maxPictureWidth + 1, 4, (k_maxPictureWidth + 2) * 4), nv12, atlasWidth, atlasHeight));
	CHECK(
		!packAtlas(viewOf(wide, k_maxPictureWidth + 2, 4, (k_maxPictureWidth + 2) * 4), nv12, atlasWidth, atlasHeight));

	// Empty pictures: no size, no pixels, or nothing left once made even.
	CHECK(!packAtlas(RgbaPictureView(), nv12, atlasWidth, atlasHeight));
	CHECK(!packAtlas(viewOf(wide, 0, 4, 64), nv12, atlasWidth, atlasHeight));
	CHECK(!packAtlas(viewOf(wide, 16, 0, 64), nv12, atlasWidth, atlasHeight));
	CHECK(!packAtlas(viewOf(wide, 1, 4, 64), nv12, atlasWidth, atlasHeight));
	CHECK(!packAtlas(viewOf(wide, 16, 1, 64), nv12, atlasWidth, atlasHeight));

	RgbaPictureView noPixels;
	noPixels.width= 16;
	noPixels.height= 16;
	noPixels.strideBytes= 64;
	CHECK(!packAtlas(noPixels, nv12, atlasWidth, atlasHeight));

	// Rows closer together than the picture is wide
	CHECK(!packAtlas(viewOf(wide, 16, 4, 60), nv12, atlasWidth, atlasHeight));

	// An atlas is two even widths side by side, and an even number of rows.
	const std::vector<uint8_t> planes(64 * 64, uint8_t(128));
	RgbaPicture picture;

	CHECK(unpackAtlas(planes.data(), 64, planes.data(), 64, 32, 16, picture));
	CHECK(!unpackAtlas(planes.data(), 64, planes.data(), 64, 33, 16, picture));
	CHECK(!unpackAtlas(planes.data(), 64, planes.data(), 64, 34, 16, picture));
	CHECK(!unpackAtlas(planes.data(), 64, planes.data(), 64, 32, 15, picture));
	CHECK(!unpackAtlas(planes.data(), 64, planes.data(), 64, 0, 16, picture));
	CHECK(!unpackAtlas(planes.data(), 64, planes.data(), 64, 32, 0, picture));
	CHECK(!unpackAtlas(nullptr, 64, planes.data(), 64, 32, 16, picture));
	CHECK(!unpackAtlas(planes.data(), 64, nullptr, 64, 32, 16, picture));
	CHECK(!unpackAtlas(planes.data(), 16, planes.data(), 64, 32, 16, picture));
}

// How long a full size picture takes each way. Printed, not checked: the time
// depends on the build and the machine.
void measure()
{
	const int width= 1920;
	const int height= 1080;
	const int rounds= 20;
	const std::vector<uint8_t> pixels= makePicture(width, height, width * 4);
	const RgbaPictureView view= viewOf(pixels, width, height, width * 4);

	std::vector<uint8_t> nv12;
	RgbaPicture picture;
	int atlasWidth= 0;
	int atlasHeight= 0;
	double bestPackMs= 1e9;
	double bestUnpackMs= 1e9;
	double totalPackMs= 0.0;
	double totalUnpackMs= 0.0;

	for (int round= 0; round < rounds; round++)
	{
		const auto start= std::chrono::steady_clock::now();
		packAtlas(view, nv12, atlasWidth, atlasHeight);
		const auto packed= std::chrono::steady_clock::now();
		unpackPacked(nv12, atlasWidth, atlasHeight, picture);
		const auto unpacked= std::chrono::steady_clock::now();

		const double packMs= std::chrono::duration<double, std::milli>(packed - start).count();
		const double unpackMs= std::chrono::duration<double, std::milli>(unpacked - packed).count();

		bestPackMs= std::min(bestPackMs, packMs);
		bestUnpackMs= std::min(bestUnpackMs, unpackMs);
		totalPackMs+= packMs;
		totalUnpackMs+= unpackMs;
	}

	std::printf("1920x1080 over %d rounds: pack %.2f ms mean, %.2f ms best; unpack %.2f ms mean, %.2f ms best\n",
				rounds, totalPackMs / rounds, bestPackMs, totalUnpackMs / rounds, bestUnpackMs);
}
} // namespace

int main()
{
	testRoundTrip();
	testLayout();
	testOddSizes();
	testRefusals();
	measure();
	return finishTests("test_atlas");
}
