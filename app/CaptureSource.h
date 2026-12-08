#pragma once

#include "ClientProxy.h"
#include "SpoutCapture.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Where a session's pictures come from: one Spout sender, or the three a Mikan
// client publishes its color, depth and shadow on.

namespace mikantap::app
{
// One frame as captured. Each buffer is 8-bit RGBA, rows packed, first row at
// the top. depth and shadow are empty where the source has none.
struct CapturedFrame
{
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
};

std::unique_ptr<CaptureSource> makeSpoutSenderSource(const std::string& senderName);

// A client's pictures wider than a picture can be sent are fitted to this
// width, and its depth and shadow with them
constexpr int k_clientFitWidth= 1920;

std::unique_ptr<CaptureSource> makeClientSource(const ClientTarget& target);
} // namespace mikantap::app
