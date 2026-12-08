#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11Texture2D;

// Reads one Spout2 sender, into memory as 8-bit RGBA with the first row at the
// top, or into a texture on a device it is given.
//
// A Spout sender is a Direct3D 11 texture another program shares by name. This
// takes the newest frame of the chosen one through Spout's spoutDX class, from
// the Spout SDK under deps/.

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
	// The same on a device of the caller's, for captureTexture(). The device
	// must outlive the capture. Spout cannot move it, so a sender on another
	// graphics adapter is out of reach.
	SpoutCapture(std::string senderName, int maxWidth, ID3D11Device* device);
	~SpoutCapture();

	SpoutCapture(const SpoutCapture&)= delete;
	SpoutCapture& operator=(const SpoutCapture&)= delete;

	// Reads the sender's newest frame when it has one this call has not read.
	// True when outPixels now holds a new picture of outWidth by outHeight,
	// rows packed with no padding. Call it from one thread only: Spout uses its
	// device's immediate context.
	bool capture(std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight);

	// The same with no copy to memory, for a capture made on a device. True
	// when outTexture is a new frame of outWidth by outHeight: a texture on that
	// device, in the sender's format, that is this capture's own and holds the
	// frame until the next call. Call it from the thread that uses the
	// device's immediate context.
	bool captureTexture(ID3D11Texture2D*& outTexture, int& outWidth, int& outHeight);

	// The sender is running and this capture's device cannot open its texture,
	// which is so for a sender on another graphics adapter. Only a capture
	// with a device of Spout's own can read it.
	bool isOutOfReach() const { return m_isOutOfReach; }

	CaptureStatus getStatus() const { return m_status; }

private:
	class Impl;
	std::unique_ptr<Impl> m_impl;
	CaptureStatus m_status;
	int m_maxWidth;
	ID3D11Device* m_device= nullptr;
	bool m_isOutOfReach= false;
};
} // namespace mikantap::app
