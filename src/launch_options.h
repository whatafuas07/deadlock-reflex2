#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// deadlock's launch options as set in steam, from the text of steam's localconfig.vdf. "" when none are set
std::string parseSteamLaunchOptions(std::string_view localConfigVdf);

// folders of all steam libraries, from the text of steam's libraryfolders.vdf
std::vector<std::string> parseSteamLibraries(std::string_view libraryFoldersVdf);

// ...\\deadlock\\game in one of the libraries of this steam installation, "" when deadlock is not installed
std::wstring findDeadlockGameFolder(const std::wstring& steamFolder);

struct LaunchArguments {
    std::wstring text;           // everything after the path of deadlock.exe
    bool usedDefault = false;    // steam's settings could not be read
    bool replacedVulkan = false; // steam's options ask for vulkan, but the mod hooks dx11
    bool insecure = false;       // vac is off for this launch
};

// command line for this launch only; nothing in steam or deadlock is changed. a player without launch options gets just what the mod
// needs, so that deadlock keeps its own resolution. steamoptions is empty when steam's settings could not be read.
LaunchArguments buildLaunchArguments(const std::optional<std::wstring>& steamOptions, const std::wstring& extraArgs, bool allowSecure);

// true when the option stands on its own in this command line, upper or lower case
bool hasOption(const std::wstring& commandLine, const wchar_t* option);
