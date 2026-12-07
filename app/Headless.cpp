#include "Headless.h"

#include "RgbaTestPicture.h"
#include "SpoutCapture.h"
#include "TapSession.h"

#include <windows.h>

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

BOOL WINAPI handleConsoleControl(DWORD)
{
	g_isStopping= true;
	return TRUE;
}

// Whether a run of this many seconds is over. 0 runs until Ctrl+C.
bool isRunOver(std::chrono::steady_clock::time_point start, int seconds)
{
	return g_isStopping.load()
		   || (seconds > 0 && std::chrono::steady_clock::now() - start >= std::chrono::seconds(seconds));
}

void printStatusLine(const TapSessionSnapshot& snapshot)
{
	std::printf("link %s%s", describeLinkState(snapshot.linkState, snapshot.isAwaitingAccept),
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
	std::printf(" | editor %s", describeRpcState(snapshot.rpc.state));

	if (snapshot.rpc.cameraId >= 0)
	{
		std::printf(", camera %d", snapshot.rpc.cameraId);
	}

	if (snapshot.rpc.cameraHasNoVideoSource)
	{
		std::printf(", the editor's camera has no video source");
	}

	if (snapshot.rpc.state == RpcState::publishing)
	{
		std::printf(", %llu published", (unsigned long long)snapshot.rpc.publishedPictures);
	}

	if (snapshot.rpc.state == RpcState::failed)
	{
		std::printf(" (%s %s: %s)", snapshot.rpc.failedMethod.c_str(), snapshot.rpc.failedResultCode.c_str(),
					snapshot.rpc.failureText.c_str());
	}

	std::printf(" | capture %s %dx%d\n", describeCaptureState(snapshot.capture.state), snapshot.capture.width,
				snapshot.capture.height);
	std::fflush(stdout);
}
} // namespace

int runHeadless(const HeadlessOptions& options)
{
	SetConsoleCtrlHandler(handleConsoleControl, TRUE);

	TapSessionSettings settings;
	settings.relayUrl= options.relayUrl;
	settings.lobbyCode= options.lobbyCode;
	settings.displayName= options.displayName;
	settings.senderName= options.senderName;
	settings.forceRelay= options.forceRelay;

	std::printf("joining lobby %s on %s as \"%s\", sending Spout sender \"%s\"\n", options.lobbyCode.c_str(),
				options.relayUrl.c_str(), options.displayName.c_str(), options.senderName.c_str());
	std::fflush(stdout);

	TapSession session(settings);
	const auto start= std::chrono::steady_clock::now();
	auto nextLine= start + std::chrono::seconds(1);
	int result= 0;

	while (!isRunOver(start, options.seconds))
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(50));

		const TapSessionSnapshot snapshot= session.getSnapshot();

		if (std::chrono::steady_clock::now() >= nextLine)
		{
			nextLine+= std::chrono::seconds(1);
			printStatusLine(snapshot);
		}

		if (snapshot.linkState == LinkState::ended)
		{
			std::printf("the link ended: %s\n", snapshot.endReason.c_str());
			result= 1;
			break;
		}

		if (snapshot.rpc.state == RpcState::failed)
		{
			std::printf("the editor sequence failed at %s (%s): %s\n", snapshot.rpc.failedMethod.c_str(),
						snapshot.rpc.failedResultCode.c_str(), snapshot.rpc.failureText.c_str());
			result= 2;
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
	SetConsoleCtrlHandler(handleConsoleControl, TRUE);

	SpoutCapture capture(options.senderName);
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

	std::printf("reading Spout sender \"%s\"\n", options.senderName.c_str());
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

		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}

	std::printf("%d pictures with a readable frame index, %d without\n", readableFrames, unreadableFrames);
	std::printf("%d of the readable ones have the moving rectangle in its own color, opaque\n", rightColorFrames);
	return readableFrames > 0 && rightColorFrames == readableFrames ? 0 : 1;
}
} // namespace mikantap::app
