#include "Check.h"
#include "H264Bitstream.h"
#include "VideoCodec.h"

#if defined(__APPLE__)
#include "GpuAtlas.h"

#include <CoreVideo/CoreVideo.h>

#include <cstring>
#elif !defined(_WIN32)
#include "GlCommon.h"
#include "GpuAtlas.h"
#endif

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

// Every encoder this platform names, each through the decoder: the frames come
// out in order under the indices they went in with, a keyframe comes when one
// is asked for and carries its parameter sets, the stream goes on through a
// change of bitrate, and the picture is the one that went in. An encoder this
// machine has no hardware for is passed over. On Linux the hardware encoders
// are tried again with each frame given as a texture on the encoder's card.
// On macOS the encoders are VideoToolbox's, on the card and on the processor,
// and the one on the card is tried again with each frame given as the frame
// the atlas pass draws.

namespace
{
constexpr int k_width= 1280;
constexpr int k_height= 720;
constexpr int k_frames= 90;
constexpr int k_keyframeAt= 30;
constexpr int k_rateChangeAt= 50;
// A frame index that is not a count from zero, as a tap's are after a while
constexpr uint32_t k_firstIndex= 1000;

// A gray ramp that moves a little each frame, under a blue difference that
// changes across the picture and a red difference that changes down it, so a
// picture whose two chroma channels changed places does not pass
void drawFrame(std::vector<uint8_t>& nv12, int frame)
{
	nv12.resize(size_t(k_width) * k_height * 3 / 2);

	for (int row= 0; row < k_height; row++)
	{
		for (int column= 0; column < k_width; column++)
		{
			nv12[size_t(row) * k_width + column]= uint8_t(16 + ((column / 8 + row / 8 + frame) % 200));
		}
	}

	uint8_t* chroma= nv12.data() + size_t(k_width) * k_height;

	for (int row= 0; row < k_height / 2; row++)
	{
		for (int column= 0; column < k_width / 2; column++)
		{
			chroma[size_t(row) * k_width + size_t(column) * 2]= uint8_t(96 + (column / 16) % 64);
			chroma[size_t(row) * k_width + size_t(column) * 2 + 1]= uint8_t(160 - (row / 16) % 64);
		}
	}
}

// The mean difference of two pictures, in code values: the larger of the
// luma planes' and the chroma planes'
double meanDifference(const std::vector<uint8_t>& nv12, const DecodedFrame& decoded)
{
	uint64_t lumaSum= 0;
	uint64_t chromaSum= 0;
	const size_t lumaCount= size_t(k_width) * k_height;
	const size_t chromaCount= lumaCount / 2;

	if (decoded.luma.size() < lumaCount || decoded.chroma.size() < chromaCount)
	{
		return 255.0;
	}

	for (size_t index= 0; index < lumaCount; index++)
	{
		const int difference= int(nv12[index]) - int(decoded.luma[index]);
		lumaSum+= uint64_t(difference < 0 ? -difference : difference);
	}

	for (size_t index= 0; index < chromaCount; index++)
	{
		const int difference= int(nv12[lumaCount + index]) - int(decoded.chroma[index]);
		chromaSum+= uint64_t(difference < 0 ? -difference : difference);
	}

	return std::max(double(lumaSum) / double(lumaCount), double(chromaSum) / double(chromaCount));
}

#ifdef __APPLE__
// Apple's PCI vendor id
constexpr uint32_t k_appleVendorId= 0x106B;

// A frame's two planes filled from NV12 bytes, through the memory the card
// and the encoder share
void fillFrame(mikantap::GpuTexture* frame, const std::vector<uint8_t>& nv12)
{
	CVPixelBufferRef buffer= static_cast<CVPixelBufferRef>(frame->texture);
	const uint8_t* source= nv12.data();

	CVPixelBufferLockBaseAddress(buffer, 0);

	for (size_t plane= 0; plane < 2; plane++)
	{
		auto* out= static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(buffer, plane));
		const size_t pitch= CVPixelBufferGetBytesPerRowOfPlane(buffer, plane);
		const size_t rows= plane == 0 ? size_t(k_height) : size_t(k_height) / 2;

		// A chroma row is as many bytes as a luma row.
		for (size_t row= 0; row < rows; row++)
		{
			std::memcpy(out + row * pitch, source, size_t(k_width));
			source+= k_width;
		}
	}

	CVPixelBufferUnlockBaseAddress(buffer, 0);
}
#endif

// textureVendors names the makers, by PCI vendor id, of the cards to give the
// frames as textures on: the first of them this machine has is used. Empty
// gives the frames from memory. A Mac has one card, which any maker named gives.
void testEncoder(const std::string& name, const std::string& rateMode, bool isRequired,
				 const std::vector<uint32_t>& textureVendors= {})
{
	std::printf("%s%s%s\n", name.c_str(), rateMode == "cbr" ? "" : (" " + rateMode).c_str(),
				textureVendors.empty() ? "" : ", frames as textures");

	std::string error;
	EncoderSettings settings;

	settings.width= k_width;
	settings.height= k_height;
	settings.fps= 60;
	settings.bitrateKbps= 4000;
	settings.rateMode= rateMode;

#if defined(__APPLE__)
	// The card and the frame outlive the encoder that is opened on them.
	std::unique_ptr<mikantap::GpuContext> card;
	std::unique_ptr<mikantap::GpuFrameSurface> surface;

	if (!textureVendors.empty())
	{
		card= mikantap::GpuContext::create(mikantap::GpuAdapter::hardware, error);

		if (card)
		{
			surface= mikantap::GpuFrameSurface::create(*card, k_width, k_height, error);
		}

		if (!surface)
		{
			std::printf("  no such card on this machine: %s\n", error.c_str());
			return;
		}

		std::printf("  card: %s\n", card->describe().c_str());
		settings.device= card->getDevice();
	}
#elif !defined(_WIN32)
	// The card outlives the encoder that is opened on it.
	std::unique_ptr<mikantap::GpuContext> card;
	mikantap::GpuTexture texture;

	for (const uint32_t vendor : textureVendors)
	{
		if (!card)
		{
			card= mikantap::GpuContext::createOnVendor(vendor, error);
		}
	}

	if (!textureVendors.empty() && !card)
	{
		std::printf("  no such card on this machine: %s\n", error.c_str());
		return;
	}

	if (card)
	{
		const mikantap::GpuScope scope(*card);

		std::printf("  card: %s\n", card->describe().c_str());
		glGenTextures(1, &texture.name);
		glBindTexture(GL_TEXTURE_2D, texture.name);
		glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, k_width, k_height * 3 / 2);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glBindTexture(GL_TEXTURE_2D, 0);
		texture.width= k_width;
		texture.height= k_height * 3 / 2;
		settings.device= card->getDevice();
	}
#else
	(void)textureVendors;
#endif

	std::unique_ptr<VideoEncoder> encoder= createVideoEncoder(name, error);

	if (!encoder || !encoder->open(settings, error))
	{
		std::printf("  not on this machine: %s\n", error.c_str());
		CHECK(!isRequired);
		return;
	}

	std::printf("  %s\n", encoder->describe().c_str());

#ifndef _WIN32
	CHECK(!card || encoder->takesTextures());
#endif

	std::unique_ptr<VideoDecoder> decoder= createVideoDecoder(error);

	CHECK(decoder && decoder->open(error));

	if (!decoder)
	{
		return;
	}

	std::vector<uint8_t> nv12;
	std::vector<std::vector<uint8_t>> sent;
	uint32_t nextEncoded= k_firstIndex;
	uint32_t nextDecoded= k_firstIndex;
	int keyframes= 0;
	bool hasKeyframeAfterRequest= false;
	double worstDifference= 0.0;

	for (int frame= 0; frame < k_frames; frame++)
	{
		std::vector<EncodedFrame> encoded;

		drawFrame(nv12, frame);
		sent.push_back(nv12);

		if (frame == k_keyframeAt)
		{
			encoder->requestKeyframe();
		}

		if (frame == k_rateChangeAt)
		{
			encoder->setBitrate(1500);
		}

		bool isEncoded= false;

#if defined(__APPLE__)
		if (card && encoder->takesTextures())
		{
			fillFrame(surface->getFrame(), nv12);
			isEncoded= encoder->encodeTexture(surface->getFrame(), k_firstIndex + uint32_t(frame), encoded, error);
		}
		else
#elif !defined(_WIN32)
		if (card && encoder->takesTextures())
		{
			{
				const mikantap::GpuScope scope(*card);

				glBindTexture(GL_TEXTURE_2D, texture.name);
				glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
				glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, k_width, k_height * 3 / 2, GL_RED, GL_UNSIGNED_BYTE,
								nv12.data());
				glBindTexture(GL_TEXTURE_2D, 0);
			}

			isEncoded= encoder->encodeTexture(&texture, k_firstIndex + uint32_t(frame), encoded, error);
		}
		else
#endif
		{
			isEncoded= encoder->encode(nv12.data(), k_firstIndex + uint32_t(frame), encoded, error);
		}

		if (!isEncoded)
		{
			std::printf("  frame %d: %s\n", frame, error.c_str());
			CHECK(false);
			return;
		}

		for (const EncodedFrame& unit : encoded)
		{
			const AccessUnitInfo info= inspectAccessUnit(unit.data);
			std::vector<DecodedFrame> decoded;

			CHECK(unit.frameIndex == nextEncoded);
			nextEncoded= unit.frameIndex + 1;
			CHECK(unit.isKeyframe == info.hasIdr);

			if (unit.isKeyframe)
			{
				keyframes++;
				CHECK(info.hasSps && info.hasPps);
				hasKeyframeAfterRequest= hasKeyframeAfterRequest || unit.frameIndex >= k_firstIndex + k_keyframeAt;
			}

			if (!decoder->decode(unit.data.data(), unit.data.size(), unit.frameIndex, decoded, error))
			{
				std::printf("  frame %u would not decode: %s\n", unit.frameIndex, error.c_str());
				CHECK(false);
				return;
			}

			for (const DecodedFrame& picture : decoded)
			{
				CHECK(picture.frameIndex == nextDecoded);
				CHECK(picture.width == k_width && picture.height == k_height);

				const size_t sentIndex= size_t(picture.frameIndex - k_firstIndex);

				if (picture.width == k_width && picture.height == k_height && sentIndex < sent.size())
				{
					const double difference= meanDifference(sent[sentIndex], picture);

					worstDifference= difference > worstDifference ? difference : worstDifference;
				}

				nextDecoded= picture.frameIndex + 1;
			}
		}
	}

	std::printf("  %u frames encoded, %u decoded, %d keyframes, worst mean difference %.2f\n",
				nextEncoded - k_firstIndex, nextDecoded - k_firstIndex, keyframes, worstDifference);
	std::printf("  %s\n", encoder->describe().c_str());

	// An encoder may hold a frame or two at the end, and so may the decoder.
	CHECK(nextEncoded - k_firstIndex >= uint32_t(k_frames - 4));
	CHECK(nextDecoded - k_firstIndex >= uint32_t(k_frames - 8));
	CHECK(keyframes >= 2);
	CHECK(hasKeyframeAfterRequest);
	CHECK(worstDifference < 6.0);

#if !defined(_WIN32) && !defined(__APPLE__)
	if (card)
	{
		// The encoder goes before the texture it may have been reading.
		encoder.reset();

		const mikantap::GpuScope scope(*card);

		glDeleteTextures(1, &texture.name);
	}
#endif
}
} // namespace

int main()
{
	testEncoder(k_softwareEncoderName, "cbr", true);

#ifdef _WIN32
	testEncoder("nvenc", "cbr", false);
	testEncoder("mf-nvidia", "cbr", false);
	testEncoder("mf-amd", "pcvbr", false);
	testEncoder("mf-intel", "cbr", false);
#elif defined(__APPLE__)
	testEncoder("vt", "cbr", false);
	testEncoder("vt", "vbr", false);
	testEncoder("vt", "cbr", false, {k_appleVendorId});
	// lowdelay is left out: it drops frames, and every frame is looked for here.
#else
	testEncoder("nvenc", "cbr", false);
	testEncoder("vaapi", "cbr", false);
	// Intel's driver holds no bitrate without firmware the kernel may not have
	// loaded, and still encodes at a fixed quality.
	testEncoder("vaapi", "cqp", false);
	testEncoder("nvenc", "cbr", false, {0x10DE});
	testEncoder("vaapi", "cbr", false, {0x1002, 0x8086});
	testEncoder("vaapi", "cqp", false, {0x1002, 0x8086});
#endif

	return finishTests("test_encoders");
}
