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
	// Stand in for the editor and send the Mikan client that connects, where
	// the default sends the Spout sender named above
	bool isClientMode= false;
	// Where a Mikan client finds the stand-in. 0 is the editor's own port.
	int clientPort= 0;
	bool forceRelay= false;
	// Copy every picture to memory and build the atlas there, where the
	// default captures to textures and builds it on the graphics card
	bool useProcessorAtlas= false;
	// A file that gets one row for each frame sent. Empty writes none.
	std::string frameLogPath;
	// 0 runs until Ctrl+C
	int seconds= 0;
};

// Connects to the editor and sends the sender's pictures, or a Mikan client's.
// Returns 0 when the link connected and stayed up.
int runHeadless(const HeadlessOptions& options);

// Only reads the sender, and prints the frame index the test picture's blocks
// spell, to check capture and row order against spoutpattern. Returns 0 when
// a frame index was read.
int runCaptureCheck(const HeadlessOptions& options);
} // namespace mikantap::app
