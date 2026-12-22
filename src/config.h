#pragma once
#include <cstdint>
#include <string>

struct ModConfig {
    // master toggles
    bool  enabled = true;
    float warpStrength = 1.0f;          // 0.0 .. 1.0

    // camera / calibration
    bool  useAutoProj = true;           // auto-read live p00/p11/znear/pitch from deadlock g-buffer cb (0 gpu stall)
    bool  autoZoomScale = true;         // auto-scale angular sensitivity during ads / scope zoom
    float fovYDeg = 73.7f;              // vertical fov when useautoproj is off (73.7 = hero fov 90 on a 16:9 screen)
    float aspectOverride = 0.0f;        // 0 = auto from live shader projection or swapchain aspect
    float sensOverride = 0.0f;          // 0 = auto from steam citadel_hero_settings.lst / user_convars
    float ySensScaleOverride = 0.0f;    // 0 = auto from steam citadel_hero_settings.lst
    float zoomSensRatioOverride = 0.0f; // 0 = auto from steam citadel_hero_settings.lst
    float mYaw = 0.022f;                // source 2 m_yaw cvar (deg/count)
    float mPitch = 0.022f;              // source 2 m_pitch cvar (deg/count)
    float deadlockSensScale = 2.0f;     // deadlock applies 2.0x source m_yaw/m_pitch (verified: 0.044*sens deg/count)
    bool  useAutoInvertPitch = true;    // auto-read citadel_camera_pitch_inverted / mouse_inverty
    bool  invertPitchOverride = false;  // used when useautoinvertpitch == false
    float maxWarpDeg = 12.0f;           // safety clamp per axis (degrees)

    // turning also moves the camera on a circle around the hero; without it near things slide with the view
    bool  orbitEnabled = true;

    // when the graphics card is the limit: let it catch up before the mouse is read
    bool  lateMouseRead = true;

    // optional near-depth hero/foreground nowarpmask
    bool  nearMaskEnabled = false;
    float nearMaskDepth = 0.055f;       // reverse-z threshold (znear=7.0 -> 0.055 ~= 127 hammer units = hero body)

    // ui options
    bool  showMenuButtonWhenCursor = true;
    bool  showGameplayBadge = false;
    int   menuHotkey = 0x77;            // vk_f8
    int   toggleHotkey = 0x78;          // vk_f9

    // auto-detected read-only values from deadlock's steam / gameinfo configs
    float detectedSensitivity = 1.25f;  // these are deadlock's own defaults
    float detectedYSensScale = 1.0f;
    float detectedZoomSensRatio = 1.0f;
    bool  detectedInvertPitch = false;
    float detectedAspectRatio = 0.0f;   // r_aspectratio of an installed game config, 0 = the window's
    float detectedHeroFovDeg = 90.0f;   // citadel_camera_hero_fov
    bool  foundSensitivityFile = false;
    bool  foundUserConvarsFile = false;
    bool  foundGameInfoAspect = false;
    std::string sensitivitySource;
    std::string gameInfoSource;

    // runtime-only test / verification controls (never persisted to ini)
    float testYawDeg = 0.0f;
    float testPitchDeg = 0.0f;
    bool  holdSimulation = true;        // see simulationgate

    float effectiveSensitivity() const {
        return (sensOverride > 0.0001f) ? sensOverride : detectedSensitivity;
    }
    float effectiveYSensScale() const {
        return (ySensScaleOverride > 0.0001f) ? ySensScaleOverride : detectedYSensScale;
    }
    float effectiveZoomSensRatio() const {
        return (zoomSensRatioOverride > 0.0001f) ? zoomSensRatioOverride : detectedZoomSensRatio;
    }
    bool effectiveInvertPitch() const {
        return useAutoInvertPitch ? detectedInvertPitch : invertPitchOverride;
    }
    float effectiveAspect(uint32_t w, uint32_t h) const {
        if (aspectOverride > 0.1f) return aspectOverride;
        return (h > 0) ? (float(w) / float(h)) : (16.0f / 9.0f);
    }
};

struct UserConvarsParsed {
    bool  hasSens = false;
    float sensitivity = 1.25f;
    bool  hasYScale = false;
    float yScale = 1.0f;
    bool  hasZoomRatio = false;
    float zoomRatio = 1.0f;
    bool  hasMYaw = false;
    float mYaw = 0.022f;
    bool  hasMPitch = false;
    float mPitch = 0.022f;
    bool  hasInvertPitch = false;
    bool  invertPitch = false;
    bool  hasHeroFov = false;
    float heroFovDeg = 90.0f;
};

// pure helpers (also covered by automated unit tests)
bool parseCitadelHeroSettingsText(const std::string& text, float& outSens, float& outYScale, float* outZoomRatio = nullptr);
bool parseUserConvarsText(const std::string& text, UserConvarsParsed& out);
bool parseGameInfoAspectText(const std::string& text, float& outAspect);
bool parseIniText(const std::string& text, ModConfig& cfg);
std::string serializeIniText(const ModConfig& cfg);

// filesystem helpers
// reads the player's settings from the files of steam and of ...\deadlock\game; whatever is missing keeps its default
void autoDetectDeadlockSettings(ModConfig& cfg, const std::wstring& steamFolder, const std::wstring& deadlockGameFolder);
std::wstring steamFolder();
bool loadConfigFile(const std::wstring& iniPath, ModConfig& cfg);
bool saveConfigFile(const std::wstring& iniPath, const ModConfig& cfg);
std::wstring getModuleDirectory(void* hModule);
// never fail, unlike fs::path::string(), which throws for letters that the pc's code page does not have
std::string toUtf8(const std::wstring& text);
std::wstring fromUtf8(const std::string& text);
// text of steam\userdata\<user>\<relpath> of the active (else the last active) steam user, "" when there is none. never writes
std::string readSteamUserFile(const std::wstring& relPath);
