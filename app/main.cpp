#include "AppSettings.h"
#include "CaptureSource.h"
#include "Headless.h"
#include "TapWindow.h"

#include <cstdio>
#include <cstdlib>
#include <string>

// MikanTap: reads one sender and sends its pictures to a MikanXR editor on
// another machine, where they are the texture of a Remote Shared source. A
// sender is a Spout2 sender on Windows, a PipeWire video node on Linux and a
// Syphon server on macOS.
//
// With no arguments it opens a window. --headless runs it from a console.

using namespace mikantap::app;

namespace
{
//-- Command line -----

struct CommandLine
{
	bool isHeadless= false;
	bool isCaptureCheck= false;
	HeadlessOptions options;
};

void printUsage()
{
	std::printf("MikanTap " MIKANTAP_VERSION "\n"
				"\n"
				"MikanTap                       open the window\n"
				"MikanTap --headless --code <code> --sender <name> [options]\n"
#ifdef _WIN32
				"                               send a Spout sender to an editor with no window\n"
#elif defined(__APPLE__)
				"                               send a Syphon server to an editor with no window\n"
#else
				"                               send a PipeWire video node to an editor with no window\n"
#endif
				"MikanTap --headless --code <code> --mode client [options]\n"
				"                               stand in for the editor and send the Mikan client that connects\n"
				"MikanTap --headless --capture-check --sender <name> --seconds <n>\n"
				"                               only read the sender and print the test picture's frame index\n"
				"MikanTap --list-senders        print the names of the senders running now\n"
				"MikanTap --version             print the version\n"
				"MikanTap --help                print this\n"
				"\n"
				"  --relay <url>          default %s\n"
				"  --name <display name>  the name the editor shows, default the computer's name\n"
				"  --seconds <n>          run length, default 0: until Ctrl+C\n"
				"  --force-relay          take only a path through the relay's TURN servers\n"
				"  --mode picture|client  what is sent: one sender's picture, the default, or a Mikan client.\n"
				"                         spout is another name for picture\n"
				"  --client-port <n>      where a Mikan client finds the stand-in, default the editor's 8080\n"
				"  --cpu-atlas            copy every picture to memory and build the frame there\n"
				"  --frame-log <path>     write one row for each frame sent to a CSV file, for measuring\n",
				k_defaultRelayUrl);
}

bool parseCommandLine(int argc, char** argv, CommandLine& commandLine)
{
	for (int index= 1; index < argc; index++)
	{
		const std::string name= argv[index];

		if (name == "--headless")
		{
			commandLine.isHeadless= true;
			continue;
		}

		if (name == "--capture-check")
		{
			commandLine.isCaptureCheck= true;
			continue;
		}

		if (name == "--force-relay")
		{
			commandLine.options.forceRelay= true;
			continue;
		}

		if (name == "--cpu-atlas")
		{
			commandLine.options.useProcessorAtlas= true;
			continue;
		}

		if (index + 1 >= argc)
		{
			return false;
		}

		const char* value= argv[++index];

		if (name == "--code")
		{
			commandLine.options.lobbyCode= value;
		}
		else if (name == "--sender")
		{
			commandLine.options.senderName= value;
		}
		else if (name == "--relay")
		{
			commandLine.options.relayUrl= value;
		}
		else if (name == "--name")
		{
			commandLine.options.displayName= value;
		}
		else if (name == "--seconds")
		{
			commandLine.options.seconds= std::atoi(value);
		}
		else if (name == "--mode")
		{
			if (std::string(value) != "client" && std::string(value) != "spout" && std::string(value) != "picture")
			{
				return false;
			}

			commandLine.options.isClientMode= std::string(value) == "client";
		}
		else if (name == "--client-port")
		{
			commandLine.options.clientPort= std::atoi(value);
		}
		else if (name == "--frame-log")
		{
			commandLine.options.frameLogPath= value;
		}
		else
		{
			return false;
		}
	}

	if (!commandLine.isHeadless)
	{
		return argc == 1;
	}

	if (commandLine.options.seconds < 0 || commandLine.options.clientPort < 0 || commandLine.options.clientPort > 65535)
	{
		return false;
	}

	// A client is found by its connecting, so client mode names no sender.
	if (commandLine.options.isClientMode)
	{
		return !commandLine.isCaptureCheck && !commandLine.options.lobbyCode.empty();
	}

	if (commandLine.options.senderName.empty())
	{
		return false;
	}

	return commandLine.isCaptureCheck ? commandLine.options.seconds > 0 : !commandLine.options.lobbyCode.empty();
}
} // namespace

int main(int argc, char** argv)
{
	// Answered before anything else is read, and with no window or graphics
	// card, so it also tells whether the program starts at all
	if (argc == 2 && std::string(argv[1]) == "--version")
	{
		std::printf("MikanTap " MIKANTAP_VERSION "\n");
		return 0;
	}

	if (argc == 2 && std::string(argv[1]) == "--help")
	{
		printUsage();
		return 0;
	}

	if (argc == 2 && std::string(argv[1]) == "--list-senders")
	{
		for (const std::string& name : listSenders())
		{
			std::printf("%s\n", name.c_str());
		}

		return 0;
	}

	CommandLine commandLine;

	if (!parseCommandLine(argc, argv, commandLine))
	{
		printUsage();
		return 1;
	}

	if (!commandLine.isHeadless)
	{
#ifdef MIKANTAP_HAS_WINDOW
		return runTapWindow();
#else
		std::printf("this build of MikanTap has no window. Run it with --headless.\n\n");
		printUsage();
		return 1;
#endif
	}

	HeadlessOptions& options= commandLine.options;

	if (options.relayUrl.empty())
	{
		options.relayUrl= k_defaultRelayUrl;
	}

	if (options.displayName.empty())
	{
		options.displayName= getComputerName();
	}

	return commandLine.isCaptureCheck ? runCaptureCheck(options) : runHeadless(options);
}
