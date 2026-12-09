#pragma once

#include <string>

// What the window remembers between runs, kept as a small JSON file in
// %APPDATA%\MikanTap, or ~/.config/MikanTap on Linux, beside Dear ImGui's own
// ini file.

namespace mikantap::app
{
constexpr const char* k_defaultRelayUrl= "wss://relay.mikanxr.org";

struct AppSettings
{
	std::string relayUrl= k_defaultRelayUrl;
	std::string displayName;
	std::string lastSender;
	// The code last connected with. An editor that keeps its invitation open
	// gives the same code each time, so it is offered again.
	std::string lastLobbyCode;
	// Send a Mikan client that connects to this machine, where the default
	// sends a Spout sender
	bool isClientMode= false;
};

// The name this end goes by when the person gave none: the computer's name
std::string getComputerName();

// The folder the settings are kept in, made if it is missing. Empty when there
// is no such folder.
std::string getSettingsFolder();

// Leaves the defaults in place for anything the file does not hold
AppSettings loadAppSettings(const std::string& folder);
void saveAppSettings(const std::string& folder, const AppSettings& settings);
} // namespace mikantap::app
