#pragma once

#include <string>

// MikanTap with no window, for runs over ssh. Each prints one status line a
// second to standard output.

namespace mikantap::app
{
struct HeadlessOptions
{
	std::string relayUrl;
	std::string lobbyCode;
	std::string displayName;
	std::string senderName;
	bool forceRelay= false;
	// 0 runs until Ctrl+C
	int seconds= 0;
};

// Connects to the editor and sends the sender's pictures. Returns 0 when the
// link connected and stayed up, and the client sequence did not fail.
int runHeadless(const HeadlessOptions& options);

// Only reads the sender, and prints the frame index the test picture's blocks
// spell, to check capture and row order against spoutpattern. Returns 0 when
// a frame index was read.
int runCaptureCheck(const HeadlessOptions& options);
} // namespace mikantap::app
