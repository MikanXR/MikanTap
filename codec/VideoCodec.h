#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11Texture2D;

// The encoder and decoder seams. Each implementation wraps one codec API.

struct EncoderSettings
{
	int width= 1920;
	int height= 1080;
	int fps= 60;
	int bitrateKbps= 8000;
	// How the encoder holds the bitrate: cbr, pcvbr (peak constrained), vbr, or
	// lowdelay. Not every encoder has every mode.
	std::string rateMode= "cbr";
	// Hold the rate control's buffer to this many frames of bitrate, so a
	// keyframe cannot run far over a normal frame. 0 leaves the encoder's default.
	int bufferFrames= 0;
	// Refresh the picture a strip at a time over this many frames, with no
	// keyframe after the first. 0 uses keyframes. Not every encoder can.
	int intraRefreshFrames= 0;
	// The device the frames' textures are on, for an encoder that can take its
	// frames as textures. Null for frames that only ever come from memory.
	ID3D11Device* device= nullptr;
};

struct EncodedFrame
{
	uint32_t frameIndex= 0;
	bool isKeyframe= false;
	// One Annex B access unit.
	std::vector<uint8_t> data;
};

class VideoEncoder
{
public:
	virtual ~VideoEncoder()= default;

	virtual bool open(const EncoderSettings& settings, std::string& error)= 0;

	// Takes effect on a following frame, without restarting the stream.
	virtual void setBitrate(int kbps)= 0;
	virtual void requestKeyframe()= 0;

	// Submits one NV12 frame and appends whatever frames are finished. An
	// encoder that holds frames back delivers them on a later call.
	virtual bool encode(const uint8_t* nv12, uint32_t frameIndex, std::vector<EncodedFrame>& finished,
						std::string& error)= 0;

	// True for an encoder that was opened with a device and can take a frame
	// as an NV12 texture on it, with no copy through memory
	virtual bool takesTextures() const { return false; }

	// encode() for a frame that is an NV12 texture of the encoder's size on the
	// device it was opened with. The texture is read before this returns.
	virtual bool encodeTexture(ID3D11Texture2D* nv12, uint32_t frameIndex, std::vector<EncodedFrame>& finished,
							   std::string& error)
	{
		(void)nv12;
		(void)frameIndex;
		(void)finished;
		error= "this encoder does not take textures";
		return false;
	}

	// The encoder's name and which optional controls it accepted.
	virtual std::string describe() const= 0;
};

// name is one of mf-soft, mf-nvidia, mf-amd, mf-intel, nvenc.
std::unique_ptr<VideoEncoder> createVideoEncoder(const std::string& name, std::string& error);

struct DecodedFrame
{
	uint32_t frameIndex= 0;
	int width= 0;
	int height= 0;
	// The luma plane, width bytes per row with no padding.
	std::vector<uint8_t> luma;
	// The chroma plane as NV12 has it: U and V interleaved, width bytes per
	// row and height / 2 rows, with no padding.
	std::vector<uint8_t> chroma;
};

class VideoDecoder
{
public:
	virtual ~VideoDecoder()= default;

	virtual bool open(std::string& error)= 0;

	// Submits one access unit and appends whatever pictures come out.
	virtual bool decode(const uint8_t* accessUnit, size_t size, uint32_t frameIndex,
						std::vector<DecodedFrame>& finished, std::string& error)= 0;
};

std::unique_ptr<VideoDecoder> createVideoDecoder(std::string& error);
