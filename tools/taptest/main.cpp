#include "Options.h"
#include "PeerSession.h"

#ifdef MIKANTAP_HAS_CODEC
#include "Bench.h"
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace
{
void printUsage()
{
	std::printf("taptest host [options]          create a lobby, print its code, receive\n"
				"taptest join <code> [options]   join a lobby, send\n"
				"taptest bench [options]         encode and decode real video with no network\n"
				"\n"
				"Shared options:\n"
				"  --relay-url <url>              default wss://relay.mikanxr.org\n"
				"  --ice-servers <file>           ICE servers used with whatever the lobby gives\n"
				"  --force-relay                  use only relayed candidates (set on both ends)\n"
				"  --seconds <n>                  run length, default 60\n"
				"  --csv <file>                   per-frame record, written by the host\n"
				"  --adapt on|off                 follow the link's capacity, default on (set on both ends)\n"
				"  --floor-kbps <n>               lowest rate when adapting, default 300 (set on both ends)\n"
				"  --bitrate-kbps <n>             the fixed rate, or the ceiling when adapting, default 8000\n"
				"                                 (set on both ends)\n"
				"  --start-bitrate-kbps <n>       first rate when adapting, default 1000 (set on both ends)\n"
				"\n"
				"Real video options:\n"
				"  --video real|synthetic         what join sends and host expects, default synthetic\n"
#ifdef _WIN32
				"  --encoder <name>               mf-soft, mf-nvidia, mf-amd, mf-intel or nvenc, default mf-soft\n"
#elif defined(__APPLE__)
				"  --encoder <name>               vt or vt-soft, default vt-soft\n"
#else
				"  --encoder <name>               soft, vaapi or nvenc, default soft\n"
#endif
				"  --size <w>x<h>                 picture size, default 1920x1080\n"
				"  --atlas                        right half of the picture is a matte\n"
				"  --rate-mode <mode>             cbr, pcvbr, vbr or lowdelay, default cbr\n"
				"  --buffer-frames <n>            hold the rate buffer to n frames of bitrate\n"
				"  --paced                        bench: feed frames at the frame rate\n"
				"  --intra-refresh <frames>       join and bench: refresh the picture over this many frames,\n"
				"                                 with no keyframe unless one is asked for\n"
				"  --bitrate-steps <schedule>     bench: 8000,10:2000,20:8000\n"
				"  --force-keyframe-at <frame>    bench: ask for a keyframe at this frame\n"
				"  --drop-frame-at <frame>        bench: withhold this frame from the decoder\n"
				"\n"
				"Sender options:\n"
				"  --fps <n>                      default 60\n"
				"  --keyframe-interval <frames>   0 sends keyframes only on request, default 0\n"
				"  --keyframe-ratio <x>           keyframe size over normal frame size, default 20\n"
				"\n"
				"Receiver options:\n"
				"  --drop-percent <x>             drop this share of incoming RTP packets\n"
				"  --drop-seed <n>                seed for the drops, default 1\n"
				"  --nack-delay-ms -1             never ask for a lost packet again\n"
				"  --timeline <file>              per-second record of the rate controller\n"
				"  --link-kbps <schedule>         emulate a slow link: 2000, or 6000,20:2000,40:6000\n"
				"  --link-queue-ms <n>            the emulated link's queue as time, default 200\n");
}

// Options the tool had while these figures were its own to set. The link
// now holds each of them fixed.
const char* removedOptionNote(const std::string& name)
{
	if (name == "--pacing")
		return "the link sends each frame as one burst";
	if (name == "--min-keyframe-gap-ms")
		return "the link passes on a keyframe request at most once in 200 ms";
	if (name == "--keyframe-request-ms")
		return "the link repeats a keyframe request no faster than every 100 ms";
	if (name == "--reorder-hold-ms")
		return "the link always reorders, and gives up on a packet after 100 ms";
	if (name == "--nack-repeat-ms")
		return "the link repeats a retransmission request every 30 ms";
	if (name == "--high-delay-ms" || name == "--low-delay-ms")
		return "the link's rate controller keeps its own thresholds";
	if (name == "--ignore-feedback")
		return "the link follows every bitrate request it receives";
	return nullptr;
}

// Reads "6000,20:2000,40:6000": a rate at the start, then second:rate steps.
bool parseLinkSchedule(const std::string& text, std::vector<std::pair<int, int>>& steps)
{
	size_t offset= 0;

	while (offset <= text.size())
	{
		const size_t comma= text.find(',', offset);
		const std::string item= text.substr(offset, comma == std::string::npos ? std::string::npos : comma - offset);
		const size_t colon= item.find(':');
		const int second= colon == std::string::npos ? 0 : std::atoi(item.substr(0, colon).c_str());
		const int kbps= std::atoi(item.substr(colon == std::string::npos ? 0 : colon + 1).c_str());

		if (kbps <= 0 || (steps.empty() && second != 0))
		{
			return false;
		}

		steps.emplace_back(second, kbps);

		if (comma == std::string::npos)
		{
			break;
		}

		offset= comma + 1;
	}

	return !steps.empty();
}

bool parseOptions(int argc, char** argv, Options& options)
{
	if (argc < 2)
	{
		return false;
	}

	int index= 2;

	if (std::strcmp(argv[1], "host") == 0)
	{
		options.isHost= true;
	}
	else if (std::strcmp(argv[1], "bench") == 0)
	{
		options.isBench= true;
		options.seconds= 10;
	}
	else if (std::strcmp(argv[1], "join") == 0 && argc >= 3)
	{
		options.isHost= false;
		options.lobbyCode= argv[2];
		index= 3;
	}
	else
	{
		return false;
	}

	for (; index < argc; index++)
	{
		const std::string name= argv[index];

		if (name == "--force-relay")
		{
			options.forceRelay= true;
			continue;
		}

		if (name == "--atlas")
		{
			options.isAtlas= true;
			continue;
		}

		if (name == "--paced")
		{
			options.isBenchPaced= true;
			continue;
		}

		if (const char* note= removedOptionNote(name))
		{
			std::printf("%s was removed: %s\n", name.c_str(), note);
			return false;
		}

		if (index + 1 >= argc)
		{
			std::printf("%s needs a value\n", name.c_str());
			return false;
		}

		const char* value= argv[++index];

		if (name == "--relay-url")
			options.relayUrl= value;
		else if (name == "--ice-servers")
			options.iceServersPath= value;
		else if (name == "--seconds")
			options.seconds= std::atoi(value);
		else if (name == "--csv")
			options.csvPath= value;
		else if (name == "--video")
			options.useRealVideo= std::strcmp(value, "real") == 0;
		else if (name == "--encoder")
			options.encoderName= value;
		else if (name == "--size")
		{
			if (std::sscanf(value, "%dx%d", &options.videoWidth, &options.videoHeight) != 2)
			{
				std::printf("--size takes <width>x<height>\n");
				return false;
			}
		}
		else if (name == "--rate-mode")
			options.rateMode= value;
		else if (name == "--buffer-frames")
			options.bufferFrames= std::atoi(value);
		else if (name == "--intra-refresh")
			options.intraRefreshFrames= std::atoi(value);
		else if (name == "--bitrate-steps")
		{
			if (!parseLinkSchedule(value, options.bitrateSteps))
			{
				std::printf("bad bitrate schedule %s\n", value);
				return false;
			}
		}
		else if (name == "--force-keyframe-at")
			options.forceKeyframeAt= std::atoi(value);
		else if (name == "--drop-frame-at")
			options.dropFrameAt= std::atoi(value);
		else if (name == "--adapt")
			options.adapt= std::strcmp(value, "off") != 0;
		else if (name == "--floor-kbps")
			options.floorKbps= std::atoi(value);
		else if (name == "--start-bitrate-kbps")
			options.startBitrateKbps= std::atoi(value);
		else if (name == "--link-kbps")
		{
			if (!parseLinkSchedule(value, options.linkSteps))
			{
				std::printf("bad link schedule %s\n", value);
				return false;
			}
		}
		else if (name == "--link-queue-ms")
			options.linkQueueMs= std::atoi(value);
		else if (name == "--timeline")
			options.timelinePath= value;
		else if (name == "--bitrate-kbps")
			options.bitrateKbps= std::atoi(value);
		else if (name == "--fps")
			options.fps= std::atoi(value);
		else if (name == "--keyframe-interval")
			options.keyframeInterval= std::atoi(value);
		else if (name == "--keyframe-ratio")
			options.keyframeRatio= std::atof(value);
		else if (name == "--drop-percent")
			options.dropPercent= std::atof(value);
		else if (name == "--drop-seed")
			options.dropSeed= uint32_t(std::strtoul(value, nullptr, 10));
		else if (name == "--nack-delay-ms")
		{
			// The delay itself is the link's to set. Only "never" is left.
			if (std::atoi(value) >= 0)
			{
				std::printf("--nack-delay-ms only takes -1: the link asks again after 5 ms\n");
				return false;
			}

			options.disableRetransmission= true;
		}
		else
		{
			std::printf("unknown option %s\n", name.c_str());
			return false;
		}
	}

	return options.seconds > 0 && options.fps > 0 && options.bitrateKbps > 0;
}
} // namespace

int main(int argc, char** argv)
{
	Options options;

	if (!parseOptions(argc, argv, options))
	{
		printUsage();
		return 2;
	}

	if (options.isBench)
	{
#ifdef MIKANTAP_HAS_CODEC
		return runBench(options);
#else
		std::printf("bench needs a build with the codec library\n");
		return 2;
#endif
	}

	PeerSession session(options);
	return session.run();
}
