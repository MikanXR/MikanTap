#include "Commands.h"

#include "Recording.h"
#include "SpoutCapture.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>

using mikantap::app::SpoutCapture;

namespace
{
// A client may publish wider than a picture can be sent
constexpr int k_widestSender= 8192;

struct Buffer
{
	const char* suffix;
	std::unique_ptr<SpoutCapture> capture;
	StreamWriter writer;
	// The newest picture of this buffer, kept until the color buffer's next one
	std::vector<uint8_t> pixels;
	int width= 0;
	int height= 0;
	bool isOpen= false;
};

// Fits a picture to targetWidth by repeating or dropping samples, which is
// what a client rendering at that size would give for depth
void resample(std::vector<uint8_t>& pixels, int& width, int& height, int targetWidth)
{
	if (targetWidth <= 0 || targetWidth == width)
	{
		return;
	}

	const int targetHeight= (height * targetWidth / width) & ~1;
	std::vector<uint8_t> fitted(size_t(targetWidth) * size_t(targetHeight) * 4);

	for (int y= 0; y < targetHeight; y++)
	{
		const uint8_t* row= pixels.data() + size_t(y * height / targetHeight) * size_t(width) * 4;

		for (int x= 0; x < targetWidth; x++)
		{
			std::memcpy(fitted.data() + (size_t(y) * size_t(targetWidth) + size_t(x)) * 4,
						row + size_t(x * width / targetWidth) * 4, 4);
		}
	}

	pixels= std::move(fitted);
	width= targetWidth;
	height= targetHeight;
}
} // namespace

int runList()
{
	for (const std::string& name : SpoutCapture::listSenders())
	{
		std::printf("%s\n", name.c_str());
	}

	return 0;
}

int runRecord(const std::string& prefix, const std::string& outDir, int frames, int timeoutSeconds, int fitWidth)
{
	Buffer buffers[3];
	buffers[0].suffix= "color";
	buffers[1].suffix= "depth";
	buffers[2].suffix= "shadow";

	for (Buffer& buffer : buffers)
	{
		buffer.capture= std::make_unique<SpoutCapture>(prefix + "_" + buffer.suffix, k_widestSender);
	}

	const auto deadline= std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSeconds);
	int recorded= 0;

	while (recorded < frames && std::chrono::steady_clock::now() < deadline)
	{
		// Depth and shadow first, so the color picture that closes a frame is
		// never older than the two it is written with.
		for (int index= 2; index >= 0; index--)
		{
			Buffer& buffer= buffers[index];
			std::vector<uint8_t> pixels;
			int width= 0;
			int height= 0;

			if (!buffer.capture->capture(pixels, width, height))
			{
				continue;
			}

			resample(pixels, width, height, fitWidth);
			buffer.pixels= std::move(pixels);
			buffer.width= width;
			buffer.height= height;

			if (index != 0 || buffers[1].pixels.empty() || buffers[2].pixels.empty())
			{
				continue;
			}

			for (Buffer& written : buffers)
			{
				if (!written.isOpen)
				{
					const std::string path= outDir + "/" + written.suffix + ".rgba";

					if (!written.writer.open(path, written.width, written.height))
					{
						std::printf("cannot write %s\n", path.c_str());
						return 1;
					}

					written.isOpen= true;
					std::printf("%s: %dx%d\n", written.suffix, written.width, written.height);
				}

				if (!written.writer.append(written.pixels))
				{
					std::printf("the disk refused frame %d of %s\n", recorded, written.suffix);
					return 1;
				}
			}

			recorded++;
		}

		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}

	for (Buffer& buffer : buffers)
	{
		buffer.writer.close();
		std::printf("%s: %s\n", buffer.suffix, mikantap::app::describeCaptureState(buffer.capture->getStatus().state));
	}

	std::printf("recorded %d of %d frames\n", recorded, frames);
	return recorded == frames ? 0 : 1;
}
