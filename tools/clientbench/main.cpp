#include "Commands.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace
{
void printUsage()
{
	std::printf("clientbench list                           print the Spout senders running now\n"
				"clientbench record [options]               keep a Mikan client's pictures on disk\n"
				"  --prefix <name>      the senders' shared name, as in MikanStudio_camera1002\n"
				"  --out <folder>       where color.rgba, depth.rgba and shadow.rgba go\n"
				"  --frames <n>         how many frames to keep (default 120)\n"
				"  --timeout <seconds>  give up after this long (default 30)\n"
				"  --fit-width <n>      fit each picture to this width before it is kept\n"
				"clientbench depth [options]                measure depth through the codec\n"
				"  --in <folder>        a recording\n"
				"  --encoder <name>     mf-soft, mf-nvidia, mf-amd, mf-intel or nvenc (default nvenc)\n"
				"  --frames <n>         how many recorded frames to run (default 120)\n"
				"  --fps <n>            the rate the encoder is told (default 60)\n"
				"  --range <meters>     the camera's far plane less its near plane (default 19.9)\n"
				"  --segments <list>    runs of the fine tile's wave, as 8,16,32,64\n"
				"  --kbps <list>        bitrates, as 4000,8000,16000\n"
				"  --full               also try depth tiles at the picture's full size\n"
				"  --surfaces           score every pixel that holds a surface, not only drawn ones\n");
}

std::vector<int> parseList(const char* text)
{
	std::vector<int> values;
	const char* at= text;

	while (*at != '\0')
	{
		char* end= nullptr;
		const long value= std::strtol(at, &end, 10);

		if (end == at)
		{
			break;
		}

		values.push_back(int(value));
		at= *end == ',' ? end + 1 : end;
	}

	return values;
}
} // namespace

int main(int argc, char** argv)
{
	if (argc < 2)
	{
		printUsage();
		return 1;
	}

	const std::string command= argv[1];
	std::string prefix;
	std::string outDir= ".";
	int recordFrames= 120;
	int timeoutSeconds= 30;
	int fitWidth= 0;
	DepthBenchOptions depth;

	for (int index= 2; index < argc; index++)
	{
		const std::string option= argv[index];
		const char* value= index + 1 < argc ? argv[index + 1] : "";

		if (option == "--full")
		{
			depth.withFullTiles= true;
			continue;
		}

		if (option == "--no-codec")
		{
			depth.skipCodec= true;
			continue;
		}

		if (option == "--filled")
		{
			depth.onlyFilledTiles= true;
			continue;
		}

		if (option == "--surfaces")
		{
			depth.scoreSurfaces= true;
			continue;
		}

		index++;

		if (option == "--prefix")
		{
			prefix= value;
		}
		else if (option == "--out")
		{
			outDir= value;
		}
		else if (option == "--frames")
		{
			recordFrames= std::atoi(value);
			depth.frames= recordFrames;
		}
		else if (option == "--timeout")
		{
			timeoutSeconds= std::atoi(value);
		}
		else if (option == "--fit-width")
		{
			fitWidth= std::atoi(value);
		}
		else if (option == "--in")
		{
			depth.inDir= value;
		}
		else if (option == "--encoder")
		{
			depth.encoderName= value;
		}
		else if (option == "--fps")
		{
			depth.fps= std::atoi(value);
		}
		else if (option == "--range")
		{
			depth.rangeMeters= std::atof(value);
		}
		else if (option == "--depth-gain")
		{
			depth.depthGain= std::atof(value);
		}
		else if (option == "--depth-offset")
		{
			depth.depthOffset= std::atof(value);
		}
		else if (option == "--segments")
		{
			depth.segments= parseList(value);
		}
		else if (option == "--kbps")
		{
			depth.kbps= parseList(value);
		}
		else
		{
			std::printf("unknown option %s\n\n", option.c_str());
			printUsage();
			return 1;
		}
	}

	if (command == "list")
	{
		return runList();
	}

	if (command == "record" && !prefix.empty())
	{
		return runRecord(prefix, outDir, recordFrames, timeoutSeconds, fitWidth);
	}

	if (command == "depth" && !depth.inDir.empty())
	{
		return runDepthBench(depth);
	}

	printUsage();
	return 1;
}
