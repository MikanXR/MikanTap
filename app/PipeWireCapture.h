#pragma once

#include "CaptureStatus.h"
#include "GpuTypes.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// Reads one PipeWire video node, into memory as 8-bit RGBA with the first row
// at the top, or into a texture. Linux.
//
// A program on Linux shares a picture by publishing a video node under a name.
// The Mikan client library publishes a client's color, depth and shadow this
// way, each frame stamped with the index it was published under. This links
// itself to the node of the chosen name whenever one appears, and holds the
// last few frames that arrive until they are read.
//
// A sender shares a frame as memory of the graphics card, a DMA-BUF, when it
// can and the reader asks, and as plain memory otherwise. A capture made with a
// GpuContext asks for the first and takes either: a DMA-BUF becomes a texture
// with no copy through the processor, and plain memory is loaded into one.

namespace mikantap::app
{
class PipeWireCapture
{
public:
	// A frame that has arrived and has not been read
	struct HeldFrame
	{
		// The index its sender stamped it with, -1 from a sender that gives none
		int64_t sequence= -1;
		// When it arrived, on nowMicros()
		int64_t arrivalMicros= 0;
	};

	// The names of the video nodes that are publishing now
	static std::vector<std::string> listSenders();

	// A node wider than maxWidth is not captured, and reads as too wide. 0 is
	// the widest picture that can be sent. onArrival is called when a frame
	// arrives, on a thread of PipeWire's that must not be kept waiting. With a
	// GpuContext, which must outlive the capture, a frame is read into a
	// texture and never into memory.
	explicit PipeWireCapture(std::string nodeName, int maxWidth= 0, std::function<void()> onArrival= {},
							 GpuContext* gpu= nullptr);
	~PipeWireCapture();

	PipeWireCapture(const PipeWireCapture&)= delete;
	PipeWireCapture& operator=(const PipeWireCapture&)= delete;

	// Reads the node's newest frame when it has one this call has not read.
	// True when outPixels now holds a new picture of outWidth by outHeight,
	// rows packed with no padding. A capture made with a GpuContext leaves
	// outPixels empty and holds the picture in getTexture(). Call it, and the
	// two below, from one thread.
	bool capture(std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight);

	// The frames held now, oldest first
	std::vector<HeldFrame> getHeldFrames();

	// Reads the newest held frame of this sequence, and lets go of it and of
	// every frame older. False when no such frame is held.
	bool captureFrame(int64_t sequence, std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight);

	// What the last frame read was stamped with, and when it arrived
	HeldFrame getLastFrame() const;

	// The texture the last frame was read into, for a capture made with a
	// GpuContext. It is the capture's, and holds that frame until the next is
	// read. Null before the first frame and for a capture that reads to memory.
	GpuTexture* getTexture() const;

	// True while the sender's frames arrive as memory of the graphics card
	bool isSharedMemory() const;

	// Any node is in reach: a sender whose card's memory this capture's card
	// cannot read is asked for plain memory instead.
	bool isOutOfReach() const { return false; }

	CaptureStatus getStatus() const;

private:
	class Impl;
	std::unique_ptr<Impl> m_impl;
};
} // namespace mikantap::app
