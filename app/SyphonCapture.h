#pragma once

#include "CaptureStatus.h"
#include "GpuTypes.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Reads one Syphon server, into memory as 8-bit RGBA with the first row at the
// top, or into a texture. macOS.
//
// A program on macOS shares a picture by publishing a Syphon server: a surface
// the graphics card of every program can read, under the name of the program
// and a name of the server's own. The Mikan client library publishes a
// client's color, depth and shadow this way. A server holds its latest frame
// and says nothing of which frame that is.
//
// A sender is named here as "App: Server", the program's name and then the
// server's, or as the program's name alone for a server that has none. The
// server's name alone is taken too, when the servers that have it all read the
// same in full. Of servers that read the same, the one listed last is taken.
//
// Syphon hears of servers on the main run loop of the process, which has to be
// turning for a server to be found.

namespace mikantap
{
class GpuContext;
}

namespace mikantap::app
{
class SyphonCapture
{
public:
	// The names of the Syphon servers running now. Called on the main thread
	// for the first time in a process, it turns the main run loop for a moment
	// so the servers there are can answer.
	static std::vector<std::string> listSenders();

	// A server wider than maxWidth is not captured, and reads as too wide. 0 is
	// the widest picture that can be sent. With a GpuContext, which must
	// outlive the capture, a frame is read into a texture and never into
	// memory.
	explicit SyphonCapture(std::string senderName, int maxWidth= 0, GpuContext* gpu= nullptr);
	~SyphonCapture();

	SyphonCapture(const SyphonCapture&)= delete;
	SyphonCapture& operator=(const SyphonCapture&)= delete;

	// Reads the server's newest frame when it has one this capture has not
	// read. True when outPixels now holds a new picture of outWidth by
	// outHeight, rows packed with no padding. A capture made with a GpuContext
	// leaves outPixels empty and holds the picture in getTexture(). Call it,
	// and the one below, from one thread.
	bool capture(std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight);

	// The same for the frame the server holds now, read or not: for a caller
	// that has the sender's own word that a frame was published, which can
	// come ahead of Syphon's.
	bool captureCurrent(std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight);

	// The texture the last frame was read into, for a capture made with a
	// GpuContext. It is the capture's, and holds that frame until the next is
	// read. Null before the first frame and for a capture that reads to memory.
	GpuTexture* getTexture() const;

	// Every server's surface is in reach of every graphics card.
	bool isOutOfReach() const { return false; }

	CaptureStatus getStatus() const;

private:
	class Impl;
	std::unique_ptr<Impl> m_impl;
};
} // namespace mikantap::app
