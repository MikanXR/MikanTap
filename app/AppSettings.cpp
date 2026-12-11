#include "AppSettings.h"

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>

#include <shlobj.h>
#else
#include <unistd.h>

#include <cstdlib>
#endif

#include <filesystem>
#include <fstream>
#include <system_error>

namespace mikantap::app
{
namespace
{
constexpr const char* k_settingsFileName= "settings.json";

// The paths are UTF-8 in this program. Windows wants UTF-16, and Linux takes
// them as they are.
std::filesystem::path makeSettingsPath(const std::string& folder)
{
	return std::filesystem::path(std::u8string(folder.begin(), folder.end())) / k_settingsFileName;
}

void readString(const nlohmann::json& object, const char* name, std::string& outValue)
{
	const auto field= object.find(name);

	if (field != object.end() && field->is_string())
	{
		outValue= field->get<std::string>();
	}
}
} // namespace

#ifdef _WIN32
std::string getComputerName()
{
	char name[MAX_COMPUTERNAME_LENGTH + 1]= {};
	DWORD size= DWORD(sizeof(name));

	return GetComputerNameA(name, &size) ? std::string(name) : std::string("MikanTap");
}

// %APPDATA%. Empty when there is no such folder.
std::filesystem::path getConfigRoot()
{
	PWSTR appData= nullptr;

	if (FAILED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData)))
	{
		CoTaskMemFree(appData);
		return std::filesystem::path();
	}

	const std::filesystem::path root(appData);

	CoTaskMemFree(appData);
	return root;
}
#else
std::string getComputerName()
{
	char name[256]= {};

	return gethostname(name, sizeof(name) - 1) == 0 && name[0] != 0 ? std::string(name) : std::string("MikanTap");
}

// On macOS ~/Library/Application Support. On Linux $XDG_CONFIG_HOME, or
// ~/.config where that is not set. Empty when it cannot be told.
std::filesystem::path getConfigRoot()
{
#ifdef __APPLE__
	const char* home= std::getenv("HOME");

	return home != nullptr && home[0] != 0 ? std::filesystem::path(home) / "Library" / "Application Support"
										   : std::filesystem::path();
#else
	const char* configHome= std::getenv("XDG_CONFIG_HOME");

	if (configHome != nullptr && configHome[0] == '/')
	{
		return std::filesystem::path(configHome);
	}

	const char* home= std::getenv("HOME");

	return home != nullptr && home[0] != 0 ? std::filesystem::path(home) / ".config" : std::filesystem::path();
#endif
}
#endif

std::string getSettingsFolder()
{
	const std::filesystem::path root= getConfigRoot();

	if (root.empty())
	{
		return std::string();
	}

	const std::filesystem::path folder= root / "MikanTap";

	std::error_code error;
	std::filesystem::create_directories(folder, error);

	if (error)
	{
		return std::string();
	}

	const std::u8string text= folder.u8string();
	return std::string(text.begin(), text.end());
}

AppSettings loadAppSettings(const std::string& folder)
{
	AppSettings settings;

	if (folder.empty())
	{
		return settings;
	}

	std::ifstream file(makeSettingsPath(folder));

	if (!file)
	{
		return settings;
	}

	const nlohmann::json document= nlohmann::json::parse(file, nullptr, false);

	if (document.is_object())
	{
		readString(document, "relayUrl", settings.relayUrl);
		readString(document, "displayName", settings.displayName);
		readString(document, "lastSender", settings.lastSender);
		readString(document, "lastLobbyCode", settings.lastLobbyCode);

		const auto isClientMode= document.find("isClientMode");

		if (isClientMode != document.end() && isClientMode->is_boolean())
		{
			settings.isClientMode= isClientMode->get<bool>();
		}
	}

	return settings;
}

void saveAppSettings(const std::string& folder, const AppSettings& settings)
{
	if (folder.empty())
	{
		return;
	}

	nlohmann::ordered_json document;

	document["relayUrl"]= settings.relayUrl;
	document["displayName"]= settings.displayName;
	document["lastSender"]= settings.lastSender;
	document["lastLobbyCode"]= settings.lastLobbyCode;
	document["isClientMode"]= settings.isClientMode;

	std::ofstream file(makeSettingsPath(folder));
	file << document.dump(1, '\t') << "\n";
}
} // namespace mikantap::app
