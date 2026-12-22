#include "launch_options.h"
#include "config.h"
#include <algorithm>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace fs = std::filesystem;

namespace {

bool equalsNoCase(std::string_view a, std::string_view b) {
    return a.size() == b.size() && _strnicmp(a.data(), b.data(), a.size()) == 0;
}

// tokens of valve's keyvalues text format
struct KeyValuesReader {
    enum Token { End, Open, Close, Text };
    std::string_view s;
    size_t i = 0;
    std::string text;

    Token next() {
        while (i < s.size() && strchr(" \t\r\n", s[i])) ++i;
        if (i >= s.size()) return End;
        const char c = s[i++];
        if (c == '{') return Open;
        if (c == '}') return Close;
        if (c != '"') return End; // steam quotes every key and value: the file is damaged
        text.clear();
        for (; i < s.size(); ++i) {
            if (s[i] == '"') {
                ++i;
                return Text;
            }
            if (s[i] == '\\' && i + 1 < s.size()) ++i;
            text += s[i];
        }
        return End;
    }
};

using Path = std::vector<std::string>; // names of the sections around a value, then its own

bool isAt(const Path& path, std::initializer_list<std::string_view> names) {
    return std::equal(path.begin(), path.end(), names.begin(), names.end(), equalsNoCase);
}

// calls onvalue(path, value) for every value until it returns false, the text ends or a damaged spot is reached
template <class OnValue>
void forEachValue(std::string_view keyValues, OnValue&& onValue) {
    KeyValuesReader r{ keyValues };
    Path path;
    for (;;) {
        const auto t = r.next();
        if (t == KeyValuesReader::Close && !path.empty()) {
            path.pop_back();
            continue;
        }
        if (t != KeyValuesReader::Text) return;
        path.push_back(r.text);
        const auto value = r.next();
        if (value == KeyValuesReader::Open) continue;
        if (value != KeyValuesReader::Text || !onValue(path, r.text)) return;
        path.pop_back();
    }
}

// splits at blanks outside of quotes, keeping the quotes
std::vector<std::wstring> splitOptions(const std::wstring& s) {
    std::vector<std::wstring> out(1);
    bool quoted = false;
    for (wchar_t c : s) {
        if (c == L'"') quoted = !quoted;
        if (quoted || !iswspace(c)) out.back() += c;
        else if (!out.back().empty()) out.emplace_back();
    }
    if (out.back().empty()) out.pop_back();
    return out;
}

} // namespace

std::string parseSteamLaunchOptions(std::string_view localConfigVdf) {
    std::string options;
    forEachValue(localConfigVdf, [&](const Path& path, const std::string& value) {
        const bool found = isAt(path, { "UserLocalConfigStore", "Software", "Valve", "Steam", "apps", "1422450", "LaunchOptions" });
        if (found) options = value;
        return !found;
    });
    return options;
}

std::vector<std::string> parseSteamLibraries(std::string_view libraryFoldersVdf) {
    std::vector<std::string> folders;
    forEachValue(libraryFoldersVdf, [&](const Path& path, const std::string& value) {
        if (path.size() == 3 && isAt(path, { "libraryfolders", path[1], "path" })) folders.push_back(value);
        return true;
    });
    return folders;
}

std::wstring findDeadlockGameFolder(const std::wstring& steamFolder) {
    std::ifstream file(fs::path(steamFolder) / L"steamapps" / L"libraryfolders.vdf", std::ios::binary);
    const std::string list{ std::istreambuf_iterator<char>(file), {} };
    std::vector<std::wstring> libraries;
    for (const std::string& folder : parseSteamLibraries(list)) libraries.push_back(fromUtf8(folder));
    libraries.push_back(steamFolder);
    for (const std::wstring& library : libraries) {
        const fs::path game = fs::path(library) / L"steamapps" / L"common" / L"Deadlock" / L"game";
        std::error_code ec;
        if (fs::is_regular_file(game / L"bin" / L"win64" / L"deadlock.exe", ec)) return game.wstring();
    }
    return {};
}

LaunchArguments buildLaunchArguments(const std::optional<std::wstring>& steamOptions, const std::wstring& extraArgs, bool allowSecure) {
    LaunchArguments out;
    std::vector<std::wstring> args = splitOptions(steamOptions.value_or(L"-dx11 -w 1280 -h 1080"));
    out.usedDefault = !steamOptions;
    auto find = [&](const wchar_t* option) {
        return std::find_if(args.begin(), args.end(), [&](const std::wstring& a) { return _wcsicmp(a.c_str(), option) == 0; });
    };

    // steam replaces %command% by the game itself: what stands before it is a wrapper program, not an option for the game
    for (const wchar_t* placeholder : { L"%command%", L"\"%command%\"" }) {
        const auto it = find(placeholder);
        if (it != args.end()) args.erase(args.begin(), it + 1);
    }
    for (auto& a : splitOptions(extraArgs)) args.push_back(std::move(a));

    for (auto it = find(L"-vulkan"); it != args.end(); it = find(L"-vulkan")) {
        args.erase(it);
        out.replacedVulkan = true;
    }
    if (find(L"-dx11") == args.end()) args.push_back(L"-dx11");
    if (!allowSecure && find(L"-insecure") == args.end()) args.push_back(L"-insecure");
    out.insecure = find(L"-insecure") != args.end();

    out.text = L"-steam";
    for (const auto& a : args) out.text += L" " + a;
    return out;
}

bool hasOption(const std::wstring& commandLine, const wchar_t* option) {
    const auto args = splitOptions(commandLine);
    return std::any_of(args.begin(), args.end(), [&](const std::wstring& a) { return _wcsicmp(a.c_str(), option) == 0; });
}
