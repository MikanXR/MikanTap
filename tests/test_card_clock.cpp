#include "CardClock.h"
#include "Check.h"

#include <string>

using namespace mikantap;

namespace
{
void testLevels()
{
	std::printf("clock levels\n");

	ClockLevels levels;

	// An AMD card under a tap's load with its power management left alone
	CHECK(parseClockLevels("0: 513Mhz \n1: 769Mhz *\n2: 2934Mhz \n", levels));
	CHECK(levels.currentMhz == 769);
	CHECK(levels.highestMhz == 2934);
	CHECK(isClockLow(levels));

	// The same card held at its high performance level
	CHECK(parseClockLevels("0: 513Mhz \n1: 2733Mhz *\n2: 2934Mhz \n", levels));
	CHECK(levels.currentMhz == 2733);
	CHECK(!isClockLow(levels));

	// A card that lists its levels with the star on one of them
	CHECK(parseClockLevels("0: 400Mhz\n1: 800Mhz\n2: 1200Mhz *\n", levels));
	CHECK(levels.currentMhz == 1200);
	CHECK(levels.highestMhz == 1200);
	CHECK(!isClockLow(levels));

	// The encoder switched off between frames
	CHECK(parseClockLevels("0: 513Mhz \n1: 25Mhz *\n2: 2934Mhz \n", levels));
	CHECK(isClockLow(levels));

	// Text that is not a list of levels leaves what was there
	levels= ClockLevels{7, 9};
	CHECK(!parseClockLevels("", levels));
	CHECK(!parseClockLevels("0: 513Mhz \n1: 769Mhz \n", levels));
	CHECK(!parseClockLevels("auto\n", levels));
	CHECK(!parseClockLevels("0: Mhz *\n", levels));
	CHECK(levels.currentMhz == 7 && levels.highestMhz == 9);
}

void testPaths()
{
	std::printf("clock paths\n");

	CHECK(getVideoClockPath("/dev/dri/renderD128") == "/sys/class/drm/renderD128/device/pp_dpm_vclk");
	CHECK(getVideoClockPath("renderD129") == "/sys/class/drm/renderD129/device/pp_dpm_vclk");
	CHECK(getVideoClockPath("").empty());

	// A card with no such file, which is every card but AMD's, says nothing
	CHECK(describeVideoClock("/no/such/folder/pp_dpm_vclk").empty());
	CHECK(describeVideoClock("").empty());
}
} // namespace

int main()
{
	testLevels();
	testPaths();
	return finishTests("test_card_clock");
}
