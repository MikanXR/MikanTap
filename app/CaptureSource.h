#pragma once

#include "CaptureStatus.h"
#include "ClientProxy.h"
#include "GpuTypes.h"

#ifdef _WIN32
#include "SpoutCapture.h"
#elif defined(__APPLE__)
#include "SyphonCapture.h"
#else
#include "PipeWireCapture.h"
#endif

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// Where a session's pictures come from: one sender, or the three a Mikan
// client publishes its color, depth and shadow on. A sender is a Spout sender
// on Windows, a PipeWire video node on Linux and a Syphon server on macOS.

namespace mikantap
{
class GpuContext;
}

namespace mikantap::app
{
// What reads one sender into memory on this platform
#ifdef _WIN32
using SenderCapture= SpoutCapture;
#elif defined(__APPLE__)
using SenderCapture= SyphonCapture;
#else
using SenderCapture= PipeWireCapture;
#endif

// One frame as captured, in memory or as textures, never both. Each buffer is
// 8-bit RGBA, rows packed, first row at the top. depth and shadow are empty
// where the source has none. A source made with a GpuContext fills the
// textures and leaves the buffers empty: they are on that context's device,
// they are the source's own, and they hold the frame until its next capture.
struct CapturedFrame
{
	GpuTexture* colorTexture= nullptr;
	GpuTexture* depthTexture= nullptr;
	GpuTexture* shadowTexture= nullptr;

	std::vector<uint8_t> color;
	int width= 0;
	int height= 0;
	std::vector<uint8_t> depth;
	int depthWidth= 0;
	int depthHeight= 0;
	std::vector<uint8_t> shadow;
	int shadowWidth= 0;
	int shadowHeight= 0;

	// From a source that tells the index a frame was published under: that
	// index, -1 from a client that gave none, and when the frame arrived, on
	// nowMicros()
	int64_t publishedIndex= -1;
	int64_t arrivalMicros= 0;
};

class CaptureSource
{
public:
	virtual ~CaptureSource()= default;

	// Reads the source's newest frame when it has one this call has not read.
	// True when inOutFrame now holds a new one. A buffer that has nothing new
	// keeps what it held. Call it from one thread only.
	virtual bool capture(CapturedFrame& inOutFrame)= 0;

	// The state of the capture that carries color
	virtual CaptureStatus getStatus() const= 0;

	// A source made with a GpuContext cannot open what it reads, and one made
	// without could
	virtual bool isOutOfReach() const= 0;

	// True for a source whose frames carry the index the client published them
	// under, and that reads a frame when it arrives. Any other source is read
	// when the client says it has published, and the index is the one it said.
	virtual bool tellsPublishedIndex() const { return false; }
};

// The names of the senders running now
std::vector<std::string> listSenders();

// With a GpuContext the source captures to textures on its device, which must
// outlive the source. Without one it captures to memory.
std::unique_ptr<CaptureSource> makeSenderSource(const std::string& senderName, GpuContext* gpu= nullptr);

// A client's pictures wider than a picture can be sent are fitted to this
// width, and its depth and shadow with them. A source that captures to
// textures leaves the fitting to whoever draws them.
constexpr int k_clientFitWidth= 1920;

// onFrameArrived is called when a frame of the client's arrives, by a source
// that is told. It is called on a thread that must not be kept waiting.
std::unique_ptr<CaptureSource> makeClientSource(const ClientTarget& target, GpuContext* gpu= nullptr,
												std::function<void()> onFrameArrived= {});
} // namespace mikantap::app
