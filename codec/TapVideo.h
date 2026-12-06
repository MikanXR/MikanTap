#pragma once

#include "TapLink.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// Pictures over a link. TapSender takes RGBA pictures with alpha and sends them.
// TapReceiver hands back the newest picture that arrived whole. Between them the
// picture travels as an H.264 "atlas": color in the left half of the frame and
// alpha in the right half.

namespace mikantap
{
// The name both ends give LinkSettings::streamFormat. It changes with anything
// that changes how a picture is laid out or coded in the atlas.
constexpr const char* k_atlasStreamFormat= "atlas-1";

// The widest picture an atlas can carry. Hardware H.264 encoders stop at 4096
// wide, and the atlas is twice the picture's width.
constexpr int k_maxPictureWidth= 2048;

// An 8-bit RGBA picture someone else owns. The first row is the top row. The
// color channels are sRGB-encoded, and alpha is whatever the picture's maker
// meant by it, straight or premultiplied: it is carried as given.
struct RgbaPictureView
{
	const uint8_t* pixels= nullptr;
	int width= 0;
	int height= 0;
	// Bytes from one row to the next
	int strideBytes= 0;
};

// An 8-bit RGBA picture with its own storage, rows packed with no padding
struct RgbaPicture
{
	std::vector<uint8_t> pixels;
	int width= 0;
	int height= 0;
	uint32_t frameIndex= 0;
};

// Atlas layout, version 1:
// - the atlas is 2W by H for a W by H picture, in NV12
// - the left half holds color as BT.709 limited range
// - the right half holds alpha in luma as 16 + alpha * 219 / 255, with chroma 128
// - W and H are even. A picture with an odd side loses its last column or row.
//
// Fills nv12 with the atlas for a picture. False when the picture is empty or
// wider than k_maxPictureWidth.
bool packAtlas(const RgbaPictureView& picture, std::vector<uint8_t>& nv12, int& outAtlasWidth, int& outAtlasHeight);

// Turns a decoded atlas back into the picture it holds. luma and chroma are the
// NV12 planes of an atlasWidth by atlasHeight frame. False when the size is not
// one an atlas can have.
bool unpackAtlas(const uint8_t* luma, int lumaStrideBytes, const uint8_t* chroma, int chromaStrideBytes, int atlasWidth,
				 int atlasHeight, RgbaPicture& outPicture);

struct TapSenderSettings
{
	// streamFormat is set by the sender and need not be filled in
	LinkSettings link;
	// auto, or an encoder by name: nvenc, mf-nvidia, mf-amd, mf-intel, mf-soft.
	// auto takes NVIDIA's own encoder where there is an NVIDIA card, else a
	// hardware encoder through Media Foundation, else the software one.
	std::string encoderName= "auto";
	int fps= 60;
};

struct TapSenderStats
{
	LinkStats link;
	// The encoder in use and what it accepted, for showing to a person
	std::string encoderDescription;
	// Why no encoder could be opened. Empty when one is open.
	std::string encoderError;
	double encodeMs= 0.0;
	int pictureWidth= 0;
	int pictureHeight= 0;
};

// The tap's end. Every callback runs on a thread the sender owns, never inside a
// call the owner made into it.
class TapSender
{
public:
	struct Callbacks
	{
		std::function<void(LinkState state)> onStateChanged;
		// A message from the editor on the message channel
		std::function<void(const std::string& message)> onMessage;
	};

	// Joins the lobby and offers the connection. No encoder is opened until the
	// first picture gives its size.
	static std::unique_ptr<TapSender> create(std::unique_ptr<ISignaling> signaling, const std::string& lobbyCode,
											 const TapSenderSettings& settings, Callbacks callbacks);

	virtual ~TapSender()= default;

	// The picture to send now. Call it at the frame rate for as long as the
	// sender is connected, with the last picture again when there is no new one:
	// the other end reads a stream that stops as a failing link. It converts
	// and encodes on the calling thread, which takes several milliseconds. A
	// picture of another size than the last reopens the encoder and sends a
	// keyframe. Does nothing unless the link is connected.
	virtual void submitPicture(const RgbaPictureView& picture)= 0;

	// False unless the link is connected
	virtual bool sendMessage(const std::string& message)= 0;

	virtual TapSenderStats getStats() const= 0;
	virtual void close()= 0;
};

struct TapReceiverStats
{
	LinkStats link;
	double decodeMs= 0.0;
	int pictureWidth= 0;
	int pictureHeight= 0;
	// Frames the decoder refused
	uint64_t decodeErrors= 0;
	// Frames skipped because the decoder fell behind
	uint64_t framesSkipped= 0;
};

// The editor's end. Every callback runs on a thread the receiver owns, never
// inside a call the owner made into it.
class TapReceiver
{
public:
	struct Callbacks
	{
		// The lobby exists and this is the code a tap joins with
		std::function<void(const std::string& lobbyCode)> onLobbyReady;
		// A tap is in the lobby and wants to connect. Nothing of it is accepted
		// until accept() is called.
		std::function<void(const std::string& displayName)> onTapWaiting;
		std::function<void(LinkState state)> onStateChanged;
		// A message from the tap on the message channel
		std::function<void(const std::string& message)> onMessage;
	};

	// Creates a lobby and waits for one tap. testHooks is for tests and
	// measuring tools, and null everywhere else.
	static std::unique_ptr<TapReceiver> create(std::unique_ptr<ISignaling> signaling, const LinkSettings& settings,
											   Callbacks callbacks, const ReceiverTestHooks* testHooks= nullptr);

	virtual ~TapReceiver()= default;

	virtual void accept()= 0;
	virtual void reject(const std::string& reason)= 0;

	// Copies out the newest picture that arrived whole, when it is newer than
	// the one the caller last took. A picture the link marked as not to be
	// shown is never returned: the last good one stands until the stream has
	// recovered. Decoding happens on the receiver's own thread, so this only
	// copies. Pass hasLastFrameIndex false to take whatever is newest.
	virtual bool takeNewestPicture(bool hasLastFrameIndex, uint32_t lastFrameIndex, RgbaPicture& outPicture)= 0;

	// False unless the link is connected
	virtual bool sendMessage(const std::string& message)= 0;

	virtual TapReceiverStats getStats() const= 0;
	virtual void close()= 0;
};
} // namespace mikantap
