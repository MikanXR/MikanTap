#pragma once

#include <cstdint>
#include <string>

// The state of one capture, whatever it reads from: a Spout sender on Windows,
// a PipeWire video node on Linux, a Syphon server on macOS.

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
	// What the capture reads through could not be opened: Direct3D 11 on
	// Windows, the PipeWire daemon on Linux, Metal on macOS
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
	// The sender's format as a number: a DXGI format on Windows, a PipeWire
	// video format on Linux, a Metal pixel format on macOS
	int textureFormat= 0;
	uint64_t picturesCaptured= 0;
};
} // namespace mikantap::app
