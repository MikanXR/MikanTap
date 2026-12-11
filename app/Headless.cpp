#include "Headless.h"

#include "CaptureSource.h"
#include "RgbaTestPicture.h"
#include "TapSession.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#endif

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace mikantap::app
{
namespace
{
std::atomic<bool> g_isStopping{false};

#ifdef _WIN32
BOOL WINAPI handleConsoleControl(DWORD)
{
	g_isStopping= true;
	return TRUE;
}

void stopOnInterrupt() { SetConsoleCtrlHandler(handleConsoleControl, TRUE); }

const char* const k_senderKind= "Spout sender";
#else
void handleSignal(int) { g_isStopping= true; }

// Ctrl+C, and what a closing terminal or a service manager sends
void stopOnInterrupt()
{
	struct sigaction action= {};

	action.sa_handler= handleSignal;
	sigaction(SIGINT, &action, nullptr);
	sigaction(SIGTERM, &action, nullptr);
	sigaction(SIGHUP, &action, nullptr);
}

#ifdef __APPLE__
const char* const k_senderKind= "Syphon server";
#else
const char* const k_senderKind= "PipeWire node";
#endif
#endif

// Waits on the main thread. On macOS the main run loop turns meanwhile, which
// is where a Syphon server is heard of.
void waitOnMainThread(std::chrono::milliseconds time)
{
#ifdef __APPLE__
	const auto until= std::chrono::steady_clock::now() + time;

	CFRunLoopRunInMode(kCFRunLoopDefaultMode, std::chrono::duration<double>(time).count(), false);
	// A run loop with nothing to wait on returns at once.
	std::this_thread::sleep_until(until);
#else
	std::this_thread::sleep_for(time);
#endif
}

// Whether a run of this many seconds is over. 0 runs until Ctrl+C.
bool isRunOver(std::chrono::steady_clock::time_point start, int seconds)
{
	return g_isStopping.load()
		   || (seconds > 0 && std::chrono::steady_clock::now() - start >= std::chrono::seconds(seconds));
}

void printStatusLine(const TapSessionSnapshot& snapshot)
{
	std::printf("link %s%s", describeLink(snapshot),
				snapshot.linkState == LinkState::connected ? (snapshot.isRelayed ? " (relayed)" : " (direct)") : "");

	if (snapshot.linkState == LinkState::connected)
	{
		std::printf(" | %d of %d kbps | round trip %.0f ms%s", snapshot.actualKbps, snapshot.targetKbps,
					snapshot.roundTripMs, snapshot.isAtFloor ? " | LINK TOO SLOW" : "");
	}

	if (!snapshot.endReason.empty())
	{
		std::printf(" | ended: %s", snapshot.endReason.c_str());
	}

	std::printf(" | encoder %s",
				snapshot.encoderError.empty()
					? (snapshot.encoderDescription.empty() ? "not open" : snapshot.encoderDescription.c_str())
					: snapshot.encoderError.c_str());
	std::printf(" | picture %dx%d", snapshot.pictureWidth, snapshot.pictureHeight);
	std::printf(" | atlas on the %s%s%s", snapshot.isAtlasOnGpu ? "graphics card" : "processor",
				snapshot.gpuNote.empty() ? "" : ": ", snapshot.gpuNote.c_str());
	std::printf(" | capture %s %dx%d", describeCaptureState(snapshot.capture.state), snapshot.capture.width,
				snapshot.capture.height);

	if (snapshot.mode == TapMode::mikanClient)
	{
		std::printf(" | client %s", describeClient(snapshot.client).c_str());
	}

	std::printf("\n");
	std::fflush(stdout);
}
} // namespace

int runHeadless(const HeadlessOptions& options)
{
	stopOnInterrupt();

	TapSessionSettings settings;
	settings.relayUrl= options.relayUrl;
	settings.lobbyCode= options.lobbyCode;
	settings.displayName= options.displayName;
	settings.senderName= options.senderName;
	settings.forceRelay= options.forceRelay;
	settings.useGpu= !options.useProcessorAtlas;
	settings.frameLogPath= options.frameLogPath;

	if (options.isClientMode)
	{
		settings.mode= TapMode::mikanClient;
		settings.clientPort= options.clientPort > 0 ? options.clientPort : k_editorClientPort;

		std::printf("joining lobby %s on %s as \"%s\", standing in for the editor on port %d\n",
					options.lobbyCode.c_str(), options.relayUrl.c_str(), options.displayName.c_str(),
					settings.clientPort);
	}
	else
	{
		std::printf("joining lobby %s on %s as \"%s\", sending %s \"%s\"\n", options.lobbyCode.c_str(),
					options.relayUrl.c_str(), options.displayName.c_str(), k_senderKind, options.senderName.c_str());
	}

	std::fflush(stdout);

	TapSession session(settings);
	const auto start= std::chrono::steady_clock::now();
	auto nextLine= start + std::chrono::seconds(1);
	int result= 0;

	while (!isRunOver(start, options.seconds))
	{
		waitOnMainThread(std::chrono::milliseconds(50));

		const TapSessionSnapshot snapshot= session.getSnapshot();

		if (std::chrono::steady_clock::now() >= nextLine)
		{
			nextLine+= std::chrono::seconds(1);
			printStatusLine(snapshot);
		}

		// A wait for the editor goes on for as long as the run does.
		if (snapshot.linkState == LinkState::ended && !snapshot.isWaitingForEditor)
		{
			std::printf("the link ended: %s\n", snapshot.endReason.c_str());
			result= 1;
			break;
		}
	}

	session.stop();

	const TapSessionSnapshot snapshot= session.getSnapshot();
	printStatusLine(snapshot);

	if (result == 0 && !snapshot.hasConnected)
	{
		std::printf("the link never connected\n");
		result= 1;
	}

	return result;
}

int runCaptureCheck(const HeadlessOptions& options)
{
	stopOnInterrupt();

	SenderCapture capture(options.senderName);
	std::vector<uint8_t> pixels;
	int width= 0;
	int height= 0;
	int lastFrameIndex= -1;
	int readableFrames= 0;
	int rightColorFrames= 0;
	int unreadableFrames= 0;
	int picturesThisSecond= 0;
	const auto start= std::chrono::steady_clock::now();
	auto nextLine= start + std::chrono::seconds(1);

	std::printf("reading %s \"%s\"\n", k_senderKind, options.senderName.c_str());
	std::fflush(stdout);

	while (!isRunOver(start, options.seconds))
	{
		if (capture.capture(pixels, width, height))
		{
			picturesThisSecond++;

			const int frameIndex= readRgbaTestPictureFrameIndex(pixels.data(), width, height, width * 4);

			if (frameIndex >= 0)
			{
				lastFrameIndex= frameIndex;
				readableFrames++;

				// The blocks are black and white, so they cannot tell red from
				// blue. The rectangle's color and alpha can.
				const RgbaTestPictureLayout layout= getRgbaTestPictureLayout(uint32_t(frameIndex), width, height);
				const uint8_t* inRectangle=
					pixels.data() + (size_t(layout.rectangle.top) * size_t(width) + size_t(layout.rectangle.left)) * 4;

				if (std::memcmp(inRectangle, layout.rectangleColor, 3) == 0 && inRectangle[3] == 255)
				{
					rightColorFrames++;
				}
			}
			else
			{
				unreadableFrames++;
			}
		}

		if (std::chrono::steady_clock::now() >= nextLine)
		{
			nextLine+= std::chrono::seconds(1);

			const CaptureStatus status= capture.getStatus();

			std::printf("capture %s %dx%d format %d | %d new pictures | frame index %d\n",
						describeCaptureState(status.state), status.width, status.height, status.textureFormat,
						picturesThisSecond, lastFrameIndex);
			std::fflush(stdout);
			picturesThisSecond= 0;
		}

		waitOnMainThread(std::chrono::milliseconds(5));
	}

	std::printf("%d pictures with a readable frame index, %d without\n", readableFrames, unreadableFrames);
	std::printf("%d of the readable ones have the moving rectangle in its own color, opaque\n", rightColorFrames);
	return readableFrames > 0 && rightColorFrames == readableFrames ? 0 : 1;
}
} // namespace mikantap::app
