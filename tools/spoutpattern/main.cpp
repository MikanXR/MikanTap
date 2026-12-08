#include "RgbaTestPicture.h"

#include <SpoutDX.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

// Publishes a Spout sender that carries the RGBA test picture, or with --verify
// opens such a sender and says what one of its frames holds.
//
// A Spout sender is a shared Direct3D texture. Its first row is the top row of
// the picture, and Spout's usual texture format keeps a pixel's bytes in the
// order blue, green, red, alpha.

using namespace mikantap;

namespace
{
struct Options
{
	std::string senderName= "MikanTapPattern";
	int width= 1280;
	int height= 720;
	int fps= 60;
	// 0 runs until Ctrl+C
	int seconds= 0;
	bool isVerify= false;
};

constexpr int k_verifyTimeoutMs= 5000;
// A receiver reads through two staging textures in turn, so what it hands
// back first is not yet a frame of the sender's.
constexpr int k_verifySettleFrames= 3;

std::atomic<bool> g_isStopping{false};

BOOL WINAPI handleConsoleControl(DWORD)
{
	g_isStopping= true;
	return TRUE;
}

void printUsage()
{
	std::printf("spoutpattern [options]             publish a Spout sender carrying the RGBA test picture\n"
				"spoutpattern --verify [options]    open the named sender and report one of its frames\n"
				"spoutpattern --help                print this\n"
				"\n"
				"  --name <sender name>           default MikanTapPattern\n"
				"  --size <w>x<h>                 picture size, default 1280x720\n"
				"  --fps <n>                      default 60\n"
				"  --seconds <n>                  run length, default 0: until Ctrl+C\n");
}

bool parseOptions(int argc, char** argv, Options& options)
{
	for (int index= 1; index < argc; index++)
	{
		const std::string name= argv[index];

		if (name == "--verify")
		{
			options.isVerify= true;
			continue;
		}

		if (index + 1 >= argc)
		{
			return false;
		}

		const char* value= argv[++index];

		if (name == "--name")
		{
			options.senderName= value;
		}
		else if (name == "--size")
		{
			if (std::sscanf(value, "%dx%d", &options.width, &options.height) != 2)
			{
				std::printf("--size takes <width>x<height>\n");
				return false;
			}
		}
		else if (name == "--fps")
		{
			options.fps= std::atoi(value);
		}
		else if (name == "--seconds")
		{
			options.seconds= std::atoi(value);
		}
		else
		{
			return false;
		}
	}

	return !options.senderName.empty() && options.width > 0 && options.height > 0 && options.fps > 0
		   && options.seconds >= 0;
}

// Red and blue trade places, in place. It turns RGBA into BGRA and back.
void swapRedAndBlue(std::vector<uint8_t>& pixels)
{
	for (size_t offset= 0; offset + 3 < pixels.size(); offset+= 4)
	{
		const uint8_t red= pixels[offset];

		pixels[offset]= pixels[offset + 2];
		pixels[offset + 2]= red;
	}
}

int runSender(const Options& options)
{
	spoutDX sender;

	if (!sender.OpenDirectX11())
	{
		std::printf("could not create a Direct3D 11 device\n");
		return 1;
	}

	// The texture keeps Spout's usual format, which every receiver takes.
	sender.SetSenderName(options.senderName.c_str());

	SetConsoleCtrlHandler(handleConsoleControl, TRUE);
	// The default timer granularity would bunch frames together.
	timeBeginPeriod(1);

	std::vector<uint8_t> pixels;
	const auto start= std::chrono::steady_clock::now();
	const auto frameInterval= std::chrono::duration<double>(1.0 / double(options.fps));
	uint32_t frameIndex= 0;
	int result= 0;

	for (;; frameIndex++)
	{
		const auto due=
			start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(frameInterval * double(frameIndex));

		if (g_isStopping.load() || (options.seconds > 0 && due - start >= std::chrono::seconds(options.seconds)))
		{
			break;
		}

		std::this_thread::sleep_until(due);

		// The picture's first row is its top row, and so is the texture's.
		generateRgbaTestPicture(frameIndex, options.width, options.height, pixels);
		swapRedAndBlue(pixels);

		if (!sender.SendImage(pixels.data(), unsigned(options.width), unsigned(options.height)))
		{
			std::printf("could not send frame %u\n", frameIndex);
			result= 1;
			break;
		}

		if (frameIndex == 0)
		{
			std::printf("sending \"%s\" %dx%d at %d fps%s\n", sender.GetName(), options.width, options.height,
						options.fps, options.seconds > 0 ? "" : ", Ctrl+C to stop");
			std::fflush(stdout);
		}
	}

	timeEndPeriod(1);
	sender.ReleaseSender();
	sender.CloseDirectX11();

	std::printf("sent %u frames\n", frameIndex);
	return result;
}

// Whether every pixel of an area has this alpha, and zero color when the alpha is 0
bool isAreaAlpha(const std::vector<uint8_t>& pixels, int width, const TestPictureArea& area, uint8_t alpha)
{
	for (int y= area.top; y < area.bottom; y++)
	{
		for (int x= area.left; x < area.right; x++)
		{
			const uint8_t* pixel= pixels.data() + (size_t(y) * size_t(width) + size_t(x)) * 4;

			if (pixel[3] != alpha || (alpha == 0 && (pixel[0] != 0 || pixel[1] != 0 || pixel[2] != 0)))
			{
				return false;
			}
		}
	}

	return true;
}

int runVerify(const Options& options)
{
	spoutDX receiver;

	if (!receiver.OpenDirectX11())
	{
		std::printf("could not create a Direct3D 11 device\n");
		return 1;
	}

	receiver.SetReceiverName(options.senderName.c_str());

	std::vector<uint8_t> pixels;
	int width= 0;
	int height= 0;
	int newFrames= 0;
	bool hasFrame= false;
	const auto deadline= std::chrono::steady_clock::now() + std::chrono::milliseconds(k_verifyTimeoutMs);

	while (!hasFrame && std::chrono::steady_clock::now() < deadline)
	{
		// Asked for unflipped, so the first row that comes back is the
		// texture's first row.
		const bool isConnected= receiver.ReceiveImage(pixels.empty() ? nullptr : pixels.data(), unsigned(width),
													  unsigned(height), false, false);

		if (receiver.IsUpdated())
		{
			// The sender is new or has changed size.
			width= int(receiver.GetSenderWidth());
			height= int(receiver.GetSenderHeight());
			pixels.assign(size_t(width) * size_t(height) * 4, uint8_t(0));
			newFrames= 0;
		}
		else if (isConnected && receiver.IsFrameNew())
		{
			newFrames++;
			hasFrame= newFrames >= k_verifySettleFrames;
		}

		if (!hasFrame)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}

	if (!hasFrame)
	{
		std::printf("no frame from a sender named \"%s\" in %d ms\n", options.senderName.c_str(), k_verifyTimeoutMs);
		return 1;
	}

	const DXGI_FORMAT format= receiver.GetSenderFormat();
	const std::string senderName= receiver.GetSenderName();

	receiver.ReleaseReceiver();
	receiver.CloseDirectX11();

	// The bytes come back in the texture's own order.
	const bool isBgra= format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8X8_UNORM;

	if (isBgra)
	{
		swapRedAndBlue(pixels);
	}

	std::printf("sender \"%s\" %dx%d, texture format %d (%s)\n", senderName.c_str(), width, height, int(format),
				isBgra ? "BGRA" : "RGBA");

	const int frameIndex= readRgbaTestPictureFrameIndex(pixels.data(), width, height, width * 4);

	if (frameIndex < 0)
	{
		std::printf("frame index: unreadable. The blocks are not in the first rows of the texture.\n");
		return 1;
	}

	// The blocks carry 16 bits of the index, which is all of it for the
	// first 18 minutes at 60 frames a second.
	const RgbaTestPictureLayout layout= getRgbaTestPictureLayout(uint32_t(frameIndex), width, height);
	const TestPictureArea aboveRectangle{0, layout.blocks.bottom, width, layout.rectangle.top};
	const TestPictureArea belowBand{0, layout.band.bottom, width, height};

	const bool isBlocksOpaque= isAreaAlpha(pixels, width, layout.blocks, 255);
	const bool isClearZero= isAreaAlpha(pixels, width, aboveRectangle, 0) && isAreaAlpha(pixels, width, belowBand, 0);
	const bool isRectangleOpaque= isAreaAlpha(pixels, width, layout.rectangle, 255);
	const bool isBandHalf= isAreaAlpha(pixels, width, layout.band, k_testPictureBandAlpha);

	const uint8_t* inRectangle=
		pixels.data() + (size_t(layout.rectangle.top) * size_t(width) + size_t(layout.rectangle.left)) * 4;
	const bool isRectangleColor= std::memcmp(inRectangle, layout.rectangleColor, 3) == 0;

	std::printf("frame index: %d (read from the blocks in the texture's first rows)\n", frameIndex);
	std::printf("alpha in the transparent area is 0, with zero color: %s\n", isClearZero ? "yes" : "NO");
	std::printf("alpha is 255 in the blocks: %s, 255 in the rectangle: %s, %d in the band: %s\n",
				isBlocksOpaque ? "yes" : "NO", isRectangleOpaque ? "yes" : "NO", int(k_testPictureBandAlpha),
				isBandHalf ? "yes" : "NO");
	std::printf("the rectangle is where frame %d puts it, in its own color: %s\n", frameIndex,
				isRectangleColor && isRectangleOpaque ? "yes" : "NO");

	return isClearZero && isBlocksOpaque && isRectangleOpaque && isBandHalf && isRectangleColor ? 0 : 1;
}
} // namespace

int main(int argc, char** argv)
{
	if (argc == 2 && std::string(argv[1]) == "--help")
	{
		printUsage();
		return 0;
	}

	Options options;

	if (!parseOptions(argc, argv, options))
	{
		printUsage();
		return 1;
	}

	return options.isVerify ? runVerify(options) : runSender(options);
}
