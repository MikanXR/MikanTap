#include "Check.h"
#include "CaptureSource.h"
#include "GpuAtlas.h"
#include "PatternSender.h"
#include "RgbaTestPicture.h"
#include "TapVideo.h"

#include <CoreFoundation/CoreFoundation.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// The capture of Syphon servers, against servers this test publishes itself: a
// server is found by its own name and by its name in full, and listed, its
// pictures arrive whole, and a client's color, depth and shadow come out as
// the three that were published together. Each is tried reading into memory
// and reading into textures on the graphics card. Passed over on a machine
// with no Metal device.

using namespace mikantap;
using namespace mikantap::app;

namespace
{
constexpr int k_width= 640;
constexpr int k_height= 360;
constexpr int k_timeoutMs= 5000;

// A name no other run of this test has, so two runs do not read each other
std::string makeName(const char* stem)
{
	return std::string(stem) + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
}

// Tries isDone until it is, with the main run loop turning between tries:
// Syphon hears of servers there.
template <typename IsDone>
bool waitFor(IsDone isDone, int timeoutMs)
{
	const auto deadline= std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

	while (std::chrono::steady_clock::now() < deadline)
	{
		if (isDone())
		{
			return true;
		}

		// A run loop with nothing to wait on returns at once.
		if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false) == kCFRunLoopRunFinished)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}

	return false;
}

// What reads the tests' textures back, where a capture is made on the graphics card
struct Card
{
	std::unique_ptr<GpuContext> context;
	std::unique_ptr<GpuAtlas> pass;
};

// The pixels of a captured buffer, read back from its texture where there is one
bool takePixels(const Card* card, GpuTexture* texture, std::vector<uint8_t>& inOutPixels)
{
	if (card == nullptr)
	{
		return !inOutPixels.empty();
	}

	int width= 0;
	int height= 0;
	std::string error;

	return inOutPixels.empty() && texture != nullptr
		   && card->pass->readPreview(texture, texture->width, inOutPixels, width, height, error);
}

// The name the server of this name is listed under, which has the program's
// name ahead of it. Empty when it is not listed.
std::string findListedName(const std::string& serverName)
{
	const std::string ending= ": " + serverName;

	for (const std::string& listed : listSenders())
	{
		if (listed.size() > ending.size() && listed.compare(listed.size() - ending.size(), ending.size(), ending) == 0)
		{
			return listed;
		}
	}

	return std::string();
}

void testOneServer(const Card* card)
{
	std::printf("one server, %s\n", card ? "into a texture" : "into memory");

	const std::string name= makeName("MikanTapTestServer");
	std::string error;
	const std::unique_ptr<PatternSender> sender= PatternSender::create({PatternServer{name, k_width, k_height}}, error);

	CHECK(sender != nullptr);

	if (!sender)
	{
		return;
	}

	const std::unique_ptr<CaptureSource> source= makeSenderSource(name, card ? card->context.get() : nullptr);
	CapturedFrame frame;
	std::vector<uint8_t> picture;
	uint32_t published= 0;
	int captured= 0;
	int wrong= 0;
	int lastIndex= -1;

	const bool hasArrived= waitFor(
		[&]
		{
			generateRgbaTestPicture(published, k_width, k_height, picture);
			sender->publish({picture.data()});
			published++;

			if (!source->capture(frame))
			{
				return false;
			}

			CHECK(takePixels(card, frame.colorTexture, frame.color));

			const int index=
				readRgbaTestPictureFrameIndex(frame.color.data(), frame.width, frame.height, frame.width * 4);
			std::vector<uint8_t> expected;

			captured++;
			CHECK(frame.width == k_width && frame.height == k_height);
			CHECK(index > lastIndex);
			lastIndex= index;

			if (index >= 0)
			{
				generateRgbaTestPicture(uint32_t(index), k_width, k_height, expected);
				wrong+= expected == frame.color ? 0 : 1;
			}
			else
			{
				wrong++;
			}

			return captured >= 20;
		},
		k_timeoutMs);

	const std::string listedName= findListedName(name);

	std::printf("  %u published, %d captured, %d wrong, listed as \"%s\", state: %s\n", published, captured, wrong,
				listedName.c_str(), describeCaptureState(source->getStatus().state));
	CHECK(hasArrived);
	CHECK(wrong == 0);
	CHECK(!listedName.empty());
	CHECK(source->getStatus().state == CaptureState::capturing);
	CHECK(source->getStatus().width == k_width);

	// The same server by its name in full
	const std::unique_ptr<CaptureSource> byFullName= makeSenderSource(listedName);
	CapturedFrame fullNameFrame;

	CHECK(waitFor(
		[&]
		{
			sender->publish({picture.data()});
			return byFullName->capture(fullNameFrame);
		},
		k_timeoutMs));
	CHECK(fullNameFrame.width == k_width && fullNameFrame.color == picture);
}

void testNoServer()
{
	std::printf("no server of the name\n");

	const std::unique_ptr<CaptureSource> source= makeSenderSource(makeName("MikanTapNoSuchServer"));
	CapturedFrame frame;

	CHECK(!waitFor([&] { return source->capture(frame); }, 200));
	CHECK(source->getStatus().state == CaptureState::noSender);
}

// Depth and shadow that say which frame they are of: every pixel holds the
// frame's index, and is opaque
void fillWithIndex(std::vector<uint8_t>& pixels, int width, int height, uint32_t index)
{
	pixels.resize(size_t(width) * size_t(height) * 4);

	for (size_t offset= 0; offset < pixels.size(); offset+= 4)
	{
		pixels[offset]= uint8_t(index);
		pixels[offset + 1]= uint8_t(index >> 8);
		pixels[offset + 2]= uint8_t(index >> 16);
		pixels[offset + 3]= 255;
	}
}

uint32_t readIndex(const std::vector<uint8_t>& pixels)
{
	return pixels.size() >= 4 ? uint32_t(pixels[0]) | uint32_t(pixels[1]) << 8 | uint32_t(pixels[2]) << 16
							  : 0xFFFFFFFFu;
}

void testClientServers(const Card* card)
{
	std::printf("a client's three servers, %s\n", card ? "into textures" : "into memory");

	ClientTarget target;

	target.clientId= makeName("MikanTapTestClient");
	target.cameraId= 3;
	target.hasDepth= true;
	target.hasShadow= true;

	const std::string prefix= target.getSenderPrefix();
	const int auxWidth= k_width / 2;
	const int auxHeight= k_height / 2;
	std::string error;
	const std::unique_ptr<PatternSender> sender=
		PatternSender::create({PatternServer{prefix + "_color", k_width, k_height},
							   PatternServer{prefix + "_depth", auxWidth, auxHeight},
							   PatternServer{prefix + "_shadow", auxWidth, auxHeight}},
							  error);

	CHECK(sender != nullptr);

	if (!sender)
	{
		return;
	}

	const std::unique_ptr<CaptureSource> source= makeClientSource(target, card ? card->context.get() : nullptr);
	CapturedFrame frame;
	std::vector<uint8_t> color;
	std::vector<uint8_t> depth;
	std::vector<uint8_t> shadow;
	// Indices that do not start at zero, as a client's do not
	uint32_t next= 5000;
	int captured= 0;
	int mismatched= 0;

	// A Syphon server tells no index, so the source is read on the client's word.
	CHECK(!source->tellsPublishedIndex());

	const bool hasArrived= waitFor(
		[&]
		{
			// The three are published, and then read as a client's are once it
			// says it has published: each must be the frame that just went out.
			const uint32_t index= next++;

			generateRgbaTestPicture(index, k_width, k_height, color);
			fillWithIndex(depth, auxWidth, auxHeight, index);
			fillWithIndex(shadow, auxWidth, auxHeight, index);
			sender->publish({color.data(), depth.data(), shadow.data()});

			// Until all three servers are found there is no whole set to hold
			// to this.
			if (!source->capture(frame) || frame.depthWidth == 0 || frame.shadowWidth == 0)
			{
				return false;
			}

			captured++;
			CHECK(takePixels(card, frame.colorTexture, frame.color));
			CHECK(takePixels(card, frame.depthTexture, frame.depth));
			CHECK(takePixels(card, frame.shadowTexture, frame.shadow));
			CHECK(frame.depthWidth == auxWidth && frame.shadowHeight == auxHeight);

			const int colorIndex=
				readRgbaTestPictureFrameIndex(frame.color.data(), frame.width, frame.height, frame.width * 4);

			if (readIndex(frame.depth) != index || readIndex(frame.shadow) != index || colorIndex != int(index & 0xFFFF))
			{
				mismatched++;
			}

			return captured >= 20;
		},
		k_timeoutMs);

	std::printf("  %u published, %d captured, %d sets of more than one frame\n", next - 5000, captured, mismatched);
	CHECK(hasArrived);
	CHECK(mismatched == 0);
}
} // namespace

int main()
{
	// With no Metal device there is nothing to publish with.
	{
		std::string error;
		const std::unique_ptr<PatternSender> probe=
			PatternSender::create({PatternServer{makeName("MikanTapProbe"), 64, 64}}, error);

		if (!probe)
		{
			std::printf("passed over: %s\n", error.c_str());
			return 0;
		}
	}

	testOneServer(nullptr);
	testNoServer();
	testClientServers(nullptr);

	// Again into textures on the graphics card
	Card card;
	std::string error;

	card.context= GpuContext::create(GpuAdapter::hardware, error);

	if (card.context)
	{
		card.pass= GpuAtlas::create(*card.context, error);
	}

	if (card.pass)
	{
		std::printf("device: %s\n", card.context->describe().c_str());
		testOneServer(&card);
		testClientServers(&card);
	}
	else
	{
		std::printf("no graphics device (%s): reading into textures was not tested\n", error.c_str());
	}

	return finishTests("test_syphon_capture");
}
