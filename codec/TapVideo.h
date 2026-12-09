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
class GpuContext;
struct GpuAtlasSources;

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

// What a link's pictures hold, which names the atlas both ends must agree on
enum class StreamLayout
{
	// One picture with alpha: atlas layout version 1
	picture,
	// A Mikan client's color, depth and shadow: the client atlas
	client,
};

// The stream format of the client atlas
constexpr const char* k_clientAtlasStreamFormat= "atlas-2";

const char* getStreamFormat(StreamLayout layout);

// What a Mikan client publishes for one frame, owned by someone else. depth is
// the client's normalized depth, 0 at its camera's near plane and 1 at the far
// plane, packed across the four bytes of each pixel as the client API packs
// it. shadow is a brightness, read from its red channel. Either may be left
// empty, and either may be another size than color.
struct ClientPictureView
{
	RgbaPictureView color;
	RgbaPictureView depth;
	RgbaPictureView shadow;
};

// A client's frame with its own storage. depth is packed as the client API
// packs it, and shadow is gray with full alpha. Both are half color's size.
// The frame's index is color's.
struct ClientPicture
{
	RgbaPicture color;
	RgbaPicture depth;
	RgbaPicture shadow;
	// The index the client published the frame under, when the sending end
	// tells it: the video frame the client rendered it for, or -1 from a
	// client that runs free. A sender that does not tell leaves has false.
	bool hasPublishedIndex= false;
	int64_t publishedIndex= -1;
};

// The client API's packing of a normalized depth across four bytes
void packClientDepth(float depth, uint8_t* outRgba);
float unpackClientDepth(const uint8_t* rgba);

// The client atlas, for a W by H color picture:
// - the atlas is 2W by H + H/2, in NV12
// - its top H rows are atlas layout version 1: color, then alpha
// - the strip under them holds four tiles of W/2 by H/2, in luma with chroma
//   128: coarse depth, fine depth, shadow, and one unused
// - coarse depth is 16 + depth * 219. Fine depth is the same depth as a
//   triangle wave of 16 runs over the range, so the two together resolve one
//   part in 3504 where coarse alone resolves one in 219.
// - a depth sample is the nearest pixel of its block that color was drawn on,
//   and the samples around the drawn ones are filled with their depth
// - W and H are multiples of four. A picture loses what is over.
//
// Fills nv12 with the client atlas for a frame. False when color is empty or
// wider than k_maxPictureWidth.
bool packClientAtlas(const ClientPictureView& picture, std::vector<uint8_t>& nv12, int& outAtlasWidth,
					 int& outAtlasHeight);

// Turns a decoded client atlas back into the frame it holds. False when the
// size is not one a client atlas can have.
bool unpackClientAtlas(const uint8_t* luma, int lumaStrideBytes, const uint8_t* chroma, int chromaStrideBytes,
					   int atlasWidth, int atlasHeight, ClientPicture& outPicture);

struct TapSenderSettings
{
	// streamFormat is set by the sender and need not be filled in
	LinkSettings link;
	// auto, or an encoder by name: nvenc, mf-nvidia, mf-amd, mf-intel, mf-soft
	// on Windows and nvenc, vaapi, soft on Linux. auto takes NVIDIA's own
	// encoder where there is an NVIDIA card, else another card's hardware
	// encoder, else the software one.
	std::string encoderName= "auto";
	int fps= 60;
	// What this sender's pictures hold. The editor's end must name the same.
	StreamLayout layout= StreamLayout::picture;
};

struct TapSenderStats
{
	LinkStats link;
	// The encoder in use and what it accepted, for showing to a person
	std::string encoderDescription;
	// Why no encoder could be opened. Empty when one is open.
	std::string encoderError;
	double encodeMs= 0.0;
	// How many pictures were encoded for sending, and the frame index the last
	// of them goes out under. A submit that leaves the count as it was sent
	// nothing.
	uint64_t framesEncoded= 0;
	uint32_t lastFrameIndex= 0;
	int pictureWidth= 0;
	int pictureHeight= 0;
	// The last atlas was built on the graphics card, from textures
	bool isAtlasOnGpu= false;
	// Why the graphics card could not build the atlas. Empty when it can.
	std::string gpuError;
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

	// The same for a sender whose layout is client: the frame to send now.
	// Each does nothing on a sender of the other layout. publishedIndex is the
	// index the client published the frame under, -1 when it gave none, and
	// crosses with the frame. A frame sent again goes with the index it had.
	virtual void submitClientPicture(const ClientPictureView& picture, int64_t publishedIndex= -1)= 0;

	// The picture or the client's frame to send now, as textures on gpu's
	// device, for a sender of either layout. The atlas is built on the graphics
	// card, and a color texture wider than maxPictureWidth is scaled to it. 0
	// is the widest picture that can be sent. isChanged is false when the
	// textures hold what they held at the last call, and the last atlas is then
	// sent again as it is. Call it from the thread that uses gpu's context.
	// False when the graphics card cannot build the atlas, with the reason in
	// the stats: the pictures then have to come as pixels. publishedIndex is
	// as for submitClientPicture, and is left out of a picture sender's stream.
	virtual bool submitTextures(GpuContext& gpu, const GpuAtlasSources& sources, int maxPictureWidth, bool isChanged,
								int64_t publishedIndex= -1)= 0;

	// Lets go of everything the sender made on the GpuContext it was last
	// given, an encoder that reads the atlas there included. Call it before
	// that context is destroyed while the sender lives on.
	virtual void releaseGpu()= 0;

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
	// Pictures that were decoded and then dropped because nobody took them
	// while newer ones filled the few that are held
	uint64_t picturesDropped= 0;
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
	// measuring tools, and null everywhere else. A tap whose layout is not
	// this one is turned away when it says hello.
	static std::unique_ptr<TapReceiver> create(std::unique_ptr<ISignaling> signaling, const LinkSettings& settings,
											   Callbacks callbacks, const ReceiverTestHooks* testHooks= nullptr,
											   StreamLayout layout= StreamLayout::picture);

	virtual ~TapReceiver()= default;

	virtual void accept()= 0;
	virtual void reject(const std::string& reason)= 0;

	// Copies out the newest picture that arrived whole, when it is newer than
	// the one the caller last took. A picture the link marked as not to be
	// shown is never returned: the last good one stands until the stream has
	// recovered. Decoding happens on the receiver's own thread, so this only
	// copies. Pass hasLastFrameIndex false to take whatever is newest.
	virtual bool takeNewestPicture(bool hasLastFrameIndex, uint32_t lastFrameIndex, RgbaPicture& outPicture)= 0;

	// The same, with the frame's depth and shadow. On a receiver whose layout
	// is picture those two come back empty.
	virtual bool takeNewestClientPicture(bool hasLastFrameIndex, uint32_t lastFrameIndex, ClientPicture& outPicture)= 0;

	// Takes the oldest picture not yet taken, so that a caller who asks until
	// it is told false gets every picture once and in the order they were
	// sent. The receiver holds only a few, and drops the oldest when the
	// caller falls behind. A picture that says again what the one before it
	// said, which is one with the same published index, is never held. A
	// picture taken here is gone from the takeNewest calls too, and each of
	// those forgets every picture older than the newest.
	virtual bool takeNextClientPicture(ClientPicture& outPicture)= 0;

	// False unless the link is connected
	virtual bool sendMessage(const std::string& message)= 0;

	virtual TapReceiverStats getStats() const= 0;
	virtual void close()= 0;
};
} // namespace mikantap
