#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Reads one Spout2 sender into memory as 8-bit RGBA, first row at the top.
//
// A Spout sender is a Direct3D 11 texture another program shares by name. This
// copies the newest frame of the chosen one out of the GPU through Spout's
// spoutDX class, from the Spout SDK under deps/.

namespace mikantap::app
{
enum class CaptureState
{
	// No sender of the chosen name is running
	noSender,
	// The sender is found and its first frames are on their way
	starting,
	// Pictures are arriving
	capturing,
	// The sender is wider than a picture can be sent. It is read, not sent.
	tooWide,
	// The sender's texture is not 8 bits a channel
	unsupportedFormat,
	// Direct3D 11 could not be opened
	failed,
};

const char* describeCaptureState(CaptureState state);

struct CaptureStatus
{
	CaptureState state= CaptureState::noSender;
	std::string senderName;
	// The sender's size, 0 until it is found
	int width= 0;
	int height= 0;
	// The sender's DXGI format, as a number
	int textureFormat= 0;
	uint64_t picturesCaptured= 0;
};

class SpoutCapture
{
public:
	// The names of the Spout senders running now. Needs no device.
	static std::vector<std::string> listSenders();

	// Spout opens a Direct3D 11 device of its own, on the first capture(), and
	// moves it to the graphics adapter the sender is on.
	// A sender wider than maxWidth is not captured, and reads as too wide. 0 is
	// the widest picture that can be sent.
	explicit SpoutCapture(std::string senderName, int maxWidth= 0);
	~SpoutCapture();

	SpoutCapture(const SpoutCapture&)= delete;
	SpoutCapture& operator=(const SpoutCapture&)= delete;

	// Reads the sender's newest frame when it has one this call has not read.
	// True when outPixels now holds a new picture of outWidth by outHeight,
	// rows packed with no padding. Call it from one thread only: Spout uses its
	// device's immediate context.
	bool capture(std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight);

	CaptureStatus getStatus() const { return m_status; }

private:
	class Impl;
	std::unique_ptr<Impl> m_impl;
	CaptureStatus m_status;
	int m_maxWidth;
};
} // namespace mikantap::app
