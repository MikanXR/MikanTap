#pragma once

#include <string>

// How fast an AMD card on Linux runs its video encoder. The driver's power
// management picks the clock, and under a tap's load it can leave it at the
// lowest level, where a frame takes about three times as long to encode as at
// the highest. Nothing here changes the clock, which takes root: it is read so
// a person can be told.

namespace mikantap
{
struct ClockLevels
{
	// The level in use
	int currentMhz= 0;
	// The highest of the levels the card lists
	int highestMhz= 0;
};

// Reads the text of one of the driver's pp_dpm files, such as pp_dpm_vclk: a
// line for each level, "1: 769Mhz *", with a star on the one in use. False when
// the text is not that, or no level has the star.
bool parseClockLevels(const std::string& text, ClockLevels& outLevels);

// The clock is under half of the highest the card lists
bool isClockLow(const ClockLevels& levels);

// The file that lists the video clock's levels for the card behind a render
// node such as /dev/dri/renderD128
std::string getVideoClockPath(const std::string& renderNode);

// What to tell a person about the clock behind this file: words when it is
// low, nothing when it is not or the file cannot be read.
std::string describeVideoClock(const std::string& clockPath);
} // namespace mikantap
