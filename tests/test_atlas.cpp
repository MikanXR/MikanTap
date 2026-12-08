#include "Check.h"
#include "TapVideo.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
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
// -- The client atlas ----

constexpr float k_nearDepth= 0.2f;
constexpr float k_drawnDepth= 0.3125f;
constexpr float k_roomDepth= 0.75f;

// A 64 by 48 frame. Color is drawn in a rectangle in the middle. Depth is the
// drawn part's, the room's around it, and no surface at all in the last eight
// columns. One drawn pixel is nearer than the rest of its block.
struct ClientFrame
{
	static constexpr int k_width= 64;
	static constexpr int k_height= 48;
	static constexpr int k_left= 24;
	static constexpr int k_right= 40;
	static constexpr int k_top= 16;
	static constexpr int k_bottom= 32;
	static constexpr int k_nearX= 30;
	static constexpr int k_nearY= 20;

	std::vector<uint8_t> color= std::vector<uint8_t>(size_t(k_width) * k_height * 4);
	std::vector<uint8_t> depth= std::vector<uint8_t>(size_t(k_width) * k_height * 4);
	std::vector<uint8_t> shadow= std::vector<uint8_t>(size_t(k_width) * k_height * 4);

	ClientFrame()
	{
		for (int y= 0; y < k_height; y++)
		{
			for (int x= 0; x < k_width; x++)
			{
				const bool isDrawn= x >= k_left && x < k_right && y >= k_top && y < k_bottom;
				const size_t at= (size_t(y) * k_width + size_t(x)) * 4;
				float value= x >= k_width - 8 ? 1.f : (isDrawn ? k_drawnDepth : k_roomDepth);

				if (x == k_nearX && y == k_nearY)
				{
					value= k_nearDepth;
				}

				color[at + 0]= 90;
				color[at + 1]= 160;
				color[at + 2]= 210;
				color[at + 3]= isDrawn ? 255 : 0;
				packClientDepth(value, depth.data() + at);
				// The shadow's red channel rises down the frame
				shadow[at + 0]= uint8_t(y * 5);
				shadow[at + 1]= 0;
				shadow[at + 2]= 0;
				shadow[at + 3]= 255;
			}
		}
	}

	ClientPictureView view() const
	{
		ClientPictureView picture;

		picture.color= viewOf(color, k_width, k_height, k_width * 4);
		picture.depth= viewOf(depth, k_width, k_height, k_width * 4);
		picture.shadow= viewOf(shadow, k_width, k_height, k_width * 4);
		return picture;
	}
};

bool unpackPackedClient(const std::vector<uint8_t>& nv12, int atlasWidth, int atlasHeight, ClientPicture& picture)
{
	return unpackClientAtlas(nv12.data(), atlasWidth, nv12.data() + size_t(atlasWidth) * size_t(atlasHeight),
							 atlasWidth, atlasWidth, atlasHeight, picture);
}

float depthAt(const ClientPicture& picture, int x, int y)
{
	return unpackClientDepth(picture.depth.pixels.data() + (size_t(y) * size_t(picture.depth.width) + size_t(x)) * 4);
}

void testClientDepthPacking()
{
	std::printf("the client API's depth packing\n");

	for (float depth : {0.f, 0.0001f, 0.1234567f, 0.5f, 0.75f, 0.998f})
	{
		uint8_t rgba[4];

		packClientDepth(depth, rgba);
		CHECK(std::abs(unpackClientDepth(rgba) - depth) < 1e-6f);
	}

	// Past the far plane packs as the far plane, not as a wrapped small depth.
	uint8_t far[4];

	packClientDepth(1.f, far);
	CHECK(unpackClientDepth(far) > 0.9999f);
}

void testClientAtlas()
{
	std::printf("the client atlas\n");

	const ClientFrame frame;
	std::vector<uint8_t> nv12;
	int atlasWidth= 0;
	int atlasHeight= 0;

	CHECK(packClientAtlas(frame.view(), nv12, atlasWidth, atlasHeight));
	CHECK(atlasWidth == ClientFrame::k_width * 2);
	CHECK(atlasHeight == ClientFrame::k_height + ClientFrame::k_height / 2);
	CHECK(nv12.size() == size_t(atlasWidth) * size_t(atlasHeight) * 3 / 2);

	// The strip carries numbers, so its chroma is gray.
	const uint8_t* chroma= nv12.data() + size_t(atlasWidth) * size_t(atlasHeight);
	CHECK(chroma[size_t(ClientFrame::k_height / 2) * size_t(atlasWidth) + 5] == 128);

	ClientPicture picture;

	CHECK(unpackPackedClient(nv12, atlasWidth, atlasHeight, picture));
	CHECK(picture.color.width == ClientFrame::k_width && picture.color.height == ClientFrame::k_height);
	CHECK(picture.depth.width == ClientFrame::k_width / 2 && picture.depth.height == ClientFrame::k_height / 2);
	CHECK(picture.shadow.width == ClientFrame::k_width / 2 && picture.shadow.height == ClientFrame::k_height / 2);

	// Alpha is the picture layout's, kept.
	CHECK(picture.color.pixels[(size_t(20) * ClientFrame::k_width + 30) * 4 + 3] == 255);
	CHECK(picture.color.pixels[(size_t(2) * ClientFrame::k_width + 2) * 4 + 3] == 0);

	// One part in 3504 is what the two tiles resolve between them.
	const float step= 1.f / 3504.f;

	// Inside what was drawn
	CHECK(std::abs(depthAt(picture, 18, 12) - k_drawnDepth) <= step);
	// The block with one nearer pixel takes that pixel's depth
	CHECK(std::abs(depthAt(picture, ClientFrame::k_nearX / 2, ClientFrame::k_nearY / 2) - k_nearDepth) <= step);
	// Just outside what was drawn the depth is the drawn part's, not the room's
	CHECK(std::abs(depthAt(picture, ClientFrame::k_left / 2 - 2, 12) - k_drawnDepth) <= step);
	CHECK(std::abs(depthAt(picture, 18, ClientFrame::k_top / 2 - 3) - k_drawnDepth) <= step);
	// Where nothing was drawn and nothing drawn is near, a pixel with no
	// surface stays at the far plane. The fill reaches twelve samples.
	CHECK(depthAt(picture, ClientFrame::k_width / 2 - 1, 0) > 0.99f);

	// Shadow is the red channel as a brightness, gray, with full alpha.
	for (int y : {0, 7, 23})
	{
		const uint8_t* pixel= picture.shadow.pixels.data() + (size_t(y) * size_t(picture.shadow.width) + 3) * 4;

		CHECK(std::abs(int(pixel[0]) - y * 2 * 5) <= 1);
		CHECK(pixel[0] == pixel[1] && pixel[1] == pixel[2] && pixel[3] == 255);
	}
}

// Far from anything drawn, a sample keeps the nearest depth of its own block
void testClientAtlasUnfilled()
{
	std::printf("the client atlas far from what was drawn\n");

	constexpr int width= 128;
	constexpr int height= 64;
	std::vector<uint8_t> color(size_t(width) * height * 4, uint8_t(0));
	std::vector<uint8_t> depth(color.size());

	for (int y= 0; y < height; y++)
	{
		for (int x= 0; x < width; x++)
		{
			const size_t at= (size_t(y) * width + size_t(x)) * 4;

			// One drawn pixel in the top left corner
			color[at + 3]= x < 2 && y < 2 ? 255 : 0;
			packClientDepth(x < 2 && y < 2 ? k_drawnDepth : k_roomDepth, depth.data() + at);
		}
	}

	ClientPictureView view;
	view.color= viewOf(color, width, height, width * 4);
	view.depth= viewOf(depth, width, height, width * 4);

	std::vector<uint8_t> nv12;
	ClientPicture picture;
	int atlasWidth= 0;
	int atlasHeight= 0;

	CHECK(packClientAtlas(view, nv12, atlasWidth, atlasHeight));
	CHECK(unpackPackedClient(nv12, atlasWidth, atlasHeight, picture));

	const float step= 1.f / 3504.f;

	CHECK(std::abs(depthAt(picture, 0, 0) - k_drawnDepth) <= step);
	CHECK(std::abs(depthAt(picture, 12, 0) - k_drawnDepth) <= step);
	CHECK(std::abs(depthAt(picture, 13, 0) - k_roomDepth) <= step);
	CHECK(std::abs(depthAt(picture, 40, 20) - k_roomDepth) <= step);

	// With no shadow given, the shadow tile is white.
	CHECK(picture.shadow.pixels[0] == 255);
}

void testClientAtlasSizes()
{
	std::printf("client atlas sizes and refusals\n");

	const ClientFrame frame;
	std::vector<uint8_t> nv12;
	ClientPicture picture;
	int atlasWidth= 0;
	int atlasHeight= 0;

	// A side that is not a multiple of four loses what is over.
	ClientPictureView trimmed= frame.view();

	trimmed.color.width= 62;
	trimmed.color.height= 46;
	CHECK(packClientAtlas(trimmed, nv12, atlasWidth, atlasHeight));
	CHECK(atlasWidth == 120 && atlasHeight == 66);
	CHECK(unpackPackedClient(nv12, atlasWidth, atlasHeight, picture));
	CHECK(picture.color.width == 60 && picture.color.height == 44);

	// Depth and shadow may be another size than color, or absent.
	ClientPictureView small= frame.view();

	small.depth.width= 32;
	small.depth.height= 24;
	small.depth.strideBytes= ClientFrame::k_width * 4 * 2;
	small.shadow= RgbaPictureView();
	CHECK(packClientAtlas(small, nv12, atlasWidth, atlasHeight));
	CHECK(unpackPackedClient(nv12, atlasWidth, atlasHeight, picture));
	CHECK(picture.shadow.pixels[0] == 255);

	ClientPictureView colorOnly;

	colorOnly.color= frame.view().color;
	CHECK(packClientAtlas(colorOnly, nv12, atlasWidth, atlasHeight));
	CHECK(unpackPackedClient(nv12, atlasWidth, atlasHeight, picture));
	CHECK(depthAt(picture, 16, 12) > 0.99f);

	ClientPictureView empty;
	CHECK(!packClientAtlas(empty, nv12, atlasWidth, atlasHeight));

	ClientPictureView wide= frame.view();
	wide.color.width= k_maxPictureWidth + 4;
	CHECK(!packClientAtlas(wide, nv12, atlasWidth, atlasHeight));

	// Not four tile widths across, and not a height and half again down
	std::vector<uint8_t> planes(size_t(256) * 256 * 2, uint8_t(16));

	CHECK(!unpackClientAtlas(planes.data(), 132, planes.data(), 132, 132, 72, picture));
	CHECK(!unpackClientAtlas(planes.data(), 128, planes.data(), 128, 128, 70, picture));
	CHECK(!unpackClientAtlas(nullptr, 128, planes.data(), 128, 128, 72, picture));

	CHECK(std::string(getStreamFormat(StreamLayout::picture)) == "atlas-1");
	CHECK(std::string(getStreamFormat(StreamLayout::client)) == "atlas-2");
}

void measureClientAtlas()
{
	const int width= 1920;
	const int height= 1080;
	const int rounds= 10;
	std::vector<uint8_t> color= makePicture(width, height, width * 4);
	std::vector<uint8_t> depth(color.size());

	for (int y= 0; y < height; y++)
	{
		for (int x= 0; x < width; x++)
		{
			const size_t at= (size_t(y) * width + size_t(x)) * 4;
			// Drawn in a disc, as a performer is drawn in part of a picture
			const bool isDrawn= (x - 960) * (x - 960) + (y - 540) * (y - 540) < 300 * 300;

			color[at + 3]= isDrawn ? 255 : 0;
			packClientDepth(isDrawn ? 0.2f + float(x) * 0.00002f : 0.6f, depth.data() + at);
		}
	}

	ClientPictureView view;
	view.color= viewOf(color, width, height, width * 4);
	view.depth= viewOf(depth, width, height, width * 4);
	view.shadow= view.color;

	std::vector<uint8_t> nv12;
	ClientPicture picture;
	int atlasWidth= 0;
	int atlasHeight= 0;
	double packMs= 0.0;
	double unpackMs= 0.0;

	for (int round= 0; round < rounds; round++)
	{
		const auto start= std::chrono::steady_clock::now();
		packClientAtlas(view, nv12, atlasWidth, atlasHeight);
		const auto packed= std::chrono::steady_clock::now();
		unpackPackedClient(nv12, atlasWidth, atlasHeight, picture);
		const auto unpacked= std::chrono::steady_clock::now();

		packMs+= std::chrono::duration<double, std::milli>(packed - start).count();
		unpackMs+= std::chrono::duration<double, std::milli>(unpacked - packed).count();
	}

	std::printf("client atlas, 1920x1080 over %d rounds: pack %.2f ms mean, unpack %.2f ms mean\n", rounds,
				packMs / rounds, unpackMs / rounds);

	// What each buffer adds to the pack
	ClientPictureView colorOnly;
	ClientPictureView colorAndDepth;

	colorOnly.color= view.color;
	colorAndDepth.color= view.color;
	colorAndDepth.depth= view.depth;

	for (const ClientPictureView* part : {&colorOnly, &colorAndDepth})
	{
		const auto start= std::chrono::steady_clock::now();

		for (int round= 0; round < rounds; round++)
		{
			packClientAtlas(*part, nv12, atlasWidth, atlasHeight);
		}

		std::printf("  %s: %.2f ms\n", part == &colorOnly ? "color alone" : "color and depth",
					std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count()
						/ rounds);
	}
}
} // namespace

int main()
{
	testRoundTrip();
	testLayout();
	testOddSizes();
	testRefusals();
	testClientDepthPacking();
	testClientAtlas();
	testClientAtlasUnfilled();
	testClientAtlasSizes();
	measure();
	measureClientAtlas();
	return finishTests("test_atlas");
}
