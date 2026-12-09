#include "Check.h"
#include "CaptureSource.h"
#include "GpuAtlas.h"
#include "PatternSender.h"
#include "RgbaTestPicture.h"
#include "TapVideo.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// The capture of PipeWire video nodes, against nodes this test publishes itself:
// a node is found by name and listed, its pictures arrive whole and in either
// byte order, and a client's color, depth and shadow come out as the three that
// were published together. Each is tried reading into memory and reading into
// textures on a graphics device. Passed over on a machine with no PipeWire
// daemon.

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

// What reads the tests' textures back, where a capture is made on a graphics device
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

void testOneNode(const Card* card, bool isBgra)
{
	std::printf("one node, %s, %s\n", isBgra ? "blue first" : "red first", card ? "into a texture" : "into memory");

	const std::string name= makeName("MikanTapTestNode");
	std::string error;
	const std::unique_ptr<PatternSender> sender=
		PatternSender::create({PatternNode{name, k_width, k_height, isBgra}}, error);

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
	bool isListed= false;

	// A frame goes out only once the capture has linked itself and is reading.
	const bool hasArrived= waitFor(
		[&]
		{
			generateRgbaTestPicture(published, k_width, k_height, picture);
			published+= sender->publish({picture.data()}, int64_t(published)) > 0 ? 1 : 0;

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

	for (const std::string& listed : listSenders())
	{
		isListed= isListed || listed == name;
	}

	std::printf("  %u published, %d captured, %d wrong, state: %s\n", published, captured, wrong,
				describeCaptureState(source->getStatus().state));
	CHECK(hasArrived);
	CHECK(wrong == 0);
	CHECK(isListed);
	CHECK(source->getStatus().state == CaptureState::capturing);
	CHECK(source->getStatus().width == k_width);
}

void testNoNode()
{
	std::printf("no node of the name\n");

	const std::unique_ptr<CaptureSource> source= makeSenderSource(makeName("MikanTapNoSuchNode"));
	CapturedFrame frame;

	for (int tries= 0; tries < 20; tries++)
	{
		CHECK(!source->capture(frame));
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}

	CHECK(source->getStatus().state == CaptureState::noSender);
}

// Depth and shadow that say which frame they are of: every pixel holds the
// frame's index
void fillWithIndex(std::vector<uint8_t>& pixels, int width, int height, uint32_t index)
{
	pixels.resize(size_t(width) * size_t(height) * 4);

	for (size_t offset= 0; offset < pixels.size(); offset+= 4)
	{
		std::memcpy(pixels.data() + offset, &index, 4);
	}
}

void testClientNodes(const Card* card)
{
	std::printf("a client's three nodes, %s\n", card ? "into textures" : "into memory");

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
		PatternSender::create({PatternNode{prefix + "_color", k_width, k_height, true},
							   PatternNode{prefix + "_depth", auxWidth, auxHeight, false},
							   PatternNode{prefix + "_shadow", auxWidth, auxHeight, false}},
							  error);

	CHECK(sender != nullptr);

	if (!sender)
	{
		return;
	}

	int wakes= 0;
	std::mutex wakeMutex;
	const std::unique_ptr<CaptureSource> source= makeClientSource(target, card ? card->context.get() : nullptr,
																  [&]
																  {
																	  std::lock_guard<std::mutex> lock(wakeMutex);
																	  wakes++;
																  });
	CapturedFrame frame;
	std::vector<uint8_t> color;
	std::vector<uint8_t> depth;
	std::vector<uint8_t> shadow;
	// Indices that do not start at zero, as a client's do not
	uint32_t next= 5000;
	int captured= 0;
	int mismatched= 0;
	int64_t lastPublished= -1;

	CHECK(source->tellsPublishedIndex());

	const bool hasArrived= waitFor(
		[&]
		{
			// Nothing goes out until all three are being read, so that no set
			// starts with a part missing.
			if (sender->countStreaming() == 3)
			{
				generateRgbaTestPicture(next, k_width, k_height, color);
				fillWithIndex(depth, auxWidth, auxHeight, next);
				fillWithIndex(shadow, auxWidth, auxHeight, next);
				next+= sender->publish({color.data(), depth.data(), shadow.data()}, int64_t(next)) == 3 ? 1 : 0;
			}

			if (!source->capture(frame))
			{
				return false;
			}

			uint32_t depthIndex= 0;
			uint32_t shadowIndex= 0;

			captured++;
			CHECK(takePixels(card, frame.colorTexture, frame.color));
			CHECK(takePixels(card, frame.depthTexture, frame.depth));
			CHECK(takePixels(card, frame.shadowTexture, frame.shadow));
			CHECK(frame.depthWidth == auxWidth && frame.shadowHeight == auxHeight);
			CHECK(frame.publishedIndex > lastPublished);
			lastPublished= frame.publishedIndex;

			if (frame.depth.size() >= 4 && frame.shadow.size() >= 4)
			{
				std::memcpy(&depthIndex, frame.depth.data(), 4);
				std::memcpy(&shadowIndex, frame.shadow.data(), 4);
			}

			const int colorIndex=
				readRgbaTestPictureFrameIndex(frame.color.data(), frame.width, frame.height, frame.width * 4);

			if (int64_t(depthIndex) != frame.publishedIndex || int64_t(shadowIndex) != frame.publishedIndex
				|| colorIndex != int(frame.publishedIndex & 0xFFFF))
			{
				mismatched++;
			}

			return captured >= 20;
		},
		k_timeoutMs);

	std::printf("  %u published, %d captured, %d sets of more than one frame, %d wakes\n", next - 5000, captured,
				mismatched, wakes);
	CHECK(hasArrived);
	CHECK(mismatched == 0);
	CHECK(wakes > 0);
}
} // namespace

int main()
{
	// With no daemon there is nothing to test against. A build machine has none.
	{
		std::string error;
		const std::unique_ptr<PatternSender> probe=
			PatternSender::create({PatternNode{makeName("MikanTapProbe"), 64, 64, false}}, error);

		if (!probe)
		{
			std::printf("passed over: %s\n", error.c_str());
			return 0;
		}
	}

	testOneNode(nullptr, false);
	testOneNode(nullptr, true);
	testNoNode();
	testClientNodes(nullptr);

	// Again into textures, on a graphics card or on the software rasterizer
	Card card;
	std::string error;

	card.context= GpuContext::create(GpuAdapter::hardware, error);

	if (!card.context)
	{
		card.context= GpuContext::create(GpuAdapter::software, error);
	}

	if (card.context)
	{
		card.pass= GpuAtlas::create(*card.context, error);
	}

	if (card.pass)
	{
		std::printf("device: %s\n", card.context->describe().c_str());
		testOneNode(&card, false);
		testOneNode(&card, true);
		testClientNodes(&card);
	}
	else
	{
		std::printf("no graphics device (%s): reading into textures was not tested\n", error.c_str());
	}

	return finishTests("test_pipewire_capture");
}
