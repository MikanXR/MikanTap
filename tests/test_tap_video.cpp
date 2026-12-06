#include "Check.h"
#include "InMemorySignaling.h"
#include "RgbaTestPicture.h"
#include "TapVideo.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace mikantap;

// A picture sender and a picture receiver in one process, met through a lobby
// that lives in the process, over the machine's own addresses with no servers.
// The pictures cross Microsoft's software encoder and decoder on the way.

namespace
{
constexpr int k_fps= 60;
constexpr int k_connectTimeoutMs= 20000;
constexpr int k_pictureTimeoutMs= 10000;
constexpr int k_messageTimeoutMs= 5000;

constexpr int k_firstWidth= 1280;
constexpr int k_firstHeight= 720;
constexpr int k_secondWidth= 960;
constexpr int k_secondHeight= 540;
constexpr uint32_t k_firstPictures= 180;
constexpr uint32_t k_secondPictures= 120;

// How far inside a part of the picture a pixel has to be before it is
// checked. A codec smears edges over a block or so, and the rectangle moves.
constexpr int k_interiorMargin= 24;
constexpr int k_alphaBound= 12;
constexpr int k_colorBound= 24;

struct Receiver
{
	std::mutex mutex;
	std::string lobbyCode;
	std::string tapName;
	std::vector<std::string> messages;
	std::unique_ptr<TapReceiver> tap;
};

struct Sender
{
	std::mutex mutex;
	std::vector<std::string> messages;
	std::unique_ptr<TapSender> tap;
};

// What the checks over every received picture add up to
struct PictureTally
{
	int pictures= 0;
	int firstSizePictures= 0;
	int secondSizePictures= 0;
	int worstOpaqueAlpha= 0;
	int worstBandAlpha= 0;
	int worstClearAlpha= 0;
	int worstColor= 0;
	bool isOrdered= true;
	bool hasLast= false;
	uint32_t lastFrameIndex= 0;
};

TestPictureArea inset(const TestPictureArea& area, int margin)
{
	return TestPictureArea{area.left + margin, area.top + margin, area.right - margin, area.bottom - margin};
}

// The worst distance from the wanted alpha, and from the wanted color when
// there is one, over an area of a received picture.
void measureArea(const RgbaPicture& picture, const TestPictureArea& area, int alpha, const uint8_t* color,
				 int& worstAlpha, int& worstColor)
{
	for (int y= std::max(0, area.top); y < std::min(picture.height, area.bottom); y++)
	{
		for (int x= std::max(0, area.left); x < std::min(picture.width, area.right); x++)
		{
			const uint8_t* pixel= picture.pixels.data() + (size_t(y) * picture.width + size_t(x)) * 4;

			worstAlpha= std::max(worstAlpha, std::abs(int(pixel[3]) - alpha));

			if (color != nullptr)
			{
				for (int channel= 0; channel < 3; channel++)
				{
					worstColor= std::max(worstColor, std::abs(int(pixel[channel]) - int(color[channel])));
				}
			}
		}
	}
}

void checkPicture(const RgbaPicture& picture, PictureTally& tally)
{
	tally.pictures++;

	if (tally.hasLast && int32_t(picture.frameIndex - tally.lastFrameIndex) <= 0)
	{
		tally.isOrdered= false;
	}

	tally.hasLast= true;
	tally.lastFrameIndex= picture.frameIndex;

	// The sender numbers pictures from 0, so the index says which size the
	// picture was sent at.
	const bool isFirstSize= picture.frameIndex < k_firstPictures;
	const int width= isFirstSize ? k_firstWidth : k_secondWidth;
	const int height= isFirstSize ? k_firstHeight : k_secondHeight;

	CHECK(picture.width == width && picture.height == height);
	CHECK(picture.pixels.size() == size_t(picture.width) * size_t(picture.height) * 4);

	if (picture.width != width || picture.height != height
		|| picture.pixels.size() != size_t(width) * size_t(height) * 4)
	{
		return;
	}

	(isFirstSize ? tally.firstSizePictures : tally.secondSizePictures)++;

	// The blocks in the picture spell the index the link carried beside it.
	CHECK(readRgbaTestPictureFrameIndex(picture.pixels.data(), width, height, width * 4)
		  == int(picture.frameIndex & 0xFFFFu));

	const RgbaTestPictureLayout layout= getRgbaTestPictureLayout(picture.frameIndex, width, height);
	int unusedColor= 0;

	measureArea(picture, inset(layout.rectangle, k_interiorMargin), 255, layout.rectangleColor, tally.worstOpaqueAlpha,
				tally.worstColor);
	measureArea(picture, inset(layout.band, k_interiorMargin), k_testPictureBandAlpha, nullptr, tally.worstBandAlpha,
				unusedColor);

	// Two stretches with nothing in them: between the blocks and the
	// rectangle's rows, and below the band.
	const TestPictureArea aboveRectangle{0, layout.blocks.bottom, width, layout.rectangle.top};
	const TestPictureArea belowBand{0, layout.band.bottom, width, height};

	measureArea(picture, inset(aboveRectangle, k_interiorMargin), 0, nullptr, tally.worstClearAlpha, unusedColor);
	measureArea(picture, inset(belowBand, k_interiorMargin), 0, nullptr, tally.worstClearAlpha, unusedColor);
}

// Submits pictures at the frame rate, taking and checking whatever the
// receiver has after each one.
void sendPictures(Sender& sender, Receiver& receiver, uint32_t firstIndex, uint32_t count, int width, int height,
				  PictureTally& tally)
{
	std::vector<uint8_t> pixels;
	RgbaPicture received;
	const auto start= std::chrono::steady_clock::now();

	for (uint32_t offset= 0; offset < count; offset++)
	{
		std::this_thread::sleep_until(start + std::chrono::microseconds(int64_t(offset) * 1000000 / k_fps));

		generateRgbaTestPicture(firstIndex + offset, width, height, pixels);

		RgbaPictureView view;
		view.pixels= pixels.data();
		view.width= width;
		view.height= height;
		view.strideBytes= width * 4;
		sender.tap->submitPicture(view);

		if (receiver.tap->takeNewestPicture(tally.hasLast, tally.lastFrameIndex, received))
		{
			checkPicture(received, tally);
		}
	}
}

void testPictures()
{
	std::printf("pictures at two sizes, a message each way\n");

	InMemorySignalingHub hub;
	Receiver receiver;
	Sender sender;

	LinkSettings linkSettings;
	linkSettings.useLobbyIceServers= false;
	linkSettings.startKbps= 4000;
	linkSettings.displayName= "editor";

	TapReceiver::Callbacks receiverCallbacks;

	receiverCallbacks.onLobbyReady= [&receiver](const std::string& code)
	{
		std::lock_guard<std::mutex> lock(receiver.mutex);
		receiver.lobbyCode= code;
	};

	receiverCallbacks.onTapWaiting= [&receiver](const std::string& displayName)
	{
		{
			std::lock_guard<std::mutex> lock(receiver.mutex);
			receiver.tapName= displayName;
		}

		// Answering from inside the callback has to work.
		receiver.tap->accept();
	};

	receiverCallbacks.onMessage= [&receiver](const std::string& message)
	{
		std::lock_guard<std::mutex> lock(receiver.mutex);
		receiver.messages.push_back(message);
	};

	receiver.tap= TapReceiver::create(hub.createMember(), linkSettings, std::move(receiverCallbacks));

	std::string lobbyCode;

	CHECK(waitFor(
		[&]
		{
			std::lock_guard<std::mutex> lock(receiver.mutex);
			lobbyCode= receiver.lobbyCode;
			return !lobbyCode.empty();
		},
		5000));

	// Nothing has arrived, so there is nothing to take.
	RgbaPicture picture;
	CHECK(!receiver.tap->takeNewestPicture(false, 0, picture));

	TapSenderSettings senderSettings;
	senderSettings.link= linkSettings;
	senderSettings.link.displayName= "tap";
	senderSettings.encoderName= "mf-soft";
	senderSettings.fps= k_fps;

	TapSender::Callbacks senderCallbacks;

	senderCallbacks.onMessage= [&sender](const std::string& message)
	{
		std::lock_guard<std::mutex> lock(sender.mutex);
		sender.messages.push_back(message);
	};

	sender.tap= TapSender::create(hub.createMember(), lobbyCode, senderSettings, std::move(senderCallbacks));

	CHECK(waitFor([&] { return sender.tap->getStats().link.state == LinkState::connected; }, k_connectTimeoutMs));
	CHECK(waitFor([&] { return receiver.tap->getStats().link.state == LinkState::connected; }, k_connectTimeoutMs));

	{
		std::lock_guard<std::mutex> lock(receiver.mutex);
		CHECK(receiver.tapName == "tap");
	}

	// No encoder is opened until the first picture gives its size.
	CHECK(sender.tap->getStats().encoderDescription.empty());

	PictureTally tally;

	sendPictures(sender, receiver, 0, k_firstPictures, k_firstWidth, k_firstHeight, tally);

	{
		const TapSenderStats stats= sender.tap->getStats();

		std::printf("  encoder: %s\n", stats.encoderDescription.c_str());
		CHECK(!stats.encoderDescription.empty());
		CHECK(stats.encoderError.empty());
		CHECK(stats.encodeMs > 0.0);
		CHECK(stats.pictureWidth == k_firstWidth && stats.pictureHeight == k_firstHeight);
		CHECK(stats.link.framesSent > 0);
	}

	CHECK(tally.firstSizePictures > 0);

	// A message each way, while pictures are flowing.
	CHECK(sender.tap->sendMessage("from the tap"));
	CHECK(receiver.tap->sendMessage("from the editor"));

	sendPictures(sender, receiver, k_firstPictures, k_secondPictures, k_secondWidth, k_secondHeight, tally);

	// The last pictures are still on their way when the sending stops.
	CHECK(waitFor(
		[&]
		{
			if (receiver.tap->takeNewestPicture(tally.hasLast, tally.lastFrameIndex, picture))
			{
				checkPicture(picture, tally);
			}

			return tally.secondSizePictures > 0;
		},
		k_pictureTimeoutMs));

	CHECK(waitFor(
		[&]
		{
			std::lock_guard<std::mutex> lock(receiver.mutex);
			return !receiver.messages.empty();
		},
		k_messageTimeoutMs));
	CHECK(waitFor(
		[&]
		{
			std::lock_guard<std::mutex> lock(sender.mutex);
			return !sender.messages.empty();
		},
		k_messageTimeoutMs));

	{
		std::lock_guard<std::mutex> lock(receiver.mutex);
		CHECK(receiver.messages == std::vector<std::string>{"from the tap"});
	}

	{
		std::lock_guard<std::mutex> lock(sender.mutex);
		CHECK(sender.messages == std::vector<std::string>{"from the editor"});
	}

	// Taking again with the last index in hand gives nothing new.
	CHECK(!receiver.tap->takeNewestPicture(true, tally.lastFrameIndex, picture));
	// Taking with no index in hand gives the newest again.
	CHECK(receiver.tap->takeNewestPicture(false, 0, picture));
	CHECK(picture.frameIndex == tally.lastFrameIndex);
	CHECK(picture.width == k_secondWidth && picture.height == k_secondHeight);

	const TapReceiverStats receiverStats= receiver.tap->getStats();
	const TapSenderStats senderStats= sender.tap->getStats();

	std::printf("  %d pictures taken: %d at %dx%d, %d at %dx%d\n", tally.pictures, tally.firstSizePictures,
				k_firstWidth, k_firstHeight, tally.secondSizePictures, k_secondWidth, k_secondHeight);
	std::printf("  worst error: alpha %d opaque, %d band, %d clear; color %d\n", tally.worstOpaqueAlpha,
				tally.worstBandAlpha, tally.worstClearAlpha, tally.worstColor);
	std::printf("  encode %.2f ms, decode %.2f ms, %llu frames refused by the decoder, %llu unshowable\n",
				senderStats.encodeMs, receiverStats.decodeMs, (unsigned long long)receiverStats.decodeErrors,
				(unsigned long long)receiverStats.link.framesUnshowable);

	CHECK(tally.isOrdered);
	CHECK(tally.worstOpaqueAlpha <= k_alphaBound);
	CHECK(tally.worstBandAlpha <= k_alphaBound);
	CHECK(tally.worstClearAlpha <= k_alphaBound);
	CHECK(tally.worstColor <= k_colorBound);

	CHECK(receiverStats.decodeMs > 0.0);
	CHECK(receiverStats.decodeErrors == 0);
	CHECK(receiverStats.pictureWidth == k_secondWidth && receiverStats.pictureHeight == k_secondHeight);
	CHECK(receiverStats.link.framesReceived > 0);
	CHECK(senderStats.pictureWidth == k_secondWidth && senderStats.pictureHeight == k_secondHeight);
	CHECK(senderStats.encoderError.empty());

	// Closing ends both, and destroying them afterwards does not hang.
	sender.tap->close();
	receiver.tap->close();
	CHECK(waitFor([&] { return sender.tap->getStats().link.state == LinkState::ended; }, 10000));
	CHECK(waitFor([&] { return receiver.tap->getStats().link.state == LinkState::ended; }, 10000));
	CHECK(!sender.tap->sendMessage("too late"));
}

// An encoder nobody has is reported, and submitting pictures stays harmless.
void testNoEncoder()
{
	std::printf("no encoder\n");

	InMemorySignalingHub hub;
	Receiver receiver;
	Sender sender;

	LinkSettings linkSettings;
	linkSettings.useLobbyIceServers= false;

	TapReceiver::Callbacks receiverCallbacks;

	receiverCallbacks.onLobbyReady= [&receiver](const std::string& code)
	{
		std::lock_guard<std::mutex> lock(receiver.mutex);
		receiver.lobbyCode= code;
	};
	receiverCallbacks.onTapWaiting= [&receiver](const std::string&) { receiver.tap->accept(); };

	receiver.tap= TapReceiver::create(hub.createMember(), linkSettings, std::move(receiverCallbacks));

	std::string lobbyCode;

	CHECK(waitFor(
		[&]
		{
			std::lock_guard<std::mutex> lock(receiver.mutex);
			lobbyCode= receiver.lobbyCode;
			return !lobbyCode.empty();
		},
		5000));

	TapSenderSettings senderSettings;
	senderSettings.link= linkSettings;
	senderSettings.encoderName= "no-such-encoder";

	sender.tap= TapSender::create(hub.createMember(), lobbyCode, senderSettings, TapSender::Callbacks());

	CHECK(waitFor([&] { return sender.tap->getStats().link.state == LinkState::connected; }, k_connectTimeoutMs));

	std::vector<uint8_t> pixels;
	generateRgbaTestPicture(0, 640, 360, pixels);

	RgbaPictureView view;
	view.pixels= pixels.data();
	view.width= 640;
	view.height= 360;
	view.strideBytes= 640 * 4;

	for (int index= 0; index < 5; index++)
	{
		sender.tap->submitPicture(view);
	}

	const TapSenderStats stats= sender.tap->getStats();

	std::printf("  encoder error: %s\n", stats.encoderError.c_str());
	CHECK(!stats.encoderError.empty());
	CHECK(stats.encoderDescription.empty());
	CHECK(stats.link.framesSent == 0);

	// Destroyed while still connected, without closing first.
}
} // namespace

int main()
{
	testPictures();
	testNoEncoder();
	return finishTests("test_tap_video");
}
