#include "CardClock.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace mikantap
{
bool parseClockLevels(const std::string& text, ClockLevels& outLevels)
{
	std::istringstream lines(text);
	std::string line;
	ClockLevels levels;
	bool hasCurrent= false;

	while (std::getline(lines, line))
	{
		// "1: 769Mhz *"
		const size_t colon= line.find(':');

		if (colon == std::string::npos)
		{
			continue;
		}

		char* end= nullptr;
		const char* start= line.c_str() + colon + 1;
		const long mhz= std::strtol(start, &end, 10);

		if (end == start || mhz <= 0 || mhz > 1000000)
		{
			continue;
		}

		levels.highestMhz= std::max(levels.highestMhz, int(mhz));

		if (line.find('*', colon) != std::string::npos)
		{
			levels.currentMhz= int(mhz);
			hasCurrent= true;
		}
	}

	if (!hasCurrent)
	{
		return false;
	}

	outLevels= levels;
	return true;
}

bool isClockLow(const ClockLevels& levels) { return levels.currentMhz * 2 < levels.highestMhz; }

std::string getVideoClockPath(const std::string& renderNode)
{
	const size_t slash= renderNode.find_last_of('/');
	const std::string name= slash == std::string::npos ? renderNode : renderNode.substr(slash + 1);

	return name.empty() ? std::string() : "/sys/class/drm/" + name + "/device/pp_dpm_vclk";
}

std::string describeVideoClock(const std::string& clockPath)
{
	std::ifstream file(clockPath);

	if (!file)
	{
		return {};
	}

	std::ostringstream text;

	text << file.rdbuf();

	ClockLevels levels;

	if (!parseClockLevels(text.str(), levels) || !isClockLow(levels))
	{
		return {};
	}

	return "the card holds its clock low at " + std::to_string(levels.currentMhz) + " of "
		   + std::to_string(levels.highestMhz) + " MHz";
}
} // namespace mikantap
