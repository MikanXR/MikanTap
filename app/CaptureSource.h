#pragma once

#include "ClientProxy.h"
#include "SpoutCapture.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Where a session's pictures come from: one Spout sender, or the three a Mikan
// client publishes its color, depth and shadow on.

namespace mikantap
{
class GpuContext;
}

namespace mikantap::app
{
// One frame as captured, in memory or as textures, never both. Each buffer is
// 8-bit RGBA, rows packed, first row at the top. depth and shadow are empty
// where the source has none. A source made with a GpuContext fills the
// textures and leaves the buffers empty: they are on that context's device,
// they are the source's own, and they hold the frame until its next capture.
struct CapturedFrame
{
	ID3D11Texture2D* colorTexture= nullptr;
	ID3D11Texture2D* depthTexture= nullptr;
	ID3D11Texture2D* shadowTexture= nullptr;

	std::vector<uint8_t> color;
	int width= 0;
	int height= 0;
	std::vector<uint8_t> depth;
	int depthWidth= 0;
	int depthHeight= 0;
	std::vector<uint8_t> shadow;
	int shadowWidth= 0;
	int shadowHeight= 0;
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
};

// With a GpuContext the source captures to textures on its device, which must
// outlive the source. Without one it captures to memory.
std::unique_ptr<CaptureSource> makeSpoutSenderSource(const std::string& senderName, GpuContext* gpu= nullptr);

// A client's pictures wider than a picture can be sent are fitted to this
// width, and its depth and shadow with them. A source that captures to
// textures leaves the fitting to whoever draws them.
constexpr int k_clientFitWidth= 1920;

std::unique_ptr<CaptureSource> makeClientSource(const ClientTarget& target, GpuContext* gpu= nullptr);
} // namespace mikantap::app
