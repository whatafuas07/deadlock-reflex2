#include "config.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

static std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

static bool extractTokenAfterKey(const std::string& text, const std::string& key, std::string& outToken) {
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        size_t cmt = line.find("//");
        if (cmt != std::string::npos) line.resize(cmt);
        size_t pos = line.find(key);
        if (pos == std::string::npos) continue;
        if (pos > 0) {
            char prev = line[pos - 1];
            if ((prev >= 'a' && prev <= 'z') || (prev >= 'A' && prev <= 'Z') || (prev >= '0' && prev <= '9') || prev == '_')
                continue;
        }
        size_t after = pos + key.size();
        if (after < line.size()) {
            char next = line[after];
            if ((next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z') || (next >= '0' && next <= '9') || next == '_')
                continue;
        }
        std::string rest = line.substr(after);
        for (char& ch : rest) {
            if (ch == '=' || ch == '"') ch = ' ';
        }
        rest = trim(rest);
        if (rest.empty()) continue;
        // take first whitespace-delimited token
        size_t sp = rest.find_first_of(" \t\r\n");
        outToken = (sp == std::string::npos) ? rest : rest.substr(0, sp);
        return !outToken.empty();
    }
    return false;
}

static bool extractQuotedFloatAfterKey(const std::string& text, const std::string& key, float& outVal) {
    std::string tok;
    if (!extractTokenAfterKey(text, key, tok)) return false;
    char* endp = nullptr;
    float v = std::strtof(tok.c_str(), &endp);
    if (endp != tok.c_str() && std::isfinite(v)) {
        outVal = v;
        return true;
    }
    return false;
}

static bool extractQuotedBoolAfterKey(const std::string& text, const std::string& key, bool& outVal) {
    std::string tok;
    if (!extractTokenAfterKey(text, key, tok)) return false;
    if (tok == "1" || tok == "true" || tok == "TRUE" || tok == "True") {
        outVal = true;
        return true;
    }
    if (tok == "0" || tok == "false" || tok == "FALSE" || tok == "False") {
        outVal = false;
        return true;
    }
    return false;
}

bool parseCitadelHeroSettingsText(const std::string& wholeText, float& outSens, float& outYScale, float* outZoomRatio) {
    // the file has a block "base" for all heroes and a block "heroes" for those with settings of their own (see mousegain for them)
    const size_t base = wholeText.find("base"), heroes = wholeText.find("heroes");
    const std::string text = heroes == std::string::npos ? wholeText
                           : base < heroes ? wholeText.substr(0, heroes)
                           : base != std::string::npos ? wholeText.substr(base) : std::string();
    bool foundAny = false;
    float s = 0.0f;
    if (extractQuotedFloatAfterKey(text, "mouse_sensitivity", s) && s > 0.001f && s < 100.0f) {
        outSens = s;
        foundAny = true;
    }
    float ys = 0.0f;
    if (extractQuotedFloatAfterKey(text, "mouse_sensitivity_y_scale", ys) && ys > 0.01f && ys < 20.0f) {
        outYScale = ys;
        foundAny = true;
    }
    if (outZoomRatio) {
        float zr = 0.0f;
        if (extractQuotedFloatAfterKey(text, "mouse_zoom_sensitivity_ratio", zr) && zr > 0.01f && zr < 10.0f) {
            *outZoomRatio = zr;
            foundAny = true;
        }
    }
    return foundAny;
}

bool parseUserConvarsText(const std::string& text, UserConvarsParsed& out) {
    bool foundAny = false;
    float v = 0.0f;
    if (extractQuotedFloatAfterKey(text, "sensitivity", v) && v > 0.001f && v < 100.0f) {
        out.hasSens = true; out.sensitivity = v; foundAny = true;
    }
    if (extractQuotedFloatAfterKey(text, "sensitivity_y_scale", v) && v > 0.01f && v < 20.0f) {
        out.hasYScale = true; out.yScale = v; foundAny = true;
    }
    if (extractQuotedFloatAfterKey(text, "zoom_sensitivity_ratio", v) && v > 0.01f && v < 10.0f) {
        out.hasZoomRatio = true; out.zoomRatio = v; foundAny = true;
    }
    if (extractQuotedFloatAfterKey(text, "m_yaw", v) && v > 0.0001f && v < 1.0f) {
        out.hasMYaw = true; out.mYaw = v; foundAny = true;
    }
    if (extractQuotedFloatAfterKey(text, "m_pitch", v) && v > 0.0001f && v < 1.0f) {
        out.hasMPitch = true; out.mPitch = v; foundAny = true;
    }
    if (extractQuotedFloatAfterKey(text, "citadel_camera_hero_fov", v) && v >= 30.0f && v <= 150.0f) {
        out.hasHeroFov = true; out.heroFovDeg = v; foundAny = true;
    }
    bool inv = false;
    if (extractQuotedBoolAfterKey(text, "citadel_camera_pitch_inverted", inv)) {
        out.hasInvertPitch = true; out.invertPitch = inv; foundAny = true;
    } else if (extractQuotedBoolAfterKey(text, "mouse_inverty", inv)) {
        out.hasInvertPitch = true; out.invertPitch = inv; foundAny = true;
    }
    return foundAny;
}

bool parseGameInfoAspectText(const std::string& text, float& outAspect) {
    float a = 0.0f;
    if (extractQuotedFloatAfterKey(text, "r_aspectratio", a) && a >= 0.5f && a <= 6.0f) {
        outAspect = a;
        return true;
    }
    return false;
}

static float clampf(float v, float lo, float hi) {
    if (!std::isfinite(v)) return lo;
    return std::max(lo, std::min(hi, v));
}

bool parseIniText(const std::string& text, ModConfig& cfg) {
    std::istringstream iss(text);
    std::string line;
    bool parsedAny = false;
    while (std::getline(iss, line)) {
        size_t semi = line.find_first_of(";#");
        if (semi != std::string::npos) line.resize(semi);
        line = trim(line);
        if (line.empty() || line[0] == '[') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq));
        std::string v = trim(line.substr(eq + 1));
        if (k.empty() || v.empty()) continue;

        auto parseBool = [](const std::string& x) -> bool {
            return (x == "1" || x == "true" || x == "TRUE" || x == "True" || x == "on" || x == "ON");
        };
        auto parseFloat = [](const std::string& x, float fallback) -> float {
            char* ep = nullptr;
            float fv = std::strtof(x.c_str(), &ep);
            return (ep != x.c_str() && std::isfinite(fv)) ? fv : fallback;
        };

        parsedAny = true;
        if (k == "Enabled") cfg.enabled = parseBool(v);
        else if (k == "WarpStrength") cfg.warpStrength = clampf(parseFloat(v, cfg.warpStrength), 0.0f, 1.0f);
        else if (k == "UseAutoProj") cfg.useAutoProj = parseBool(v);
        else if (k == "AutoZoomScale") cfg.autoZoomScale = parseBool(v);
        else if (k == "FovYDeg") cfg.fovYDeg = clampf(parseFloat(v, cfg.fovYDeg), 30.0f, 130.0f);
        else if (k == "AspectOverride") cfg.aspectOverride = clampf(parseFloat(v, cfg.aspectOverride), 0.0f, 6.0f);
        else if (k == "SensitivityOverride") cfg.sensOverride = clampf(parseFloat(v, cfg.sensOverride), 0.0f, 50.0f);
        else if (k == "YSensScaleOverride") cfg.ySensScaleOverride = clampf(parseFloat(v, cfg.ySensScaleOverride), 0.0f, 10.0f);
        else if (k == "ZoomSensRatioOverride") cfg.zoomSensRatioOverride = clampf(parseFloat(v, cfg.zoomSensRatioOverride), 0.0f, 5.0f);
        else if (k == "MYaw") cfg.mYaw = clampf(parseFloat(v, cfg.mYaw), 0.0001f, 1.0f);
        else if (k == "MPitch") cfg.mPitch = clampf(parseFloat(v, cfg.mPitch), 0.0001f, 1.0f);
        else if (k == "DeadlockSensScale") cfg.deadlockSensScale = clampf(parseFloat(v, cfg.deadlockSensScale), 0.25f, 4.0f);
        else if (k == "UseAutoInvertPitch") cfg.useAutoInvertPitch = parseBool(v);
        else if (k == "InvertPitchOverride") cfg.invertPitchOverride = parseBool(v);
        else if (k == "MaxWarpDeg") cfg.maxWarpDeg = clampf(parseFloat(v, cfg.maxWarpDeg), 0.5f, 30.0f);
        else if (k == "OrbitAroundHero") cfg.orbitEnabled = parseBool(v);
        else if (k == "LateMouseRead") cfg.lateMouseRead = parseBool(v);
        else if (k == "NearMaskEnabled") cfg.nearMaskEnabled = parseBool(v);
        else if (k == "NearMaskDepth") cfg.nearMaskDepth = clampf(parseFloat(v, cfg.nearMaskDepth), 0.005f, 0.99f);
        else if (k == "ShowMenuButtonWhenCursor") cfg.showMenuButtonWhenCursor = parseBool(v);
        else if (k == "ShowGameplayBadge") cfg.showGameplayBadge = parseBool(v);
        else if (k == "MenuHotkey") cfg.menuHotkey = std::strtol(v.c_str(), nullptr, 0);
        else if (k == "ToggleHotkey") cfg.toggleHotkey = std::strtol(v.c_str(), nullptr, 0);
    }
    return parsedAny;
}

std::string serializeIniText(const ModConfig& cfg) {
    char buf[2560];
    snprintf(buf, sizeof(buf),
        "; Deadlock Reflex 2 (unofficial mod) - settings\n"
        "; Press F8 (or Insert) in-game to open the settings menu, F9 to toggle live.\n"
        "[Reflex2]\n"
        "Enabled=%d\n"
        "WarpStrength=%.3f\n"
        "UseAutoProj=%d\n"
        "AutoZoomScale=%d\n"
        "FovYDeg=%.2f\n"
        "AspectOverride=%.4f\n"
        "SensitivityOverride=%.4f\n"
        "YSensScaleOverride=%.4f\n"
        "ZoomSensRatioOverride=%.4f\n"
        "MYaw=%.5f\n"
        "MPitch=%.5f\n"
        "DeadlockSensScale=%.3f\n"
        "UseAutoInvertPitch=%d\n"
        "InvertPitchOverride=%d\n"
        "MaxWarpDeg=%.2f\n"
        "OrbitAroundHero=%d\n"
        "LateMouseRead=%d\n"
        "NearMaskEnabled=%d\n"
        "NearMaskDepth=%.4f\n"
        "ShowMenuButtonWhenCursor=%d\n"
        "ShowGameplayBadge=%d\n"
        "MenuHotkey=0x%X\n"
        "ToggleHotkey=0x%X\n",
        cfg.enabled ? 1 : 0,
        cfg.warpStrength,
        cfg.useAutoProj ? 1 : 0,
        cfg.autoZoomScale ? 1 : 0,
        cfg.fovYDeg,
        cfg.aspectOverride,
        cfg.sensOverride,
        cfg.ySensScaleOverride,
        cfg.zoomSensRatioOverride,
        cfg.mYaw,
        cfg.mPitch,
        cfg.deadlockSensScale,
        cfg.useAutoInvertPitch ? 1 : 0,
        cfg.invertPitchOverride ? 1 : 0,
        cfg.maxWarpDeg,
        cfg.orbitEnabled ? 1 : 0,
        cfg.lateMouseRead ? 1 : 0,
        cfg.nearMaskEnabled ? 1 : 0,
        cfg.nearMaskDepth,
        cfg.showMenuButtonWhenCursor ? 1 : 0,
        cfg.showGameplayBadge ? 1 : 0,
        cfg.menuHotkey,
        cfg.toggleHotkey);
    return buf;
}

static std::string readWholeFile(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

std::wstring steamFolder() {
    HKEY hk = nullptr;
    wchar_t buf[MAX_PATH]{};
    DWORD sz = sizeof(buf);
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_READ, &hk) == ERROR_SUCCESS) {
        if (RegQueryValueExW(hk, L"SteamPath", nullptr, nullptr, (LPBYTE)buf, &sz) == ERROR_SUCCESS) {
            RegCloseKey(hk);
            return buf;
        }
        RegCloseKey(hk);
    }
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", 0, KEY_READ, &hk) == ERROR_SUCCESS) {
        sz = sizeof(buf);
        if (RegQueryValueExW(hk, L"InstallPath", nullptr, nullptr, (LPBYTE)buf, &sz) == ERROR_SUCCESS) {
            RegCloseKey(hk);
            return buf;
        }
        RegCloseKey(hk);
    }
    return L"C:\\Program Files (x86)\\Steam";
}

static DWORD queryActiveSteamUserId() {
    HKEY hk = nullptr;
    DWORD activeUser = 0;
    DWORD sz = sizeof(activeUser);
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess", 0, KEY_READ, &hk) == ERROR_SUCCESS) {
        RegQueryValueExW(hk, L"ActiveUser", nullptr, nullptr, reinterpret_cast<LPBYTE>(&activeUser), &sz);
        RegCloseKey(hk);
    }
    return activeUser;
}

static fs::path findBestSteamUserFile(const fs::path& userdata, DWORD activeUid, const fs::path& relPath) {
    std::error_code ec;
    if (activeUid != 0) {
        fs::path activeCand = userdata / std::to_wstring(activeUid) / relPath;
        if (fs::is_regular_file(activeCand, ec)) return activeCand;
    }
    fs::path bestFile;
    fs::file_time_type bestTime{};
    if (fs::exists(userdata, ec)) {
        for (fs::directory_iterator entry(userdata, ec), end; entry != end; entry.increment(ec)) {
            fs::path cand = entry->path() / relPath;
            if (fs::is_regular_file(cand, ec)) {
                auto ft = fs::last_write_time(cand, ec);
                if (bestFile.empty() || ft > bestTime) {
                    bestFile = cand;
                    bestTime = ft;
                }
            }
        }
    }
    return bestFile;
}

std::string readSteamUserFile(const std::wstring& relPath) {
    return readWholeFile(findBestSteamUserFile(fs::path(steamFolder()) / "userdata", queryActiveSteamUserId(), relPath));
}

void autoDetectDeadlockSettings(ModConfig& cfg, const std::wstring& steam, const std::wstring& deadlockGameFolder) {
    fs::path userdata = fs::path(steam) / "userdata";
    DWORD activeUid = queryActiveSteamUserId();

    // 1. read user_convars_0_slot0.vcfg (m_yaw, m_pitch, invert pitch, fallback sensitivity & zoom ratio)
    fs::path convarsFile = findBestSteamUserFile(userdata, activeUid, fs::path("1422450") / "local" / "cfg" / "user_convars_0_slot0.vcfg");
    if (convarsFile.empty()) {
        convarsFile = findBestSteamUserFile(userdata, activeUid, fs::path("1422450") / "remote" / "user_convars.vcfg");
    }
    if (!convarsFile.empty()) {
        UserConvarsParsed uc{};
        if (parseUserConvarsText(readWholeFile(convarsFile), uc)) {
            if (uc.hasSens) cfg.detectedSensitivity = uc.sensitivity;
            if (uc.hasYScale) cfg.detectedYSensScale = uc.yScale;
            if (uc.hasZoomRatio) cfg.detectedZoomSensRatio = uc.zoomRatio;
            if (uc.hasMYaw) cfg.mYaw = uc.mYaw;
            if (uc.hasMPitch) cfg.mPitch = uc.mPitch;
            if (uc.hasInvertPitch) cfg.detectedInvertPitch = uc.invertPitch;
            if (uc.hasHeroFov) cfg.detectedHeroFovDeg = uc.heroFovDeg;
            cfg.foundUserConvarsFile = true;
        }
    }

    // 2. auto-detect sensitivity & zoom ratio from citadel_hero_settings.lst (takes priority for hero base sens)
    fs::path heroFile = findBestSteamUserFile(userdata, activeUid, fs::path("1422450") / "remote" / "cfg" / "citadel_hero_settings.lst");
    if (!heroFile.empty()) {
        std::string txt = readWholeFile(heroFile);
        float s = cfg.detectedSensitivity, ys = cfg.detectedYSensScale, zr = cfg.detectedZoomSensRatio;
        if (parseCitadelHeroSettingsText(txt, s, ys, &zr)) {
            cfg.detectedSensitivity = s;
            cfg.detectedYSensScale = ys;
            cfg.detectedZoomSensRatio = zr;
            cfg.foundSensitivityFile = true;
            cfg.sensitivitySource = toUtf8(heroFile.wstring());
        }
    }

    // 3. auto-detect r_aspectratio from game/citadel/gameinfo.gi
    const fs::path gameInfo = fs::path(deadlockGameFolder) / "citadel" / "gameinfo.gi";
    float aspect = 0.0f;
    if (parseGameInfoAspectText(readWholeFile(gameInfo), aspect)) {
        cfg.detectedAspectRatio = aspect;
        cfg.foundGameInfoAspect = true;
        cfg.gameInfoSource = toUtf8(gameInfo.wstring());
    }
}

bool loadConfigFile(const std::wstring& iniPath, ModConfig& cfg) {
    std::string txt = readWholeFile(fs::path(iniPath));
    if (txt.empty()) return false;
    return parseIniText(txt, cfg);
}

bool saveConfigFile(const std::wstring& iniPath, const ModConfig& cfg) {
    std::ofstream ofs(fs::path(iniPath), std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    std::string s = serializeIniText(cfg);
    ofs.write(s.data(), s.size());
    return ofs.good();
}

std::wstring getModuleDirectory(void* hModule) {
    wchar_t buf[MAX_PATH]{};
    if (GetModuleFileNameW(static_cast<HMODULE>(hModule), buf, MAX_PATH) == 0) return L".";
    return fs::path(buf).parent_path().wstring();
}

std::string toUtf8(const std::wstring& text) {
    std::string out((size_t)WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0, nullptr, nullptr), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(), out.data(), (int)out.size(), nullptr, nullptr);
    return out;
}

std::wstring fromUtf8(const std::string& text) {
    std::wstring out((size_t)MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), out.data(), (int)out.size());
    return out;
}
