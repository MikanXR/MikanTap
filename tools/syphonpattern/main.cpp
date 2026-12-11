#include "PatternSender.h"
#include "RgbaTestPicture.h"
#include "TapVideo.h"

#include <CoreFoundation/CoreFoundation.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

// Publishes a Syphon server that carries the RGBA test picture, as spoutpattern
// publishes a Spout sender on Windows. With --client it publishes the three
// servers a Mikan client would, with a depth and a shadow to go with the
// picture. macOS.

using namespace mikantap;

namespace
{
struct Options
{
	std::string name= "MikanTapPattern";
	int width= 1280;
	int height= 720;
	int fps= 60;
	// 0 runs until Ctrl+C
	int seconds= 0;
	bool isClient= false;
};

std::atomic<bool> g_isStopping{false};

void handleSignal(int) { g_isStopping= true; }

void printUsage()
{
	std::printf("syphonpattern [options]            publish a Syphon server carrying the RGBA test picture\n"
				"syphonpattern --help               print this\n"
				"\n"
				"  --name <server name>           default MikanTapPattern\n"
				"  --size <w>x<h>                 picture size, default 1280x720\n"
				"  --fps <n>                      default 60\n"
				"  --seconds <n>                  run length, default 0: until Ctrl+C\n"
				"  --client                       publish <name>_color, <name>_depth and <name>_shadow, as a\n"
				"                                 Mikan client does, with depth and shadow at half size\n");
}

bool parseOptions(int argc, char** argv, Options& options)
{
	for (int index= 1; index < argc; index++)
	{
		const std::string name= argv[index];

		if (name == "--client")
		{
			options.isClient= true;
			continue;
		}

		if (index + 1 >= argc)
		{
			return false;
		}

		const char* value= argv[++index];

		if (name == "--name")
		{
			options.name= value;
		}
		else if (name == "--size")
		{
			if (std::sscanf(value, "%dx%d", &options.width, &options.height) != 2)
			{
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

	return options.width >= 64 && options.height >= 64 && options.fps > 0;
}

// A depth that falls from the far plane at the left to the near plane at the
// right, and moves with the frame so a stale one shows
void drawDepth(uint32_t frameIndex, int width, int height, std::vector<uint8_t>& pixels)
{
	pixels.resize(size_t(width) * size_t(height) * 4);

	for (int x= 0; x < width; x++)
	{
		const float depth= float((x + int(frameIndex)) % width) / float(width);

		packClientDepth(1.0f - depth, pixels.data() + size_t(x) * 4);
	}

	for (int y= 1; y < height; y++)
	{
		std::memcpy(pixels.data() + size_t(y) * size_t(width) * 4, pixels.data(), size_t(width) * 4);
	}
}

// A shadow that is light at the top and dark at the bottom
void drawShadow(int width, int height, std::vector<uint8_t>& pixels)
{
	pixels.resize(size_t(width) * size_t(height) * 4);

	for (int y= 0; y < height; y++)
	{
		const uint8_t gray= uint8_t(255 - y * 255 / height);

		for (int x= 0; x < width; x++)
		{
			uint8_t* pixel= pixels.data() + (size_t(y) * size_t(width) + size_t(x)) * 4;

			pixel[0]= gray;
			pixel[1]= gray;
			pixel[2]= gray;
			pixel[3]= 255;
		}
	}
}

// Waits until a time with the main run loop turning, which is where whoever
// looks for the servers is answered.
void turnRunLoopUntil(std::chrono::steady_clock::time_point due)
{
	for (;;)
	{
		const double remaining= std::chrono::duration<double>(due - std::chrono::steady_clock::now()).count();

		if (remaining <= 0.0)
		{
			return;
		}

		// A run loop with nothing to wait on returns at once.
		if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, remaining, true) == kCFRunLoopRunFinished)
		{
			std::this_thread::sleep_until(due);
			return;
		}
	}
}
} // namespace

int main(int argc, char** argv)
{
	Options options;

	if (argc == 2 && std::string(argv[1]) == "--help")
	{
		printUsage();
		return 0;
	}

	if (!parseOptions(argc, argv, options))
	{
		printUsage();
		return 1;
	}

	struct sigaction action= {};

	action.sa_handler= handleSignal;
	sigaction(SIGINT, &action, nullptr);
	sigaction(SIGTERM, &action, nullptr);

	const int auxWidth= options.width / 2;
	const int auxHeight= options.height / 2;
	std::vector<PatternServer> servers;

	if (options.isClient)
	{
		servers.push_back(PatternServer{options.name + "_color", options.width, options.height});
		servers.push_back(PatternServer{options.name + "_depth", auxWidth, auxHeight});
		servers.push_back(PatternServer{options.name + "_shadow", auxWidth, auxHeight});
	}
	else
	{
		servers.push_back(PatternServer{options.name, options.width, options.height});
	}

	std::string error;
	const std::unique_ptr<PatternSender> sender= PatternSender::create(servers, error);

	if (!sender)
	{
		std::printf("%s\n", error.c_str());
		return 1;
	}

	std::printf("publishing %s%s at %dx%d, %d fps\n", options.name.c_str(),
				options.isClient ? "_color, _depth and _shadow" : "", options.width, options.height, options.fps);
	std::fflush(stdout);

	std::vector<uint8_t> color;
	std::vector<uint8_t> depth;
	std::vector<uint8_t> shadow;
	const auto start= std::chrono::steady_clock::now();
	const auto frameInterval= std::chrono::duration_cast<std::chrono::steady_clock::duration>(
		std::chrono::duration<double>(1.0 / double(options.fps)));
	auto due= start;
	auto nextLine= start + std::chrono::seconds(1);
	uint32_t frameIndex= 0;

	if (options.isClient)
	{
		drawShadow(auxWidth, auxHeight, shadow);
	}

	while (
		!g_isStopping.load()
		&& (options.seconds <= 0 || std::chrono::steady_clock::now() - start < std::chrono::seconds(options.seconds)))
	{
		std::vector<const uint8_t*> pictures;

		generateRgbaTestPicture(frameIndex, options.width, options.height, color);
		pictures.push_back(color.data());

		if (options.isClient)
		{
			drawDepth(frameIndex, auxWidth, auxHeight, depth);
			pictures.push_back(depth.data());
			pictures.push_back(shadow.data());
		}

		sender->publish(pictures);
		frameIndex++;

		if (std::chrono::steady_clock::now() >= nextLine)
		{
			nextLine+= std::chrono::seconds(1);
			std::printf("frame %u | %d of %zu servers read\n", frameIndex, sender->countStreaming(), servers.size());
			std::fflush(stdout);
		}

		due+= frameInterval;
		turnRunLoopUntil(due);
	}

	return 0;
}
