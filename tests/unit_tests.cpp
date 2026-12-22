#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <MinHook.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "camera_orbit.h"
#include "camera_probe.h"
#include "config.h"
#include "context_hooks.h"
#include "late_mouse_read.h"
#include "mouse_gain.h"
#include "latewarp_dx11.h"
#include "launch_options.h"
#include "prehud_handoff.h"
#include "raw_input.h"
#include "scene_progress.h"
#include "simulation_gate.h"
#include "ui_overlay.h"

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

static int g_pass = 0, g_fail = 0;
#define EXPECT(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else { g_fail++; printf("  [FAIL] %s (line %d)\n", msg, __LINE__); } \
} while(0)

static void testConfigParsers() {
    printf("=== Unit Tests: Config & Deadlock File Parsers ===\n");
    float sens = 0.0f, ys = 0.0f, zr = 0.0f;
    EXPECT(!parseCitadelHeroSettingsText("", sens, ys, &zr), "empty citadel_hero_settings returns false");
    EXPECT(parseCitadelHeroSettingsText(
        "{\n base = {\n  // mouse_sensitivity = \"9.9\"\n  mouse_sensitivity = \"0.9\"\n  mouse_sensitivity_y_scale = \"1.25\"\n  mouse_zoom_sensitivity_ratio = \"0.85\"\n }\n}",
        sens, ys, &zr), "parses sensitivity, yScale & zoomRatio while ignoring // comments");
    EXPECT(fabsf(sens - 0.9f) < 1e-4f && fabsf(ys - 1.25f) < 1e-4f && fabsf(zr - 0.85f) < 1e-4f,
           "exact sens=0.9, yScale=1.25, zoomRatio=0.85");

    float badSens = 0.5f, badYs = 1.0f;
    EXPECT(!parseCitadelHeroSettingsText("mouse_sensitivity = \"-5\"\nmouse_sensitivity_y_scale = \"0\"", badSens, badYs),
           "rejects negative/zero sensitivity");

    const std::string oneHero = "\theroes =\n\t{\n\t\thero_haze =\n\t\t{\n\t\t\tmouse_sensitivity = \"0.4\"\n\t\t}\n\t}\n";
    float own = 1.25f;
    EXPECT(!parseCitadelHeroSettingsText("{\n\tbase =\n\t{\n\t\tcrosshair_pip_width = \"2\"\n\t}\n" + oneHero + "}\n", own, badYs) && own == 1.25f,
           "the sensitivity of a single hero is not taken for the general one");
    EXPECT(parseCitadelHeroSettingsText("{\n" + oneHero + "\tbase =\n\t{\n\t\tmouse_sensitivity = \"1.1\"\n\t}\n}\n", own, badYs) && fabsf(own - 1.1f) < 1e-4f,
           "in whatever order they are stored");

    UserConvarsParsed uc{};
    EXPECT(parseUserConvarsText(
        "\"m_yaw\" \"0.022\"\n\"m_pitch\" \"0.022\"\n\"sensitivity\" \"1.2\"\n\"zoom_sensitivity_ratio\" \"0.9\"\n\"citadel_camera_pitch_inverted\" \"true\"\n\"citadel_camera_hero_fov\" \"96.5\"\n",
        uc), "parses user_convars_0_slot0.vcfg fields");
    EXPECT(uc.hasMYaw && fabsf(uc.mYaw - 0.022f) < 1e-5f && uc.hasInvertPitch && uc.invertPitch == true &&
           uc.hasZoomRatio && fabsf(uc.zoomRatio - 0.9f) < 1e-4f,
           "user_convars preserves m_yaw, zoom_sensitivity_ratio, and pitch inversion");
    EXPECT(uc.hasHeroFov && fabsf(uc.heroFovDeg - 96.5f) < 1e-4f, "user_convars provides citadel_camera_hero_fov");
    UserConvarsParsed badFov{};
    parseUserConvarsText("\"citadel_camera_hero_fov\" \"0\"\n", badFov);
    EXPECT(!badFov.hasHeroFov, "rejects a hero FOV outside 30..150 degrees");

    float aspect = 0.0f;
    EXPECT(!parseGameInfoAspectText("// \"r_aspectratio\" \"1.33\"\n\"other\" \"2.0\"", aspect),
           "ignores commented r_aspectratio");
    EXPECT(parseGameInfoAspectText("\"r_aspectratio\" \"2.25\"\n", aspect) && fabsf(aspect - 2.25f) < 1e-4f,
           "parses CompLock r_aspectratio = 2.25");
    EXPECT(!parseGameInfoAspectText("\"r_aspectratio\" \"99.0\"", aspect),
           "rejects absurd r_aspectratio > 6.0");

    ModConfig c1;
    c1.enabled = false;
    c1.warpStrength = 0.75f;
    c1.fovYDeg = 109.8f;
    c1.deadlockSensScale = 2.0f;
    c1.autoZoomScale = false;
    c1.nearMaskEnabled = true;
    c1.orbitEnabled = false;
    c1.lateMouseRead = false;
    c1.nearMaskDepth = 0.055f;
    std::string ini = serializeIniText(c1);
    ModConfig c2;
    EXPECT(parseIniText(ini, c2), "INI round-trip parses");
    EXPECT(c2.enabled == false && fabsf(c2.warpStrength - 0.75f) < 1e-3f &&
           fabsf(c2.fovYDeg - 109.8f) < 1e-2f && fabsf(c2.deadlockSensScale - 2.0f) < 1e-3f &&
           c2.autoZoomScale == false && c2.nearMaskEnabled == true && c2.orbitEnabled == false && c2.lateMouseRead == false &&
           fabsf(c2.nearMaskDepth - 0.055f) < 1e-3f, "INI round-trip preserves all values");

    ModConfig c3;
    parseIniText("WarpStrength=999\nFovYDeg=-50\nMaxWarpDeg=nan\nNearMaskDepth=5.0\nDeadlockSensScale=99\n", c3);
    EXPECT(c3.warpStrength <= 1.0f && c3.fovYDeg >= 30.0f && std::isfinite(c3.maxWarpDeg) &&
           c3.nearMaskDepth <= 0.99f && c3.deadlockSensScale <= 4.0f,
           "INI parser clamps out-of-range and NaN values safely");

}

// steam and deadlock folders with the files the mod reads, in the temp directory
struct FakeSteam {
    fs::path root = fs::temp_directory_path() / (L"deadlock_reflex2_test_" + std::to_wstring(GetCurrentProcessId()));
    fs::path steam = root / L"Steam", library = root / L"Spiele \u00e4\u6f22", game = library / L"steamapps" / L"common" / L"Deadlock" / L"game";

    FakeSteam() { fs::remove_all(root); }
    ~FakeSteam() { std::error_code ec; fs::remove_all(root, ec); }

    static void write(const fs::path& file, const std::string& text) {
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << text;
    }

    static std::string libraryEntry(int number, const fs::path& folder) {
        std::string escaped;
        for (char8_t c : folder.u8string()) escaped += c == u8'\\' ? "\\\\" : std::string(1, (char)c);
        return "\t\"" + std::to_string(number) + "\"\n\t{\n\t\t\"path\"\t\t\"" + escaped + "\"\n\t\t\"label\"\t\t\"\"\n\t\t\"totalsize\"\t\t\"0\"\n"
               "\t\t\"apps\"\n\t\t{\n\t\t\t\"228980\"\t\t\"25781643\"\n\t\t\t\"path\"\t\t\"not a library\"\n\t\t}\n\t}\n";
    }

    std::string libraryFolders() const { return "\"libraryfolders\"\n{\n" + libraryEntry(0, steam) + libraryEntry(1, library) + "}\n"; }
};

static void testFindDeadlock() {
    printf("=== Unit Tests: Steam Libraries (layout of a real libraryfolders.vdf) ===\n");
    const auto two = parseSteamLibraries(
        "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"C:\\\\Program Files (x86)\\\\Steam\"\n\t\t\"apps\"\n\t\t{\n\t\t\t\"228980\"\t\t\"25781643\"\n\t\t}\n\t}\n"
        "\t\"1\"\n\t{\n\t\t\"path\"\t\t\"D:\\\\SteamLibrary\"\n\t\t\"apps\"\n\t\t{\n\t\t\t\"1422450\"\t\t\"39355970502\"\n\t\t}\n\t}\n}\n");
    EXPECT(two.size() == 2 && two[0] == "C:\\Program Files (x86)\\Steam" && two[1] == "D:\\SteamLibrary", "all library folders are found, in Steam's order");

    FakeSteam fake;
    const std::string whole = fake.libraryFolders();
    const auto all = parseSteamLibraries(whole);
    bool safe = all.size() == 2;
    for (size_t n = 0; n < whole.size(); ++n) { // steam may be rewriting the file at this moment
        const auto some = parseSteamLibraries(std::string_view(whole).substr(0, n));
        safe = safe && some.size() <= 2 && std::equal(some.begin(), some.end(), all.begin());
    }
    EXPECT(safe && parseSteamLibraries("}}}{{{\"\"").empty(), "a cut off or damaged file never yields a wrong folder");

    EXPECT(findDeadlockGameFolder(fake.steam.wstring()).empty(), "no Steam: Deadlock is not found");
    FakeSteam::write(fake.steam / L"steamapps" / L"libraryfolders.vdf", whole);
    fs::create_directories(fake.game / L"bin" / L"win64");
    EXPECT(findDeadlockGameFolder(fake.steam.wstring()).empty(), "a library without deadlock.exe does not count");
    FakeSteam::write(fake.game / L"bin" / L"win64" / L"deadlock.exe", "MZ");
    EXPECT(findDeadlockGameFolder(fake.steam.wstring()) == fake.game.wstring(), "Deadlock is found in another library, also with non-ASCII letters in its path");
    const fs::path first = fake.steam / L"steamapps" / L"common" / L"Deadlock" / L"game";
    FakeSteam::write(first / L"bin" / L"win64" / L"deadlock.exe", "MZ");
    fs::remove(fake.steam / L"steamapps" / L"libraryfolders.vdf");
    EXPECT(findDeadlockGameFolder(fake.steam.wstring()) == first.wstring(), "Deadlock is found in Steam's own folder without a library list");
}

static void testAutoDetection() {
    printf("=== Unit Tests: Deadlock's Settings (read from Steam's and the game's folder) ===\n");
    FakeSteam fake;
    ModConfig none;
    autoDetectDeadlockSettings(none, fake.steam.wstring(), fake.game.wstring());
    EXPECT(!none.foundSensitivityFile && !none.foundUserConvarsFile && !none.foundGameInfoAspect &&
               none.detectedSensitivity == 1.25f && none.detectedZoomSensRatio == 1.0f && none.mYaw == 0.022f && none.detectedHeroFovDeg == 90.0f && none.detectedAspectRatio == 0.0f,
           "nothing there: Deadlock's defaults are used");

    // two steam users on one pc, neither of them logged in: the one who played last counts
    const fs::path older = fake.steam / L"userdata" / L"11" / L"1422450", newer = fake.steam / L"userdata" / L"22" / L"1422450";
    FakeSteam::write(older / L"local" / L"cfg" / L"user_convars_0_slot0.vcfg", "\"m_yaw\"\t\t\"0.044\"\n");
    FakeSteam::write(newer / L"local" / L"cfg" / L"user_convars_0_slot0.vcfg",
                     "\"m_yaw\"\t\t\"0.03\"\n\"citadel_camera_pitch_inverted\"\t\t\"true\"\n\"citadel_camera_hero_fov\"\t\t\"100\"\n\"sensitivity\"\t\t\"3\"\n");
    FakeSteam::write(newer / L"remote" / L"cfg" / L"citadel_hero_settings.lst", "{ base = { mouse_sensitivity = \"1.7\" mouse_zoom_sensitivity_ratio = \"0.8\" } }");
    FakeSteam::write(fake.game / L"citadel" / L"gameinfo.gi", "\"GameInfo\"\n{\n\t\"ConVars\"\n\t{\n\t\t\"r_aspectratio\"\t\t\"2.25\"\n\t}\n}\n");
    fs::last_write_time(older / L"local" / L"cfg" / L"user_convars_0_slot0.vcfg", fs::file_time_type::clock::now() - std::chrono::hours(24));
    ModConfig found;
    autoDetectDeadlockSettings(found, fake.steam.wstring(), fake.game.wstring());
    EXPECT(found.foundUserConvarsFile && fabsf(found.mYaw - 0.03f) < 1e-5f && found.detectedInvertPitch && fabsf(found.detectedHeroFovDeg - 100.0f) < 1e-3f,
           "convars of the Steam user who played last are used");
    EXPECT(found.foundSensitivityFile && fabsf(found.detectedSensitivity - 1.7f) < 1e-4f && fabsf(found.detectedZoomSensRatio - 0.8f) < 1e-4f,
           "the sensitivity from Deadlock's own menu wins over the convar");
    EXPECT(found.foundGameInfoAspect && fabsf(found.detectedAspectRatio - 2.25f) < 1e-3f, "r_aspectratio of an installed game config is found");
}

static LONG g_menuCbDx = 0, g_menuCbDy = 0;
static USHORT g_menuCbBtn = 0;
static void testMenuCb(LONG dx, LONG dy, USHORT btn, SHORT) {
    g_menuCbDx += dx;
    g_menuCbDy += dy;
    g_menuCbBtn |= btn;
}

static void testRawInputTracker() {
    printf("=== Unit Tests: RawInputTracker (Zero SDL3 Collision & Menu Suppression) ===\n");
    RawInputTracker tr;
    EXPECT(tr.start(), "RawInputTracker::start succeeds without registering conflicting RAWINPUTDEVICE");

    // build two consecutive rawinput structs in a contiguous buffer
    alignas(8) RAWINPUT pkts[2]{};
    pkts[0].header.dwType = RIM_TYPEMOUSE;
    pkts[0].header.dwSize = sizeof(RAWINPUT);
    pkts[0].data.mouse.usFlags = MOUSE_MOVE_RELATIVE;
    pkts[0].data.mouse.lLastX = 35;
    pkts[0].data.mouse.lLastY = -12;

    pkts[1].header.dwType = RIM_TYPEMOUSE;
    pkts[1].header.dwSize = sizeof(RAWINPUT);
    pkts[1].data.mouse.usFlags = MOUSE_MOVE_RELATIVE;
    pkts[1].data.mouse.lLastX = 15;
    pkts[1].data.mouse.lLastY = -8;

    // 1. frame 100 samples its input -> baseline latched at (0, 0)
    EXPECT(tr.samplePostCameraDelta().dx == 0, "no baseline yet: no warp");
    tr.onLatencyMarker(kMarkerInputSample, 100);
    tr.onLatencyMarker(kMarkerRenderSubmitStart, 100);

    // mouse movement after sample, don't touch sdl buffer
    tr.onGameRawInputBuffer(pkts, 2, false, nullptr);
    RawDelta d100 = tr.samplePostCameraDelta();
    EXPECT(d100.dx == 50 && d100.dy == -20 && pkts[0].data.mouse.lLastX == 35 && tr.packetCount() == 2,
           "Raw packets after the input sample captured accurately without mutating SDL3 buffer");

    // frame 101 baseline includes those packets so no double turn
    tr.onLatencyMarker(kMarkerInputSample, 101);
    tr.onLatencyMarker(kMarkerRenderSubmitStart, 101);
    RawDelta d101 = tr.samplePostCameraDelta();
    EXPECT(d101.dx == 0 && d101.dy == 0,
           "Next frame (fid=101) has exact 0 delta after its own input sample (zero double-rotation)");

    // menu open: forward to menu cursor and zero sdl buffer
    alignas(8) RAWINPUT menuPkt{};
    menuPkt.header.dwType = RIM_TYPEMOUSE;
    menuPkt.header.dwSize = sizeof(RAWINPUT);
    menuPkt.data.mouse.usFlags = MOUSE_MOVE_RELATIVE;
    menuPkt.data.mouse.lLastX = 42;
    menuPkt.data.mouse.lLastY = 17;
    menuPkt.data.mouse.usButtonFlags = RI_MOUSE_LEFT_BUTTON_DOWN;
    g_menuCbDx = 0; g_menuCbDy = 0; g_menuCbBtn = 0;
    tr.onGameRawInputBuffer(&menuPkt, 1, true, &testMenuCb);
    EXPECT(g_menuCbDx == 42 && g_menuCbDy == 17 && (g_menuCbBtn & RI_MOUSE_LEFT_BUTTON_DOWN) != 0 &&
           menuPkt.data.mouse.lLastX == 0 && menuPkt.data.mouse.lLastY == 0 && menuPkt.data.mouse.usButtonFlags == 0 &&
           tr.liveCumX() == 50,
           "Menu suppression routes mouse to software cursor & zeroes SDL3 buffer without adding warp delta");

    tr.stop();
}

static void feedMouse(RawInputTracker& tr, LONG dx, LONG dy) {
    alignas(8) RAWINPUT pkt{};
    pkt.header.dwType = RIM_TYPEMOUSE;
    pkt.header.dwSize = sizeof(RAWINPUT);
    pkt.data.mouse.usFlags = MOUSE_MOVE_RELATIVE;
    pkt.data.mouse.lLastX = dx;
    pkt.data.mouse.lLastY = dy;
    tr.onGameRawInputBuffer(&pkt, 1, false, nullptr);
}

// marker orders below were recorded live in the hero sandbox (897 frames at ~390 fps): regressing the rendered camera yaw
// against the mouse counts at each marker fits input_sample of the same frame within one packet (rms 0.029 deg) and
// simulation_end badly (rms 0.41 deg), so the camera has consumed exactly the mouse input seen up to input_sample.
static void testLatencyMarkerBaseline() {
    printf("=== Unit Tests: Reflex Marker Baseline ===\n");
    {
        RawInputTracker tr;
        tr.start();
        feedMouse(tr, 100, 0);
        tr.onLatencyMarker(kMarkerInputSample, 50);
        tr.onLatencyMarker(kMarkerSimulationStart, 50);
        feedMouse(tr, 10, -1);
        tr.onLatencyMarker(kMarkerRenderSubmitStart, 50);
        feedMouse(tr, 20, -2);
        tr.onLatencyMarker(kMarkerSimulationEnd, 50);
        feedMouse(tr, 5, -4);
        const RawDelta d = tr.samplePostCameraDelta();
        EXPECT(d.dx == 35 && d.dy == -7, "usual order: delta covers everything since the frame's INPUT_SAMPLE, not since SIM_END");
        const CameraInput input = tr.cameraInput();
        EXPECT(input.x == 100 && input.y == 0, "the camera contains the counts up to INPUT_SAMPLE");
        const double first = input.timeMs;
        Sleep(20);
        EXPECT(tr.cameraInput().timeMs == first, "the camera's time stands still while its frame is rendered");
        tr.onLatencyMarker(kMarkerInputSample, 51);
        tr.onLatencyMarker(kMarkerRenderSubmitStart, 51);
        const double step = tr.cameraInput().timeMs - first;
        EXPECT(first > 0.0 && step > 15.0 && step < 200.0 && tr.cameraInput().x == 135 && tr.cameraInput().y == -7, "the next frame moves on by the time and the counts between both input samples");
    }
    {
        RawInputTracker tr;
        tr.start();
        tr.onLatencyMarker(kMarkerInputSample, 60);
        tr.onLatencyMarker(kMarkerSimulationStart, 60);
        feedMouse(tr, 100, 0);
        tr.onLatencyMarker(kMarkerRenderSubmitStart, 61);
        feedMouse(tr, 3, 0);
        tr.onLatencyMarker(kMarkerInputSample, 61);
        tr.onLatencyMarker(kMarkerSimulationStart, 61);
        feedMouse(tr, 7, 2);
        tr.onLatencyMarker(kMarkerSimulationEnd, 61);
        const RawDelta d = tr.samplePostCameraDelta();
        EXPECT(d.dx == 7 && d.dy == 2, "race order: RENDERSUBMIT_START(N) before INPUT_SAMPLE(N) still uses frame N's own sample");
        tr.onLatencyMarker(kMarkerInputSample, 62);
        EXPECT(tr.cameraInput().x == 103 && tr.simulatedFrame() == 62, "the simulation is one frame ahead of the render thread");
    }
    {
        RawInputTracker tr;
        tr.start();
        feedMouse(tr, 4000, 4000);
        tr.onLatencyMarker(kMarkerInputSample, 70);
        tr.onLatencyMarker(kMarkerSimulationStart, 70);
        tr.onLatencyMarker(kMarkerSimulationEnd, 70);
        tr.onLatencyMarker(kMarkerRenderSubmitStart, 71); // frame 71 never delivered a simulation marker
        feedMouse(tr, 6, -3);
        const RawDelta d = tr.samplePostCameraDelta();
        EXPECT(d.dx == 6 && d.dy == -3 && d.ageMs < 50.0, "unknown frame ID falls back to the newest committed baseline, never a stale one");
    }
    {
        RawInputTracker tr;
        tr.start();
        tr.onLatencyMarker(kMarkerSimulationStart, 80);
        tr.onLatencyMarker(kMarkerRenderSubmitStart, 80);
        feedMouse(tr, 4, 0);
        tr.onLatencyMarker(kMarkerSimulationEnd, 80);
        feedMouse(tr, 6, 0);
        EXPECT(tr.samplePostCameraDelta().dx == 10, "without INPUT_SAMPLE markers the baseline is SIM_START, not SIM_END");
    }
    {
        RawInputTracker tr;
        tr.start();
        EXPECT(tr.needsFrameLatch(), "no markers yet: the render thread has to latch the baseline itself");
        tr.onLatencyMarker(kMarkerInputSample, 90);
        tr.onLatencyMarker(kMarkerRenderSubmitStart, 90);
        EXPECT(!tr.needsFrameLatch(), "live markers own the baseline");
        Sleep(300); // reflex switched off in the video settings: markers stop arriving
        EXPECT(tr.needsFrameLatch(), "markers that stopped arriving hand the baseline back to the render thread");
        feedMouse(tr, 500, 0);
        tr.latchFrameCameraBaseline();
        feedMouse(tr, 9, 1);
        const RawDelta d = tr.samplePostCameraDelta();
        EXPECT(d.dx == 9 && d.dy == 1, "after markers stopped, the warp uses the per-frame latch instead of dropping to 0,0");
    }
}

static std::vector<float> liveCameraCb(float p00, float p11, float pitch, float yaw, float roll) {
    std::vector<float> f(160, 0.0f);
    f[48] = p00; f[53] = p11; f[59] = 7.0f; f[62] = -1.0f;
    f[100] = pitch; f[101] = yaw; f[102] = roll;
    return f;
}

static void testCameraConstantBuffer() {
    printf("=== Unit Tests: Camera Constant Buffer (values dumped live after setang) ===\n");
    CameraSample c{};
    auto down = liveCameraCb(0.592593f, 0.702332f, 0.785398f, 0.523599f, 0.0f); // setang 45 30 0
    EXPECT(extractCameraSample(down.data(), 160, c) && fabsf(c.pitchUpRad + 0.785398f) < 1e-6f && fabsf(c.zNear - 7.0f) < 1e-6f,
           "setang 45 (looking down) reads +0.785 rad and becomes pitch -45 deg up");
    auto up = liveCameraCb(0.592593f, 0.702332f, -0.785398f, 0.523599f, 0.0f); // setang -45 30 0
    EXPECT(extractCameraSample(up.data(), 160, c) && fabsf(c.pitchUpRad - 0.785398f) < 1e-6f,
           "setang -45 (looking up) becomes pitch +45 deg up");
    auto west = liveCameraCb(0.592593f, 0.702332f, 0.2f, 4.71239f, 0.0f); // setang x -90 0
    EXPECT(extractCameraSample(west.data(), 160, c) && fabsf(c.pitchUpRad + 0.2f) < 1e-6f,
           "yaw is stored as 0..2*pi radians, so 270 deg (4.712) is accepted");
    auto steep = liveCameraCb(0.592593f, 0.702332f, -1.5533f, 6.2657f, 0.0f); // game clamp: 89 deg, yaw 359 deg
    EXPECT(extractCameraSample(steep.data(), 160, c) && fabsf(c.pitchUpRad - 1.5533f) < 1e-6f, "the game's 89 deg pitch limit is accepted");
    auto bad = liveCameraCb(0.592593f, 0.702332f, std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f);
    c = CameraSample{};
    EXPECT(extractCameraSample(bad.data(), 160, c) && c.pitchUpRad == 0.0f, "a NaN pitch keeps the projection and is not used");
    auto junk = liveCameraCb(0.592593f, 0.702332f, 0.0f, 0.0f, 0.0f);
    junk[62] = 0.0f;
    EXPECT(!extractCameraSample(junk.data(), 160, c), "a buffer without a perspective row is rejected");

    auto placed = liveCameraCb(0.592593f, 0.702332f, 0.1f, 3.05433f, 0.0f); // position as captured in the sandbox
    placed[104] = 530.875f; placed[105] = -1214.34375f; placed[106] = 82.25f;
    c = CameraSample{};
    EXPECT(extractCameraSample(placed.data(), 160, c) && c.hasPose && c.yawRad == 3.05433f && c.position[0] == 530.875f &&
           c.position[1] == -1214.34375f && c.position[2] == 82.25f, "yaw and world position of the camera are read");
    placed[105] = std::numeric_limits<float>::infinity();
    EXPECT(extractCameraSample(placed.data(), 160, c) && !c.hasPose, "a position that is not finite is not used as pose");
    std::vector<float> other(64, 0.0f);
    other[0] = 0.75f; other[5] = 1.3333f; other[11] = 7.0f; other[14] = -1.0f;
    c.hasPose = true;
    EXPECT(extractCameraSample(other.data(), 64, c) && !c.hasPose, "an unknown buffer layout gives the projection but no pose");
}

// drives a cameraorbit like the game does: the camera hangs `back` behind and `right` beside a pivot that moves with the hero, and its
// position is rounded to 1/32 units (as measured)
struct OrbitRig {
    double back = 107.5, right = 43.3, pivot[3] = { 420.0, -1248.1, 82.25 }, velocity[3] = {}, t = 1000.0, fps = 335.0;
    double recoil = 0.0;  // degrees the picture is turned by without the camera moving around the hero
    CameraOrbit orbit;

    // deadlock rounds the angles of the rendered camera (and its position) to 1/32
    static double rounded(double v) { return floor(v * 32.0 + 0.5) / 32.0; }

    void step(double yawDeg, double pitchDownDeg) {
        const double dt = 1000.0 / fps, y = yawDeg * 0.017453292519943, p = pitchDownDeg * 0.017453292519943;
        t += dt;
        for (int i = 0; i < 3; ++i) pivot[i] += velocity[i] * dt * 0.001;
        const double fwd[3] = { cos(p) * cos(y), cos(p) * sin(y), -sin(p) }, side[3] = { sin(y), -cos(y), 0.0 };
        float pos[3];
        for (int i = 0; i < 3; ++i) pos[i] = (float)rounded(pivot[i] - back * fwd[i] + right * side[i]);
        orbit.add(t, pos, (float)(rounded(pitchDownDeg + recoil) * 0.017453292519943), (float)(rounded(fmod(yawDeg + 3600.0, 360.0)) * 0.017453292519943));
    }
    // aiming: a slow and a fast movement on both axes; `accel(seconds)` changes the velocity of the hero
    template <class Accel>
    void aim(double seconds, Accel&& accel, double amount = 1.0) {
        const double t0 = t;
        while (t - t0 < seconds * 1000.0) {
            const double s = (t - t0) * 0.001;
            accel(s, 1.0 / fps);
            step(180.0 + amount * (4.0 * sin(10.7 * s) + 1.5 * sin(41.0 * s)), amount * (1.6 * sin(6.3 * s) + 0.8 * sin(33.0 * s)));
        }
    }
    void aim(double seconds, double amount = 1.0) { aim(seconds, [](double, double) {}, amount); }
    bool learned(double b, double r, double tol) const { return fabs(orbit.offset().back - b) < tol && fabs(orbit.offset().right - r) < tol; }
};

static void testCameraOrbit() {
    printf("=== Unit Tests: Camera Orbit (offset of the camera from the point it turns around) ===\n");
    char msg[200];
    auto say = [&](const char* what, const OrbitRig& r) {
        snprintf(msg, sizeof(msg), "%s (back %.1f, right %.1f)", what, r.orbit.offset().back, r.orbit.offset().right);
        return msg;
    };
    {
        OrbitRig r;
        EXPECT(r.learned(105.0, 42.0, 10.0), "starts with the offset most heroes have in hipfire");
    }
    for (double fps : { 60.0, 144.0, 335.0, 1000.0 }) {
        OrbitRig r;
        r.fps = fps; r.back = 57.2;
        r.aim(1.0);
        char what[80];
        snprintf(what, sizeof(what), "%.0f FPS: learns the offset of another hero while aiming", fps);
        EXPECT(r.learned(57.2, 43.3, 3.0), say(what, r));
    }
    {
        OrbitRig r;
        r.back = 122.4; r.velocity[0] = 310.0; r.velocity[1] = -240.0;
        r.aim(1.0);
        EXPECT(r.learned(122.4, 43.3, 4.0), say("walking at a constant speed does not disturb it", r));
    }
    {
        OrbitRig r;
        r.aim(0.6);
        const double before = r.orbit.offset().back;
        // strafing left and right: full speed the other way within 0.15 s, five times in two seconds
        r.aim(2.0, [&](double s, double) {
            const double phase = fmod(s, 0.8), v = phase < 0.4 ? std::min(1.0, phase / 0.15) : 1.0 - 2.0 * std::min(1.0, (phase - 0.4) / 0.15);
            r.velocity[1] = 330.0 * v;
        });
        EXPECT(fabs(r.orbit.offset().back - before) < 12.0 && fabs(r.orbit.offset().right - 43.3) < 12.0, say("strafing left and right does not pull it away", r));
    }
    {
        OrbitRig r;
        r.back = 80.0;
        r.aim(1.0);
        r.aim(0.5, 0.0); // the last movement has left the window
        const CameraOrbit::Offset before = r.orbit.offset();
        r.aim(3.0, 0.0);
        EXPECT(r.orbit.offset().back == before.back && r.orbit.offset().right == before.right, say("a resting mouse leaves it exactly as it was", r));
        r.pivot[0] += 5000.0; r.pivot[2] -= 700.0; // respawn
        r.aim(0.3);
        EXPECT(r.learned(80.0, 43.3, 3.0), say("a teleport does not disturb it", r));
        r.t += 20000.0; // loading screen
        r.aim(0.3);
        EXPECT(r.learned(80.0, 43.3, 3.0), say("a long pause does not disturb it", r));
        r.back = 110.0; // e.g. another hero after respawning
        r.aim(1.0);
        EXPECT(r.learned(110.0, 43.3, 3.0), say("follows a change within a second of aiming", r));
        const float bad[3] = { std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f }, fine[3] = { 1.0f, 2.0f, 3.0f };
        r.orbit.add(r.t + 1.0, bad, 0.0f, 0.0f);
        r.orbit.add(std::numeric_limits<double>::infinity(), fine, 0.0f, 0.0f);
        r.orbit.add(r.t - 500.0, fine, 0.0f, 0.0f);
        r.aim(0.3);
        EXPECT(r.learned(110.0, 43.3, 3.0), say("invalid samples and time going backwards are survived", r));
    }
    {
        OrbitRig r;
        r.aim(0.6);
        r.aim(0.5, 0.0);
        const CameraOrbit::Offset before = r.orbit.offset();
        for (int i = 0; i < 670; ++i) { r.recoil -= 0.0018; r.step(180.0, 0.0); }
        EXPECT(fabsf(r.orbit.offset().back - before.back) < 1.0f && fabsf(r.orbit.offset().right - before.right) < 1.0f,
               say("recoil that settles in steps of 1/32 degree is not mistaken for a camera that turns on the spot", r));
    }
    {
        OrbitRig r;
        r.back = 0.0; r.right = 0.0; // spectator free camera: turns on the spot
        r.aim(1.0);
        EXPECT(r.learned(0.0, 0.0, 3.0), say("a camera that turns on the spot gets no orbit", r));
    }
}

// feeds a mousegain like the game does: 400 rendered cameras per second that turn by `real` degrees per mouse count, rounded to 1/32
// degree (measured live) and stored as float radians
struct GainRig {
    MouseGain gain;
    double predicted = 0.0396, real = 0.0396, angle = 350.0;
    int64_t counts = 0;
    bool frozen = false;  // the camera ignores the mouse
    unsigned seed = 7;

    double random() { seed = seed * 1664525u + 1013904223u; return (seed >> 8) / 16777216.0; } // 0..1
    void frame(int moved, double kick = 0.0, int late = 0) {
        angle = fmod(angle + (frozen ? 0.0 : (moved - late) * real) + kick + 360.0, 360.0);
        counts += moved;
        gain.add((float)(round(angle * 32.0) / 32.0 * 0.017453292519943) * 57.295779513082, counts, predicted);
    }
    // turns of changing speed in both directions, at most `fastest` counts per frame. kickof(frame) = degrees the camera turns by itself
    template <class Kick>
    void aim(double seconds, double fastest, Kick&& kickOf) {
        double speed = 0.0, target = 0.0;
        for (int i = 0; i < (int)(seconds * 400); ++i) {
            if (i % 40 == 0) target = (random() * 2.0 - 1.0) * fastest;
            speed += (target - speed) * 0.15;
            frame((int)lround(speed), kickOf(i));
        }
    }
    void aim(double seconds, double fastest = 14.0) { aim(seconds, fastest, [](int) { return 0.0; }); }
    bool is(double expected, double tolerance = 0.01) const { return fabs(gain.factor() - expected) <= tolerance; }
};

static void testMouseGain() {
    printf("=== Unit Tests: Mouse Gain (real turn of the camera per mouse count) ===\n");
    char msg[200];
    auto say = [&](const char* what, const GainRig& r) { snprintf(msg, sizeof(msg), "%s (factor %.4f)", what, r.gain.factor()); return msg; };
    {
        GainRig r;
        EXPECT(r.is(1.0, 0.0) && !r.gain.measured(), "trusts Deadlock's settings files until it has measured something");
        r.aim(1.0);
        EXPECT(r.is(1.0, 0.0) && r.gain.measured(), say("confirms settings that are right, without changing the turn by a rounding error", r));
    }
    {
        GainRig r;
        r.real = r.predicted * 1.015;
        r.aim(1.0);
        EXPECT(r.is(1.0, 0.0) && r.gain.measured(), say("takes a deviation of 1.5 percent for noise", r));
    }
    {
        GainRig r;
        r.real = r.predicted * 0.5 / 0.9;
        r.aim(1.0);
        EXPECT(r.is(0.5 / 0.9), say("finds the sensitivity a hero has of their own within a second of aiming", r));
        r.real = r.predicted * 1.7;
        r.aim(1.0);
        EXPECT(r.is(1.7), say("follows a change during the session", r));
        r.aim(1.0, 1.4);
        EXPECT(r.is(1.7), say("slow aiming with one count now and then confirms it", r));
        r.real = -r.predicted;
        r.aim(1.0);
        EXPECT(r.is(-1.0), say("notices an axis that turns the other way", r));
    }
    {
        GainRig r;
        r.aim(1.0);
        r.frozen = true;
        r.frame(3); r.frame(3);
        const bool notYet = r.is(1.0, 0.0);
        r.frame(3);
        EXPECT(notYet && r.is(0.0, 0.0), say("a camera that ignores the mouse is not turned either, from the third frame on", r));
        r.aim(5.0);
        EXPECT(r.is(0.0, 0.0), say("for as long as that lasts", r));
        r.frozen = false;
        r.frame(2);
        EXPECT(r.is(1.0, 0.0), say("and the first turn brings everything back", r));
    }
    for (const int counts : { 5, 6, 7, 9, 13 }) {
        GainRig r;
        for (int i = 0; i < 900; ++i) { r.frozen = i % 20 < 8; r.frame(counts); }
        EXPECT(r.is(1.0, 0.0) && r.gain.measured(), say("a camera that stops again and again is not mistaken for a slow one", r));
    }
    {
        GainRig r;
        r.angle = 1.0;
        for (int i = 0; i < 400; ++i) r.frame(i / 10 % 2 ? 5 : -5);
        EXPECT(r.is(1.0, 0.0) && r.gain.measured(), say("aiming to and fro across 0 = 360 degrees", r));
    }
    {
        GainRig r;
        r.predicted = r.real = 0.0088; // a tenth of a degree takes eleven counts, a step of the camera three to four
        bool follows = true;
        r.aim(3.0, 2.0, [&](int) { follows &= r.is(1.0, 0.0); return 0.0; });
        EXPECT(follows, say("low sensitivity, slow aiming: a camera that turns in steps is not a frozen one", r));
        r.aim(3.0, 40.0);
        EXPECT(r.is(1.0, 0.0) && r.gain.measured(), say("the steps do not keep it from confirming the settings", r));
        r.real = 0.5 * r.predicted;
        r.aim(3.0, 40.0);
        EXPECT(r.is(0.5), say("nor from finding another sensitivity", r));
        r.frozen = true;
        r.aim(0.3, 40.0);
        EXPECT(r.is(0.0, 0.0), say("nor from noticing that the mouse is ignored", r));
    }
    {
        GainRig r;
        double climb = 0.0;
        // ten shots per second kick the camera up and to a random side; between them it returns
        r.aim(6.0, 6.0, [&](int i) { if (i % 40 == 0) { climb = 0.4 + 0.3 * r.random(); return climb; } return -climb / 80.0; });
        EXPECT(r.is(1.0, 0.0), say("recoil is not mistaken for another sensitivity", r));
    }
    {
        GainRig r;
        r.aim(1.0);
        bool steady = true;
        for (int i = 0; i < 4000; ++i) { r.frame(5, 0.0, i % 50 == 0 ? 1 : i % 50 == 1 ? -1 : 0); steady &= r.is(1.0, 0.0); }
        EXPECT(steady, say("a mouse packet that is counted one frame late does not disturb it", r));
        for (int i = 0; i < 2000; ++i) { r.predicted = 0.0396 * (1.0 + 0.4 * sin(i * 0.05)); r.real = 0.0396 * (1.0 + 0.4 * sin((i - 1) * 0.05)); r.frame(5); steady &= r.is(1.0, 0.0); }
        EXPECT(steady, say("zooming in and out is no reason to doubt the settings", r));
        for (int i = 0; i < 300; ++i) { r.predicted = r.real = i % 3 == 2 ? 0.022 : 0.0396; r.frame(15); }
        EXPECT(r.is(1.0, 0.0), say("not even if it happens the same way every time", r));
    }
    {
        GainRig r;
        r.aim(0.1);
        for (int i = 0; i < 300; ++i) { r.gain.interrupt(); r.counts += 40; r.frame(0); r.frame(5); }
        EXPECT(r.is(1.0, 0.0), say("mouse movement in menus does not count", r));
        const double nan = std::numeric_limits<double>::quiet_NaN();
        for (int i = 0; i < 20; ++i) { r.gain.add(nan, 1, 0.04); r.gain.add(1.0, 2, nan); r.gain.add(1.0, 3, 0.0); r.gain.add(HUGE_VAL, 4, 0.04); }
        r.aim(1.0);
        EXPECT(r.is(1.0, 0.0) && r.gain.measured(), say("invalid values are survived", r));
    }
}

static void testHipFovTracking() {
    printf("=== Unit Tests: Hipfire FOV Tracking (wall clock, FOVs measured live) ===\n");
    const float hip = expectedHipP00(90.0f, 2.25f), ads = 1.27079f, boost = 0.4149f, scope = 3.3608f, skyline = 0.7723f;
    EXPECT(fabsf(hip - 0.592593f) < 1e-5f, "hero FOV 90 at r_aspectratio 2.25 gives the measured hipfire P00 0.592593");
    EXPECT(fabsf(expectedHipP00(90.0f, 16.0f / 9.0f) - 0.75f) < 1e-5f, "hero FOV 90 at 16:9 gives P00 0.75");

    double now = 0.0;
    auto play = [&](HipFovTracker& t, float p00, double seconds, double fps) {
        for (const double end = now + seconds; now < end; now += 1.0 / fps) t.update(p00, now);
    };
    auto scaleNow = [&](const HipFovTracker& t, float p00) { return zoomSensitivityScale(p00, t.hipP00(), 2.25f, 1.0f); };
    for (double fps : { 60.0, 390.0 }) {
        char msg[160];
        HipFovTracker t;
        t.configure(0.592593f);
        play(t, 0.592593f, 5.0, fps);
        play(t, ads, 60.0, fps);
        snprintf(msg, sizeof(msg), "%.0f FPS: a minute of Toggle-ADS keeps the 0.5556 zoom scale (measured live)", fps);
        EXPECT(fabsf(scaleNow(t, ads) - 0.55556f) < 1e-3f, msg);
        snprintf(msg, sizeof(msg), "%.0f FPS: leaving ADS is hipfire scale 1.0 on the very next frame", fps);
        t.update(0.592593f, now);
        EXPECT(fabsf(scaleNow(t, 0.592593f) - 1.0f) < 1e-4f, msg);
        play(t, scope, 30.0, fps);
        snprintf(msg, sizeof(msg), "%.0f FPS: a long sniper scope does not become hipfire", fps);
        EXPECT(fabsf(t.hipP00() - 0.592593f) < 1e-4f, msg);
        play(t, 0.592593f, 1.0, fps);
        play(t, boost, 30.0, fps);
        snprintf(msg, sizeof(msg), "%.0f FPS: zipline boost (110 deg) turns 1.2222x faster, as measured live", fps);
        EXPECT(fabsf(scaleNow(t, boost) - 1.22222f) < 1e-3f, msg);
        t.update(0.592593f, now);
        snprintf(msg, sizeof(msg), "%.0f FPS: hipfire is back to 1.0 on the first frame after the boost", fps);
        EXPECT(fabsf(scaleNow(t, 0.592593f) - 1.0f) < 1e-4f, msg);
    }
    {
        HipFovTracker t;
        t.configure(0.592593f);
        play(t, skyline, 90.0, 300.0);
        play(t, 0.592593f, 0.2, 300.0);
        EXPECT(fabsf(t.hipP00() - 0.592593f) < 1e-4f, "menu skyline FOV (0.7723) is replaced as soon as gameplay shows the expected hipfire FOV");
    }
    {
        const float userFov = expectedHipP00(100.0f, 2.25f);
        HipFovTracker t;
        t.configure(0.592593f); // settings file could not be read, the real hero fov is 100
        play(t, userFov, 10.0, 200.0);
        EXPECT(fabsf(scaleNow(t, userFov) - 1.0f) < 1e-3f, "an unexpected hipfire FOV is learned from play within 10 seconds");
    }
    {
        const float userFov = expectedHipP00(100.0f, 2.25f);
        HipFovTracker t;
        t.configure(0.592593f);
        play(t, 0.592593f, 300.0, 200.0);
        play(t, userFov, 125.0, 200.0); // hero fov changed from 90 to 100 in the video settings during the session
        EXPECT(fabsf(scaleNow(t, userFov) - 1.0f) < 1e-3f, "a hero FOV changed during the session is picked up after two minutes of play");
        play(t, ads, 5.0, 200.0);
        EXPECT(fabsf(t.hipP00() - userFov) < 1e-4f, "the picked-up FOV survives aiming down sights");
    }
    {
        HipFovTracker t; // neither settings nor aspect ratio known
        EXPECT(zoomSensitivityScale(0.592593f, t.hipP00(), 2.25f, 1.0f) == 1.0f, "no hipfire FOV known yet: no zoom scaling");
        play(t, 0.592593f, 20.0, 200.0);
        for (float p00 = 0.592593f; p00 < ads; p00 *= 1.03f) play(t, p00, 0.01, 200.0); // zoom animation
        play(t, ads, 6.0, 200.0);
        EXPECT(fabsf(scaleNow(t, ads) - 0.55556f) < 1e-3f, "without any settings the most-used FOV is hipfire, not the last one");
    }
    EXPECT(fabsf(zoomSensitivityScale(ads, 0.592593f, 2.25f, 0.8f) - 0.44444f) < 1e-3f, "zoom_sensitivity_ratio applies when zoomed in");
    EXPECT(fabsf(zoomSensitivityScale(boost, 0.592593f, 2.25f, 0.8f) - 1.22222f) < 1e-3f, "zoom_sensitivity_ratio does not apply to a wider FOV");
}

// replays the call sequences recorded with the live trace command (t-numbers from the hero sandbox trace with a dummy behind a wall)
static void testPreHudHandoff() {
    printf("=== Unit Tests: Pre-HUD Handoff (sequences traced live) ===\n");
    auto tex = [](uintptr_t id, uint32_t w, uint32_t h, DXGI_FORMAT f) { return HandoffTexture{ reinterpret_cast<ID3D11Texture2D*>(id), w, h, f }; };
    const HandoffTexture none{};
    const HandoffTexture hdr = tex(10, 1280, 1080, DXGI_FORMAT_R16G16B16A16_TYPELESS), normals = tex(11, 1280, 1080, DXGI_FORMAT_R10G10B10A2_TYPELESS);
    const HandoffTexture gdepth = tex(15, 1280, 1080, DXGI_FORMAT_R24G8_TYPELESS), depthCopy = tex(47, 1280, 1080, DXGI_FORMAT_R24G8_TYPELESS);
    const HandoffTexture tonemap = tex(32, 1280, 1080, DXGI_FORMAT_R8G8B8A8_TYPELESS), finalRt = tex(58, 1280, 1080, DXGI_FORMAT_R8G8B8A8_TYPELESS);
    const HandoffTexture glowMask = tex(42, 1280, 1080, DXGI_FORMAT_R8_TYPELESS), atlas = tex(16, 256, 256, DXGI_FORMAT_R8G8B8A8_TYPELESS);
    const HandoffTexture uiLayer = tex(62, 512, 512, DXGI_FORMAT_R8G8B8A8_TYPELESS), backbuffer = tex(2, 1280, 1080, DXGI_FORMAT_R8G8B8A8_UNORM);
    PreHudHandoff h;
    h.resize(1280, 1080);
    auto scene = [&]() { // one frame up to its last post-processing pass; returns true if nothing fired early
        h.beginFrame();
        bool fired = h.onSetRenderTargets(5, hdr, gdepth);
        fired |= h.onClearDepth(gdepth.id);
        fired |= h.onDraw(atlas);
        fired |= h.onSetRenderTargets(1, tonemap, none); // full-size rgba8 pass in the middle of the g-buffer
        fired |= h.onDraw(normals);
        fired |= h.onSetRenderTargets(4, normals, gdepth);
        fired |= h.onDraw(atlas);
        fired |= h.onSetRenderTargets(1, hdr, gdepth);
        fired |= h.onDraw(atlas);
        fired |= h.onCopy(depthCopy.id, gdepth.id);
        fired |= h.onSetRenderTargets(1, hdr, depthCopy); // translucents
        fired |= h.onDraw(hdr);
        fired |= h.onCopy(depthCopy.id, gdepth.id);
        fired |= h.onSetRenderTargets(1, glowMask, depthCopy); // enemy outlines: mask, then edges into the hdr scene
        fired |= h.onDraw(atlas);
        fired |= h.onSetRenderTargets(1, hdr, depthCopy);
        fired |= h.onDraw(glowMask);
        fired |= h.onSetRenderTargets(1, tonemap, none);
        fired |= h.onDraw(hdr);
        fired |= h.onSetRenderTargets(1, finalRt, none);
        fired |= h.onDraw(tonemap);
        return !fired;
    };
    EXPECT(scene(), "nothing fires while the 3D scene, translucents and enemy outlines are being drawn");

    bool r = h.onSetRenderTargets(1, finalRt, depthCopy) || h.onDraw(glowMask);
    EXPECT(!r, "fill of an enemy seen through a wall is drawn before the warp, so it moves together with its outline");
    r = h.onSetRenderTargets(1, finalRt, depthCopy);
    EXPECT(!r && h.onDraw(atlas) && h.color() == finalRt.id && h.depth() == depthCopy.id,
           "warp runs right before the first health bar, with this frame's scene depth copy");
    EXPECT(!h.onDraw(atlas) && !h.onSetRenderTargets(1, finalRt, none) && !h.onClearDepth(depthCopy.id) && !h.onCopy(backbuffer.id, finalRt.id),
           "exactly one warp per frame");

    scene();
    h.onSetRenderTargets(1, finalRt, depthCopy);
    EXPECT(h.onDraw(atlas), "no enemy behind a wall: warp runs before the first world panel");

    scene();
    h.onSetRenderTargets(1, finalRt, depthCopy);
    EXPECT(h.onClearDepth(depthCopy.id), "no world panels: warp runs before Panorama clears the scene depth");

    scene();
    h.onSetRenderTargets(1, finalRt, depthCopy);
    EXPECT(h.onSetRenderTargets(1, uiLayer, none), "warp runs before the game leaves the final colour target");

    scene();
    h.onSetRenderTargets(1, finalRt, depthCopy);
    EXPECT(h.onSetRenderTargets(1, finalRt, none), "warp runs before the depth buffer is unbound for the HUD");

    scene();
    h.onSetRenderTargets(1, finalRt, depthCopy);
    EXPECT(h.onCopy(backbuffer.id, finalRt.id), "HUD hidden: warp runs before the frame is resolved into the back buffer");

    scene();
    const HandoffTexture uiDepth = tex(90, 1280, 1080, DXGI_FORMAT_R24G8_TYPELESS);
    h.onSetRenderTargets(1, finalRt, uiDepth);
    EXPECT(h.onDraw(atlas) && h.depth() == gdepth.id, "a depth buffer that is no copy of this frame's scene depth is never used, the G-buffer depth is");

    scene();
    h.onClearDepth(depthCopy.id);
    h.onSetRenderTargets(1, finalRt, depthCopy);
    EXPECT(h.onDraw(atlas) && h.depth() == gdepth.id, "a scene depth copy that was cleared before the handoff is not used either");

    // shop: the hero portrait renders a second scene through the same g-buffer textures after the main view
    scene();
    h.onSetRenderTargets(1, finalRt, depthCopy);
    h.onDraw(atlas);
    r = h.onSetRenderTargets(5, hdr, gdepth) || h.onClearDepth(gdepth.id) || h.onSetRenderTargets(1, tonemap, none) || h.onDraw(normals) ||
        h.onSetRenderTargets(1, tonemap, depthCopy) || h.onDraw(atlas) || h.onClearDepth(depthCopy.id);
    EXPECT(!r, "shop portrait rendered after the main view never triggers a second warp");

    h.beginFrame();
    r = h.onClearDepth(depthCopy.id) || h.onSetRenderTargets(1, finalRt, none) || h.onSetRenderTargets(1, finalRt, depthCopy) || h.onDraw(atlas) ||
        h.onCopy(backbuffer.id, finalRt.id);
    EXPECT(!r, "2D-only frames (loading screens) are never warped, even though Panorama clears a full-size depth buffer");
}

static void testSubmitPacing() {
    printf("=== Unit Tests: Early GPU Submission ===\n");
    SubmitPacer pacer;
    const std::vector<int> expected = { 12, 24, 36, 48, 60, 72, 84, 96 };
    bool regular = true;
    for (int frame = 0; frame < 3; ++frame) { // deadlock changes its render targets about 100 times per frame
        pacer.beginFrame();
        std::vector<int> submits;
        for (int change = 1; change <= 100; ++change) if (pacer.onSetRenderTargets()) submits.push_back(change);
        regular &= submits == expected;
    }
    EXPECT(regular, "the GPU gets its work at every 12th change of the render targets, at the same places in every frame");
}

static void testSceneProgress() {
    printf("=== Unit Tests: Scene Progress (how long the GPU works on a scene) ===\n");
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        EXPECT(false, "software device");
        return;
    }
    SceneProgress progress;
    std::vector<double> ms;
    auto poll = [&](double now) { progress.poll(ctx.Get(), now, [&](double v) { ms.push_back(v); }); };
    auto finishAll = [&] { ctx->Flush(); Sleep(50); }; // nothing is submitted before the flush, so the gpu cannot be done earlier

    progress.mark(dev.Get(), ctx.Get(), 100.0);
    poll(101.0);
    poll(103.0);
    EXPECT(ms.empty() && progress.pending == 1, "the GPU is still busy");
    finishAll();
    poll(103.1);
    EXPECT(ms.size() == 1 && std::fabs(ms[0] - 3.0) < 0.2 && progress.pending == 0, "finished 3 ms after the handoff");

    ms.clear();
    progress.mark(dev.Get(), ctx.Get(), 200.0);
    progress.mark(dev.Get(), ctx.Get(), 204.0);
    poll(206.0);
    finishAll();
    poll(215.0); // the simulation was late, for example
    EXPECT(ms.size() == 2 && std::fabs(ms[0] - 6.0) < 0.2 && std::fabs(ms[1] - 2.0) < 0.2, "time in which nobody looked does not count as work of the GPU");

    ms.clear();
    progress.mark(dev.Get(), ctx.Get(), 300.0);
    finishAll();
    poll(304.0);
    EXPECT(ms.size() == 1 && ms[0] == 0.0, "never seen busy with this scene: no time at all");
}

// one frame of a simulated game. sparems = time the render thread has left in a frame, scenems = time the gpu still needs for the scene
// at the handoff. submitting early takes the render thread another submitcostms. returns how long it waited at the handoff.
static double simulateFrame(LateMouseRead& r, double spareMs, double sceneMs, double submitCostMs) {
    double waited = 0.0;
    if (r.active()) {
        waited = std::min(r.waitMs(), sceneMs); // the wait ends when the gpu is done
        r.onWaited(waited);
        r.onSceneFinished(sceneMs);
        spareMs -= waited + submitCostMs;
    }
    r.onFrame(std::max(0.05, spareMs));
    return waited;
}

static void testLateMouseRead() {
    printf("=== Unit Tests: Late Mouse Read ===\n");
    // measured in deadlock: with the cpu as the limit the render thread is idle for 0.25 to 0.6 ms per frame (present included),
    // and submitting early takes it 0.25 to 0.55 ms. with the graphics card as the limit it is idle for 4 to 5.5 ms.
    LateMouseRead cpu;
    bool untouched = true;
    for (int i = 0; i < 3000; ++i) {
        untouched &= simulateFrame(cpu, 0.25 + 0.35 * ((i / 200) % 2), 1.2 + (i % 7) * 0.3, 0.4) == 0.0 && !cpu.active();
    }
    EXPECT(untouched, "CPU is the limit: never waits and never submits early, that would cost frames");

    LateMouseRead gpu;
    int frames = 0;
    while (frames < 1000 && simulateFrame(gpu, 7.5, 7.0, 0.1) < 5.0) ++frames;
    EXPECT(frames < 100, "graphics card is the limit: waits for it after less than a second");
    double least = 1e9, most = 0.0;
    for (int i = 0; i < 2000; ++i) {
        const double sceneMs = 7.0 + 0.2 * std::sin(i * 0.7);
        const double early = sceneMs - simulateFrame(gpu, 7.5, sceneMs, 0.1);
        least = std::min(least, early);
        most = std::max(most, early);
    }
    printf("    the mouse is read %.2f to %.2f ms before the GPU has finished the scene\n", least, most);
    EXPECT(least > 0.7 && most < 2.0, "the GPU still has work left when the wait ends, so that it does not run dry");

    frames = 0;
    while (frames < 1000 && gpu.active()) { simulateFrame(gpu, 0.4, 1.0, 0.4); ++frames; }
    EXPECT(frames < 100, "the scene gets lighter and the CPU becomes the limit: stops after less than a second");
    int restarts = 0;
    for (int i = 0; i < 3000; ++i) { simulateFrame(gpu, 0.4, 1.0, 0.4); restarts += gpu.active(); }
    EXPECT(restarts == 0, "and does not start again on its own");

    LateMouseRead capped; // the gpu is done long before the next frame begins
    for (int i = 0; i < 300; ++i) simulateFrame(capped, 2.5, 0.6, 0.4);
    EXPECT(capped.active() && capped.waitMs() == 0.0, "frame rate cap: submits early, waiting would gain nothing");

    LateMouseRead paused;
    for (int i = 0; i < 300; ++i) simulateFrame(paused, 0.4, 1.0, 0.4);
    simulateFrame(paused, 5000.0, 1.0, 0.4); // loading screen, alt+tab
    frames = 0;
    while (frames < 1000 && paused.active()) { simulateFrame(paused, 0.4, 1.0, 0.4); ++frames; }
    EXPECT(frames < 100, "a long pause is forgotten after less than a second");
}

// one frame after the other as in deadlock: while the render thread works on a frame, the simulation prepares the next one
struct GateModel {
    SimulationGate gate;
    double renderStart = 1000.0; // ms
    uint64_t frame = 1;
    bool renderThreadWaits = true;
    int late = 0;                // frames that were not simulated when the render thread was ready for them
    double inputAge = 0.0;       // how old the input of a frame is when the render thread starts with it

    // returns the delay between the start of the render thread and the input for the next frame
    double step(double simulationMs, double waitEndMs) {
        gate.beginFrame(frame, renderStart);
        gate.onSimulated(frame); // too late if it was not ready
        const double free = renderStart + 1.0; // the simulation thread has finished everything else
        const double input = free + std::max(0.0, gate.remainingMs(frame, free));
        if (renderThreadWaits) gate.endWait(renderStart + waitEndMs);
        const double next = renderStart + waitEndMs + 0.6;
        const double delay = input - renderStart;
        if (input + simulationMs <= next) gate.onSimulated(frame + 1);
        else ++late;
        inputAge = next - input;
        renderStart = next;
        ++frame;
        return delay;
    }
};

static void testSimulationGate() {
    printf("=== Unit Tests: Simulation Gate (the next frame is simulated just in time for the render thread) ===\n");
    char msg[200];
    {
        SimulationGate gate;
        EXPECT(gate.remainingMs(5, 1000.0) == 0.0, "at the start of the game nothing is held back");
        gate.beginFrame(5, 1000.0);
        EXPECT(gate.remainingMs(5, 1000.5) == 0.0, "nor while the render thread does not wait for the GPU");
        for (uint64_t frame = 6; frame < 60; ++frame) {
            gate.onSimulated(frame);
            gate.beginFrame(frame, 1000.0);
            gate.endWait(1008.0);
        }
        gate.beginFrame(60, 2000.0);
        EXPECT(gate.remainingMs(59, 2000.1) == 0.0 && gate.remainingMs(61, 2000.1) == 0.0 && gate.remainingMs(~0ull, 2000.1) == 0.0,
               "nor when the frame numbers of both threads do not fit together");
        const double ms = gate.remainingMs(60, 2000.1);
        snprintf(msg, sizeof(msg), "the render thread is going to wait for 8 ms in this frame: the next one is held back (%.1f ms)", ms);
        EXPECT(ms > 2.0 && ms < 6.0, msg);
        EXPECT(gate.remainingMs(60, 2006.0) == 0.0, "but not longer when the render thread takes its time, for example to load a map");
        gate.endWait(2001.0);
        EXPECT(gate.remainingMs(60, 2001.0) == 0.0, "the wait was shorter than usual: go");
        gate.beginFrame(61, 2002.0);
        gate.beginFrame(62, 2003.0);
        EXPECT(gate.remainingMs(62, 2003.1) == 0.0, "nothing is held back any more after a frame without a wait");
    }
    // simulation times as measured at 180 fps: most frames 1 to 2.2 ms, every third contains a game tick and takes 3 to 4 ms
    auto measured = [](int i) { return i % 3 == 0 ? 3.0 + 0.1 * (i / 3 % 11) : 1.0 + 0.1 * (i % 13); };
    auto run = [&](GateModel& m, int frames, double waitEndMs, double extraMs) { // mean input age in ms
        double sum = 0.0;
        m.late = 0;
        for (int i = 0; i < frames; ++i) { m.step(measured(i) + extraMs, waitEndMs); sum += m.inputAge; }
        return sum / frames;
    };
    {
        GateModel m;
        run(m, 600, 4.9, 0.0);
        double age = run(m, 900, 4.9, 0.0); // without the gate 4.5 ms
        snprintf(msg, sizeof(msg), "180 FPS: input %.2f ms before the render thread starts, %.1f%% of the frames late", age, m.late / 9.0);
        EXPECT(age > 3.0 && age < 3.9 && m.late > 45 && m.late < 135, msg);
        const double before = m.step(1.0, 4.9);
        m.step(1.0, 130.0);
        const double after = m.step(1.0, 4.9);
        snprintf(msg, sizeof(msg), "a single stutter hardly delays the next frame (%.1f -> %.1f ms)", before, after);
        EXPECT(after < before + 0.6, msg);
        run(m, 600, 17.4, 1.0);
        age = run(m, 900, 17.4, 1.0); // without the gate 17 ms
        snprintf(msg, sizeof(msg), "55 FPS: input %.2f ms before the render thread starts, %.1f%% of the frames late", age, m.late / 9.0);
        EXPECT(age > 4.0 && age < 4.9 && m.late > 45 && m.late < 135, msg);
        int frames = 0;
        while (frames < 200 && m.step(measured(frames), 4.9) > 3.0) ++frames;
        snprintf(msg, sizeof(msg), "a frame rate that rises from 55 to 180 FPS is followed after %d frames", frames);
        EXPECT(frames < 30, msg);
    }
    {
        GateModel m; // the processor is the limit
        run(m, 1500, 4.9, 4.0);
        const double delay = m.step(6.0, 4.9);
        snprintf(msg, sizeof(msg), "a simulation that takes longer than the render thread is not held back (starts after %.1f ms)", delay);
        EXPECT(delay == 1.0, msg);
        run(m, 1200, 4.9, 0.0);
        const double age = run(m, 900, 4.9, 0.0);
        snprintf(msg, sizeof(msg), "and just in time again when it gets faster (%.2f ms)", age);
        EXPECT(age > 3.0 && age < 3.9, msg);
    }
}

static void testWarpMatrixMath() {
    printf("=== Unit Tests: Warp Matrix Math ===\n");
    float tv[16], rv[16], pr[16];
    LatewarpDX11::buildWarpMatrices(std::numeric_limits<float>::quiet_NaN(),
                                    std::numeric_limits<float>::infinity(),
                                    -10.0f, 0.0f, 0.0f, 0.0f, tv, rv, pr,
                                    -5.0f, std::numeric_limits<float>::quiet_NaN());
    bool allFinite = true;
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(tv[i]) || !std::isfinite(rv[i]) || !std::isfinite(pr[i])) allFinite = false;
    }
    EXPECT(allFinite, "buildWarpMatrices handles NaN/Inf/zero-aspect/neg-zNear safely with finite outputs");

    // verify custom p00/p11 + real znear=7.0 override path
    LatewarpDX11::buildWarpMatrices(0.0f, 0.0f, 109.8f, 1.1852f, 0.5926f, 0.7023f, tv, rv, pr, 7.0f, 0.0f);
    EXPECT(fabsf(pr[0] - 0.5926f) < 1e-5f && fabsf(pr[5] - 0.7023f) < 1e-5f && fabsf(pr[14] - 7.0f) < 0.02f,
           "buildWarpMatrices preserves live shader P00/P11 and Deadlock zNear=7.0");

    // world-up yaw when pitched +45 deg up
    const float pitch45 = 0.78539816f;
    LatewarpDX11::buildWarpMatrices(5.0f, 0.0f, 109.8f, 1.1852f, 0.5926f, 0.7023f, tv, rv, pr, 7.0f, pitch45);
    EXPECT(fabsf(rv[5] - cosf(pitch45)) < 1e-4f && fabsf(rv[6] - sinf(pitch45)) < 1e-4f,
           "World-Up yaw encodes current camera pitch elevation in renderedView (zero roll distortion)");

    // deadlock itself stops at 89 degrees. how far the warp tilts the view from a given camera pitch:
    auto tiltDeg = [&](float cameraPitchDeg, float pitchUpDeg) {
        LatewarpDX11::buildWarpMatrices(0.0f, pitchUpDeg, 109.8f, 1.1852f, 0.5926f, 0.7023f, tv, rv, pr, 7.0f, cameraPitchDeg * 0.0174532925f);
        return (atan2f(tv[6], tv[5]) - atan2f(rv[6], rv[5])) * 57.2957795f;
    };
    EXPECT(fabsf(tiltDeg(-87.0f, -1.0f) + 1.0f) < 1e-3f && fabsf(tiltDeg(87.0f, 1.0f) - 1.0f) < 1e-3f, "aiming almost straight down or up still follows the mouse");
    EXPECT(fabsf(tiltDeg(-88.5f, -3.0f) + 0.5f) < 1e-3f && fabsf(tiltDeg(88.5f, 3.0f) - 0.5f) < 1e-3f, "but not beyond the 89 degrees where the game stops");
}

// camera angles and positions deadlock really used for the same standing hero (constant buffer dumps after setang)
struct RealCamera { double pitchDown, yaw, x, y, z; };

// where a point given in the first camera's view space (x right, y up, z forward) is seen by the second one, in the same axes
static void intoSecondView(const RealCamera& a, const RealCamera& b, const double in[3], double out[3]) {
    auto axes = [](const RealCamera& c, double m[3][3]) {
        const double p = c.pitchDown * 0.017453292519943, y = c.yaw * 0.017453292519943;
        const double f[3] = { cos(p) * cos(y), cos(p) * sin(y), -sin(p) }, r[3] = { sin(y), -cos(y), 0.0 };
        const double u[3] = { r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0] };
        for (int i = 0; i < 3; ++i) { m[0][i] = r[i]; m[1][i] = u[i]; m[2][i] = f[i]; }
    };
    double ma[3][3], mb[3][3];
    axes(a, ma); axes(b, mb);
    const double from[3] = { a.x - b.x, a.y - b.y, a.z - b.z };
    double world[3];
    for (int i = 0; i < 3; ++i) world[i] = in[0] * ma[0][i] + in[1] * ma[1][i] + in[2] * ma[2][i] + from[i];
    for (int k = 0; k < 3; ++k) out[k] = world[0] * mb[k][0] + world[1] * mb[k][1] + world[2] * mb[k][2];
}

// largest distance in pixels (1280x1080) between where the warp puts scene points and where the game renders them
static double warpErrorPx(const RealCamera& a, const RealCamera& b, float back, float right, double minDist, double maxDist) {
    const float p00 = 0.592593f, p11 = 0.702332f;
    float t[16], r[16], proj[16];
    LatewarpDX11::buildWarpMatrices((float)(a.yaw - b.yaw), (float)(a.pitchDown - b.pitchDown), 109.8f, 1.1852f, p00, p11, t, r, proj, 7.0f,
                                    (float)(-a.pitchDown * 0.017453292519943), back, right);
    double worst = 0.0;
    for (double dist : { 90.0, 107.5, 200.0, 500.0, 1500.0, 6000.0 }) for (double sx : { -0.7, -0.2, 0.3, 0.7 }) for (double sy : { -0.6, 0.0, 0.6 }) {
        if (dist < minDist || dist > maxDist) continue;
        const double v[3] = { sx / p00 * dist, sy / p11 * dist, dist };
        double truth[3];
        intoSecondView(a, b, v, truth);
        // view -> world with the inverse of the rendered view (rotation + translation, row vectors), then into the target view
        double w[3], got[3];
        const double q[3] = { v[0] - r[12], v[1] - r[13], v[2] - r[14] };
        for (int i = 0; i < 3; ++i) w[i] = q[0] * r[i * 4] + q[1] * r[i * 4 + 1] + q[2] * r[i * 4 + 2];
        for (int k = 0; k < 3; ++k) got[k] = w[0] * t[k] + w[1] * t[4 + k] + w[2] * t[8 + k] + t[12 + k];
        const double dx = (got[0] / got[2] - truth[0] / truth[2]) * p00 * 640.0, dy = (got[1] / got[2] - truth[1] / truth[2]) * p11 * 540.0;
        worst = std::max(worst, sqrt(dx * dx + dy * dy));
    }
    return worst;
}

static void testOrbitMatrices() {
    printf("=== Unit Tests: Orbit Around the Hero (against camera positions rendered by the game) ===\n");
    // looking up, the game also moves the camera a little closer to the hero (0.25 units for 5 degrees); that part is not modelled
    struct Case { const char* name; RealCamera a, b; float back; double limitPx = 0.5; };
    const Case cases[] = {
        { "yaw 1 deg",                    { 0, 180, 527.50, -1204.8125, 82.25 }, { 0, 179, 528.25, -1206.6875, 82.25 }, 107.5f },
        { "yaw 5 deg",                    { 0, 180, 527.50, -1204.8125, 82.25 }, { 0, 175, 530.875, -1214.34375, 82.25 }, 107.5f },
        { "yaw 5 deg, looking 45 down",   { 45, 180, 494.0625, -1204.8125, 156.3125 }, { 45, 175, 497.53125, -1211.40625, 156.3125 }, 104.4f },
        { "yaw 5 deg, looking 20 up",     { -20, 180, 517.34375, -1204.8125, 46.8125 }, { -20, 175, 520.75, -1213.4375, 46.8125 }, 103.3f },
        { "pitch 5 deg down",             { 0, 180, 527.50, -1204.8125, 82.25 }, { 5, 180, 527.0625, -1204.8125, 91.625 }, 107.5f },
        { "pitch 5 deg up",               { 0, 180, 527.50, -1204.8125, 82.25 }, { -5, 180, 526.84375, -1204.8125, 72.90625 }, 107.5f, 2.0 },
    };
    char msg[240];
    for (const Case& c : cases) {
        const double orbit = warpErrorPx(c.a, c.b, c.back, 43.3f, 0.0, 1e9), nearOnly = warpErrorPx(c.a, c.b, 0.0f, 0.0f, 0.0, 120.0);
        snprintf(msg, sizeof(msg), "%s: every point lands within %.2f px of the really rendered picture (rotation only: %.0f px off near the hero)", c.name, orbit, nearOnly);
        EXPECT(orbit < c.limitPx && nearOnly > 5.0, msg);
    }
    float t0[16], r0[16], p0[16];
    LatewarpDX11::buildWarpMatrices(3.0f, 1.0f, 109.8f, 1.1852f, 0.5926f, 0.7023f, t0, r0, p0, 7.0f, 0.3f, std::numeric_limits<float>::quiet_NaN(), 1e9f);
    bool finite = true;
    for (int i = 0; i < 16; ++i) finite = finite && std::isfinite(t0[i]) && std::fabs(t0[i]) < 1000.0f;
    EXPECT(finite, "an unusable orbit offset cannot break the matrices");
}

static void testLaunchOptions() {
    printf("=== Unit Tests: Steam Launch Options (layout of a real localconfig.vdf) ===\n");
    const std::string head =
        "\"UserLocalConfigStore\"\n{\n\t\"streaming_v2\"\n\t{\n\t\t\"1422450\"\n\t\t{\n\t\t\t\"LaunchOptions\"\t\t\"-wrong_section\"\n\t\t}\n\t}\n"
        "\t\"Software\"\n\t{\n\t\t\"Valve\"\n\t\t{\n\t\t\t\"Steam\"\n\t\t\t{\n\t\t\t\t\"apps\"\n\t\t\t\t{\n"
        "\t\t\t\t\t\"730\"\n\t\t\t\t\t{\n\t\t\t\t\t\t\"LaunchOptions\"\t\t\"-novid -other_game\"\n\t\t\t\t\t}\n"
        "\t\t\t\t\t\"1422450\"\n\t\t\t\t\t{\n\t\t\t\t\t\t\"LastPlayed\"\t\t\"1766390000\"\n\t\t\t\t\t\t\"cloud\"\n\t\t\t\t\t\t{\n\t\t\t\t\t\t\t\"LaunchOptions\"\t\t\"-too_deep\"\n\t\t\t\t\t\t}\n";
    const std::string tail = "\t\t\t\t\t}\n\t\t\t\t\t\"999\"\n\t\t\t\t\t{\n\t\t\t\t\t\t\"LaunchOptions\"\t\t\"-next_game\"\n\t\t\t\t\t}\n\t\t\t\t}\n\t\t\t}\n\t\t}\n\t}\n"
        "\t\"apptickets\"\n\t{\n\t\t\"1422450\"\t\t\"14000000\"\n\t}\n}\n";
    auto parse = [&](const std::string& options) { return parseSteamLaunchOptions(head + options + tail); };
    EXPECT(parse("\t\t\t\t\t\t\"LaunchOptions\"\t\t\"-dx11 -w 1280 -h 1080\"\n") == "-dx11 -w 1280 -h 1080", "Deadlock's own launch options are found");
    EXPECT(parse("\t\t\t\t\t\t\"launchoptions\"\t\t\"+exec \\\"my cfg\\\" -dir C:\\\\x\"\n") == "+exec \"my cfg\" -dir C:\\x", "escaped quotes and backslashes are decoded, key case does not matter");
    EXPECT(parse("").empty(), "no options set: nothing is taken from another game or section");
    const std::string whole = head + "\t\t\t\t\t\t\"LaunchOptions\"\t\t\"-dx11 -w 1280 -h 1080\"\n" + tail;
    bool safe = true;
    for (size_t n = 0; n < whole.size(); ++n) { // steam may be rewriting the file at this moment
        const std::string got = parseSteamLaunchOptions(std::string_view(whole).substr(0, n));
        safe = safe && (got.empty() || got == "-dx11 -w 1280 -h 1080");
    }
    EXPECT(safe && parseSteamLaunchOptions("}}}{{{\"\"").empty(), "a cut off or damaged file never yields partial options");

    LaunchArguments a = buildLaunchArguments(L"-dx11 -w 1280 -h 1080", L"", false);
    EXPECT(a.text == L"-steam -dx11 -w 1280 -h 1080 -insecure" && a.insecure && !a.usedDefault && !a.replacedVulkan, "Steam's options are used as they are, plus -insecure");
    a = buildLaunchArguments(L"  ", L"", false);
    EXPECT(a.text == L"-steam -dx11 -insecure" && !a.usedDefault, "a player without launch options keeps Deadlock's own resolution");
    a = buildLaunchArguments(std::nullopt, L"", false);
    EXPECT(a.text == L"-steam -dx11 -w 1280 -h 1080 -insecure" && a.usedDefault, "Steam's settings cannot be read: DX11 at 1280x1080");
    a = buildLaunchArguments(L"-w 1920 -h 1080 +exec \"my  cfg\"", L"+map x", false);
    EXPECT(a.text == L"-steam -w 1920 -h 1080 +exec \"my  cfg\" +map x -dx11 -insecure", "quoted text stays intact, extra arguments follow, DX11 is always asked for");
    a = buildLaunchArguments(L"-VULKAN -w 1280 -h 1080 -Insecure", L"", false);
    EXPECT(a.text == L"-steam -w 1280 -h 1080 -Insecure -dx11" && a.replacedVulkan && a.insecure, "-vulkan is left out for this launch, -insecure is not repeated");
    EXPECT(hasOption(L"\"D:\\Steam -insecure\\deadlock.exe\" -dx11 -Insecure", L"-insecure") && !hasOption(L"\"D:\\Steam -insecure\\deadlock.exe\" -dx11 -insecure2", L"-insecure"),
           "a running game counts as started with -insecure only if that is one of its options");
    a = buildLaunchArguments(L"cmd /c wrapper.bat \"%command%\" -dx11 -novid", L"", true);
    EXPECT(a.text == L"-steam -dx11 -novid" && !a.insecure, "only what follows %command% goes to the game; --no-insecure adds nothing");
}

int launcherMain(int argc, wchar_t** argv); // wmain of src/launcher.cpp, renamed by build.cmd

// this program as <fake>\mod\bin\Reflex2Launcher.exe: the real launcher, but the steam it finds in the registry is the fake one
static int runAsLauncher(int argc, char** argv) {
    const fs::path root = fs::path(getModuleDirectory(nullptr)).parent_path().parent_path();
    const std::wstring steam = (root / L"Steam").wstring();
    HKEY registry = nullptr, key = nullptr;
    if (RegLoadAppKeyW((root / L"registry").c_str(), &registry, KEY_ALL_ACCESS, 0, 0) != ERROR_SUCCESS ||
        RegCreateKeyExW(registry, L"Software\\Valve\\Steam", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr) != ERROR_SUCCESS ||
        RegSetValueExW(key, L"SteamPath", 0, REG_SZ, (const BYTE*)steam.c_str(), (DWORD)((steam.size() + 1) * sizeof(wchar_t))) != ERROR_SUCCESS ||
        RegOverridePredefKey(HKEY_CURRENT_USER, registry) != ERROR_SUCCESS || steamFolder() != steam) {
        return 99; // never go on with the real steam
    }
    std::vector<std::wstring> options;
    for (int i = 0; i < argc; ++i) options.emplace_back(argv[i], argv[i] + strlen(argv[i]));
    std::vector<wchar_t*> args;
    for (auto& o : options) args.push_back(o.data());
    return launcherMain(argc, args.data());
}

static bool isRunning(const wchar_t* exeName) {
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W p{ sizeof(p) };
    bool found = false;
    for (BOOL more = Process32FirstW(all, &p); more && !found; more = Process32NextW(all, &p)) found = _wcsicmp(p.szExeFile, exeName) == 0;
    CloseHandle(all);
    return found;
}

static void testVacWarning() {
    printf("=== Unit Tests: VAC Warning (the real launcher, with a fake Steam and a fake Deadlock) ===\n");
    FakeSteam fake;
    const fs::path bin = fake.root / L"mod" / L"bin", game = fake.steam / L"steamapps" / L"common" / L"Deadlock" / L"game" / L"bin" / L"win64";
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    FakeSteam::write(bin / L"DeadlockReflex2.dll", "not a dll");
    FakeSteam::write(bin / L"nvngx_latewarp.dll", "not a dll");
    FakeSteam::write(game / L"deadlock.exe", "not a program");
    fs::copy_file(self, bin / L"Reflex2Launcher.exe");

    std::string output;
    auto launcher = [&](const std::wstring& options, const std::string& typed) {
        const fs::path in = fake.root / L"typed.txt", out = fake.root / L"output.txt";
        FakeSteam::write(in, typed);
        SECURITY_ATTRIBUTES inherit{ sizeof(inherit), nullptr, TRUE };
        STARTUPINFOW si{ sizeof(si) };
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = CreateFileW(in.c_str(), GENERIC_READ, FILE_SHARE_READ, &inherit, OPEN_EXISTING, 0, nullptr);
        si.hStdOutput = si.hStdError = CreateFileW(out.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS, 0, nullptr);
        std::wstring command = L"launcher launcher " + options;
        PROCESS_INFORMATION pi{};
        DWORD exitCode = 98;
        if (CreateProcessW((bin / L"Reflex2Launcher.exe").c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            if (WaitForSingleObject(pi.hProcess, 20000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &exitCode);
            else TerminateProcess(pi.hProcess, 98);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        CloseHandle(si.hStdInput);
        CloseHandle(si.hStdOutput);
        std::ifstream file(out, std::ios::binary);
        output.assign(std::istreambuf_iterator<char>(file), {});
        return exitCode;
    };
    auto shown = [&](const char* text) { return output.find(text) != std::string::npos; };
    constexpr DWORD kStarted = 8, kVacActive = 10, kCancelled = 11; // 8: windows could not start this deadlock.exe, it is no program

    EXPECT(launcher(L"", "") == kStarted && shown("Launch arguments: -steam -dx11 -w 1280 -h 1080 -insecure (") && !shown("BANNED"),
           "a normal start keeps VAC off and asks nothing");
    EXPECT(launcher(L"--no-insecure", "") == kCancelled && shown("BANNED") && shown("permanent") && shown("I RISK A BAN"),
           "--no-insecure: before anything is started, the launcher warns of the permanent ban and says what to type");
    bool cancelled = true;
    for (const char* typed : { "\r\n", "y\r\n", "yes\r\n", "I RISK\r\n", "I RISK A BAN?\r\n", "no\r\nI RISK A BAN\r\n" }) {
        cancelled = cancelled && launcher(L"--no-insecure", typed) == kCancelled;
    }
    EXPECT(cancelled, "--no-insecure: Enter, y or anything else but these words cancels");
    EXPECT(launcher(L"--no-insecure", "  i risk a ban \r\n") == kStarted && shown("Launch arguments: -steam -dx11 -w 1280 -h 1080 ("),
           "--no-insecure: Deadlock starts with VAC on once the player has typed the words");
    FakeSteam::write(fake.steam / L"userdata" / L"11" / L"config" / L"localconfig.vdf",
                     "\"UserLocalConfigStore\"\n{\n\"Software\"\n{\n\"Valve\"\n{\n\"Steam\"\n{\n\"apps\"\n{\n\"1422450\"\n{\n\"LaunchOptions\"\t\t\"-insecure\"\n}\n}\n}\n}\n}\n}\n");
    EXPECT(launcher(L"--no-insecure", "") == kStarted && shown("Launch arguments: -steam -insecure -dx11\r\n") && !shown("BANNED"), "-insecure in Steam's own launch options keeps VAC off, so nothing is asked");

    if (isRunning(L"deadlock.exe")) {
        printf("  [SKIP] attaching: a real Deadlock is running, and it is left alone\n");
        return;
    }
    fs::copy_file(self, fake.root / L"deadlock.exe");
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION running{};
    std::wstring command = L"deadlock game";
    CreateProcessW((fake.root / L"deadlock.exe").c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &running);
    EXPECT(launcher(L"--attach", "I RISK A BAN\r\n") == kVacActive, "--attach leaves a Deadlock alone that runs with VAC on");
    EXPECT(launcher(L"--attach --no-insecure", "") == kCancelled && shown("BANNED"), "--attach --no-insecure warns and asks as well, before it touches the game");
    TerminateProcess(running.hProcess, 0);
    WaitForSingleObject(running.hProcess, 5000);
    CloseHandle(running.hThread);
    CloseHandle(running.hProcess);
}

// hands a texture of any format to the overlay as back buffer; nothing else of the interface is used by it
struct FakeSwapChain final : IDXGISwapChain {
    ComPtr<ID3D11Texture2D> buffer;
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT, REFIID riid, void** out) override { return buffer.CopyTo(riid, out); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Present(UINT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL*, IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT, UINT, DXGI_FORMAT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT*) override { return E_NOTIMPL; }
};

// user32 functions that only work on the thread that owns the window: calls made by overlay code on a render thread are counted
static thread_local bool t_renderThread = false;
static std::atomic<int> g_foreignCalls{0};
#define SPY(Name, Ret, Params, Args) \
    static Ret(WINAPI* o##Name) Params = nullptr; \
    static Ret WINAPI spy##Name Params { if (t_renderThread) g_foreignCalls++; return o##Name Args; }
SPY(SetCapture, HWND, (HWND w), (w))
SPY(ReleaseCapture, BOOL, (), ())
SPY(GetCapture, HWND, (), ())
SPY(TrackMouseEvent, BOOL, (LPTRACKMOUSEEVENT t), (t))
SPY(GetMessageExtraInfo, LPARAM, (), ())
SPY(GetKeyState, SHORT, (int k), (k))
SPY(SetCursor, HCURSOR, (HCURSOR c), (c))
SPY(GetKeyboardLayout, HKL, (DWORD t), (t))
#undef SPY

static void testOverlay() {
    printf("=== Unit Tests: Settings Overlay (window thread + render thread, software device) ===\n");
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        EXPECT(false, "WARP device created");
        return;
    }
    MH_Initialize();
#define INSTALL(Name) MH_CreateHookApi(L"user32", #Name, reinterpret_cast<void*>(&spy##Name), reinterpret_cast<void**>(&o##Name));
    INSTALL(SetCapture) INSTALL(ReleaseCapture) INSTALL(GetCapture) INSTALL(TrackMouseEvent)
    INSTALL(GetMessageExtraInfo) INSTALL(GetKeyState) INSTALL(SetCursor) INSTALL(GetKeyboardLayout)
#undef INSTALL
    MH_EnableHook(MH_ALL_HOOKS);

    FakeSwapChain sc;
    auto useBackbuffer = [&](DXGI_FORMAT fmt) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = 1280; d.Height = 1080; d.MipLevels = 1; d.ArraySize = 1; d.SampleDesc.Count = 1;
        d.Format = fmt; d.BindFlags = D3D11_BIND_RENDER_TARGET;
        sc.buffer.Reset();
        dev->CreateTexture2D(&d, nullptr, &sc.buffer);
    };
    auto pixelsDrawn = [&](int x0, int y0, int x1, int y1) { // counts texels that are not black any more
        D3D11_TEXTURE2D_DESC d{};
        sc.buffer->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stg;
        dev->CreateTexture2D(&d, nullptr, &stg);
        ctx->CopyResource(stg.Get(), sc.buffer.Get());
        D3D11_MAPPED_SUBRESOURCE map{};
        ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &map);
        int n = 0;
        for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
            n += (((const uint32_t*)((const uint8_t*)map.pData + y * map.RowPitch))[x] & 0x00FFFFFFu) != 0;
        }
        ctx->Unmap(stg.Get(), 0);
        return n;
    };

    ModConfig cfg;
    WarpTelemetry warp;
    warp.ready = true;
    OverlayStats st;
    st.width = 1280; st.height = 1080; st.windowFocused = true; st.osCursorVisible = true;
    UiOverlay ui;
    auto onRenderThread = [](auto&& fn) { std::thread([&] { t_renderThread = true; fn(); t_renderThread = false; }).join(); };
    auto frame = [&] { onRenderThread([&] { ui.render(&sc, ctx.Get(), cfg, warp, st); }); };
    auto arrives = [&](auto&& isExpected) { // imgui spreads input over several frames
        bool seen = false;
        for (int i = 0; i < 4; ++i) {
            frame();
            for (const ImGuiInputEvent& e : ImGui::GetCurrentContext()->InputEventsTrail) seen = seen || isExpected(e);
        }
        return seen;
    };
    auto message = [&](UINT msg, WPARAM wp, LPARAM lp) { return ui.handleWndProc(msg, wp, lp, st.osCursorVisible); };
    useBackbuffer(DXGI_FORMAT_R8G8B8A8_UNORM);
    onRenderThread([&] { ui.init(dev.Get(), ctx.Get()); });
    ImGuiIO& io = ImGui::GetIO();

    // pill in the esc menu: at (14, 96), button centre around (120, 113)
    const LPARAM pill = MAKELPARAM(120, 113);
    auto clickPill = [&] {
        message(WM_MOUSEMOVE, 0, pill);
        frame();
        const bool swallowed = message(WM_LBUTTONDOWN, MK_LBUTTON, pill);
        frame();
        message(WM_LBUTTONUP, 0, pill);
        frame();
        frame();
        return swallowed && ui.isMenuOpen();
    };
    frame();
    frame();
    EXPECT(clickPill(), "clicking the 'Reflex 2 [F8]' pill opens the settings panel and the game never sees the click");
    ui.setMenuOpen(false);
    frame();
    frame();
    EXPECT(message(WM_LBUTTONDOWN, MK_LBUTTON, pill), "after closing the panel the pill reacts without moving the mouse first");
    frame();
    st.windowFocused = false; // alt-tab with the button held: the release goes to another window
    frame();
    st.windowFocused = true;
    frame();
    message(WM_MOUSEMOVE, 0, MAKELPARAM(900, 700));
    frame();
    EXPECT(!message(WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(900, 700)), "after Alt-Tab in the middle of a pill click, the next click still reaches the game's own menu");
    message(WM_LBUTTONUP, 0, MAKELPARAM(900, 700));
    frame();
    frame();
    EXPECT(clickPill(), "the pill still works after that");

    message(WM_MOUSEWHEEL, MAKEWPARAM(0, WHEEL_DELTA), 0);
    EXPECT(arrives([](const ImGuiInputEvent& e) { return e.Type == ImGuiInputEventType_MouseWheel && e.MouseWheel.WheelY == 1.0f; }), "mouse wheel reaches the panel");

    // ctrl is down on the window's thread, which is the only thread that knows
    BYTE keys[256]{};
    keys[VK_CONTROL] = 0x80;
    SetKeyboardState(keys);
    message(WM_KEYDOWN, VK_CONTROL, 0x001D0001);
    message(WM_KEYDOWN, VK_LEFT, 0x014B0001);
    message(WM_CHAR, L'7', 1);
    const bool typed = arrives([](const ImGuiInputEvent& e) { return e.Type == ImGuiInputEventType_Text && e.Text.Char == '7'; });
    EXPECT(io.KeyCtrl && ImGui::IsKeyDown(ImGuiKey_LeftArrow) && typed, "Ctrl, arrow keys and typed digits reach the panel (Ctrl+click on a slider to type a value)");
    keys[VK_CONTROL] = 0;
    SetKeyboardState(keys);
    message(WM_KEYUP, VK_CONTROL, 0xC01D0001);
    message(WM_KILLFOCUS, 0, 0);
    frame();
    frame();
    EXPECT(!io.KeyCtrl && !ImGui::IsKeyDown(ImGuiKey_LeftArrow), "keys are released when the window loses focus (Alt-Tab)");
    message(WM_SETFOCUS, 0, 0);

    // mid-gameplay: the os cursor is hidden and re-centred by sdl3, the panel follows raw mouse counts instead
    st.osCursorVisible = false;
    ui.setMenuOpen(false);
    frame();
    ui.setMenuOpen(true);
    frame();
    ui.onRawMenuMouse(25, -40, 0, 0);
    message(WM_MOUSEMOVE, 0, MAKELPARAM(3, 3));
    frame();
    EXPECT(io.MousePos.x == 665.0f && io.MousePos.y == 500.0f, "mid-gameplay cursor starts centred, follows raw counts and ignores OS mouse messages");
    ui.onRawMenuMouse(0, 0, RI_MOUSE_LEFT_BUTTON_DOWN, 0);
    frame();
    const bool rawDown = io.MouseDown[0];
    ui.onRawMenuMouse(0, 0, RI_MOUSE_LEFT_BUTTON_UP, 0);
    frame();
    EXPECT(rawDown && !io.MouseDown[0], "mid-gameplay clicks reach the panel");
    for (bool escMenu : { false, true }) { // with the esc menu open the pill takes the place of the panel
        st.osCursorVisible = escMenu;
        ui.setMenuOpen(true);
        frame();
        message(WM_KEYDOWN, VK_LEFT, 0x014B0001);
        if (escMenu) message(WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(3, 3));
        else ui.onRawMenuMouse(0, 0, RI_MOUSE_LEFT_BUTTON_DOWN, 0);
        frame();
        frame();
        const bool held = ImGui::IsKeyDown(ImGuiKey_LeftArrow) && io.MouseDown[0];
        message(WM_KEYDOWN, VK_ESCAPE, 1);
        frame();
        frame();
        const bool closed = !ui.isMenuOpen();
        ui.setMenuOpen(true); // key and button were released while the panel was closed and could not see it
        frame();
        frame();
        EXPECT(held && closed && !ImGui::IsKeyDown(ImGuiKey_LeftArrow) && !io.MouseDown[0],
               escMenu ? "Escape closes the panel in the ESC menu, and nothing held down is stuck when it opens again"
                       : "Escape closes the panel mid-gameplay, and nothing held down is stuck when it opens again");
        ui.setMenuOpen(false);
        frame();
    }
    st.osCursorVisible = false;

    char msg[160];
    snprintf(msg, sizeof(msg), "no window-thread-only user32 call is made on the render thread (%d calls)", g_foreignCalls.load());
    EXPECT(g_foreignCalls.load() == 0, msg);

    // with alt held, windows sends the same key as a system key, with bit 29 set
    message(WM_SYSKEYDOWN, VK_F9, 0x20000001);
    message(WM_SYSKEYDOWN, VK_F8, 0x20000001);
    frame();
    EXPECT(cfg.enabled && !ui.isMenuOpen(), "Alt+F9 and Alt+F8 (recording and streaming in NVIDIA's app) do not reach the mod");
    ui.setMenuOpen(false);

    // f9 during play: nothing of the overlay was drawn for a while
    Sleep(2100);
    useBackbuffer(DXGI_FORMAT_R8G8B8A8_UNORM);
    message(WM_KEYDOWN, VK_F9, 1);
    frame();
    useBackbuffer(DXGI_FORMAT_R8G8B8A8_UNORM);
    onRenderThread([&] { ui.onBeforeResize(); });
    frame();
    EXPECT(!cfg.enabled && pixelsDrawn(440, 24, 840, 60) > 500, "F9 mid-gameplay: the ON/OFF message stays visible for more than one frame");

    for (DXGI_FORMAT fmt : { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_R10G10B10A2_TYPELESS }) {
        message(WM_KEYDOWN, VK_F9, 1);
        onRenderThread([&] { ui.onBeforeResize(); });
        useBackbuffer(fmt);
        frame();
        snprintf(msg, sizeof(msg), "overlay draws into a typeless back buffer (DXGI format %d)", (int)fmt);
        EXPECT(pixelsDrawn(440, 24, 840, 60) > 500, msg);
    }

    onRenderThread([&] { ui.shutdown(); });
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
}

// number of times the hook of each tested context function was called
static int g_hookCalls[9];
static bool g_flushInHook = false;
template <int Index, class... Args>
static void countHookCall(ID3D11DeviceContext* ctx, Args...) {
    ++g_hookCalls[Index];
    if (g_flushInHook) ctx->Flush();
}

// waits until the gpu has worked through everything submitted so far. a command it cannot execute removes the device.
static bool gpuFinishesWithoutError(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    const D3D11_QUERY_DESC qd{ D3D11_QUERY_EVENT, 0 };
    ComPtr<ID3D11Query> done;
    if (FAILED(dev->CreateQuery(&qd, &done))) return false;
    ctx->End(done.Get());
    ctx->Flush();
    for (int ms = 0; ms < 3000 && ctx->GetData(done.Get(), nullptr, 0, 0) == S_FALSE; ++ms) Sleep(1);
    return dev->GetDeviceRemovedReason() == S_OK;
}

// d3d11 exchanges the functions of the immediate context while a program runs. every call has to reach the hook exactly
// once and still do its work, no matter in which state the context was when the hooks were installed.
static void testContextHooks(D3D_DRIVER_TYPE driver, bool installAfterFlush) {
    printf("=== Immediate context hooks (%s, installed %s) ===\n", driver == D3D_DRIVER_TYPE_WARP ? "WARP" : "GPU",
           installAfterFlush ? "right after a Flush" : "on an idle context");
    ComPtr<ID3D11Device> dev, probeDev;
    ComPtr<ID3D11DeviceContext> ctx, probeCtx;
    ComPtr<ID3D11Multithread> threading;
    D3D11CreateDevice(nullptr, driver, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &probeDev, nullptr, &probeCtx);
    D3D11CreateDevice(nullptr, driver, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    EXPECT(probeCtx && ctx && SUCCEEDED(ctx.As(&threading)), "D3D11 devices created");
    if (!probeCtx || !threading) return;

    constexpr UINT N = 8;
    auto texture = [&](DXGI_FORMAT fmt, UINT bind, D3D11_USAGE usage, UINT samples) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = d.Height = N; d.MipLevels = 1; d.ArraySize = 1; d.Format = fmt; d.SampleDesc.Count = samples;
        d.Usage = usage; d.BindFlags = bind; d.CPUAccessFlags = usage == D3D11_USAGE_STAGING ? D3D11_CPU_ACCESS_READ : 0;
        ComPtr<ID3D11Texture2D> t;
        dev->CreateTexture2D(&d, nullptr, &t);
        return t;
    };
    const DXGI_FORMAT rgba = DXGI_FORMAT_R8G8B8A8_UNORM;
    auto target = texture(rgba, D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 1);
    auto white = texture(rgba, D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 1);
    auto whiteMs = texture(rgba, D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 4);
    auto depth = texture(DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL, D3D11_USAGE_DEFAULT, 1);
    auto colorStaging = texture(rgba, 0, D3D11_USAGE_STAGING, 1);
    auto depthStaging = texture(DXGI_FORMAT_R32_TYPELESS, 0, D3D11_USAGE_STAGING, 1);
    ComPtr<ID3D11RenderTargetView> rtv, whiteRtv, whiteMsRtv;
    dev->CreateRenderTargetView(target.Get(), nullptr, &rtv);
    dev->CreateRenderTargetView(white.Get(), nullptr, &whiteRtv);
    dev->CreateRenderTargetView(whiteMs.Get(), nullptr, &whiteMsRtv);
    D3D11_DEPTH_STENCIL_VIEW_DESC dd{ DXGI_FORMAT_D32_FLOAT, D3D11_DSV_DIMENSION_TEXTURE2D, 0, {} };
    ComPtr<ID3D11DepthStencilView> dsv;
    dev->CreateDepthStencilView(depth.Get(), &dd, &dsv);

    const char* hlsl = "float4 vs(uint i : SV_VertexID) : SV_Position { return float4(i == 2 ? 3 : -1, i == 1 ? 3 : -1, 0.5, 1); }"
                       "float4 ps() : SV_Target { return 1; }";
    ComPtr<ID3DBlob> vsCode, psCode;
    D3DCompile(hlsl, strlen(hlsl), nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vsCode, nullptr);
    D3DCompile(hlsl, strlen(hlsl), nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &psCode, nullptr);
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps);
    const uint16_t indices[] = { 0, 1, 2 };
    D3D11_BUFFER_DESC ibd{ sizeof(indices), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER, 0, 0, 0 };
    D3D11_SUBRESOURCE_DATA ibInit{ indices, 0, 0 };
    ComPtr<ID3D11Buffer> ib;
    dev->CreateBuffer(&ibd, &ibInit, &ib);
    const FLOAT black[4]{}, ones[4]{ 1, 1, 1, 1 };
    ctx->ClearRenderTargetView(whiteRtv.Get(), ones);
    ctx->ClearRenderTargetView(whiteMsRtv.Get(), ones);

    MH_Initialize();
    if (installAfterFlush) ctx->Flush();
    ContextFunctions fns;
    bool hooked = fns.lookUp(probeCtx.Get());
    EXPECT(gpuFinishesWithoutError(probeDev.Get(), probeCtx.Get()), "looking up the functions does not provoke a GPU error");
    hooked &= ContextHook<&countHookCall<0, UINT, UINT, INT>>::create(fns.at(12));
    hooked &= ContextHook<&countHookCall<1, UINT, UINT>>::create(fns.at(13));
    hooked &= ContextHook<&countHookCall<2, UINT, UINT, UINT, INT, UINT>>::create(fns.at(20));
    hooked &= ContextHook<&countHookCall<3, UINT, UINT, UINT, UINT>>::create(fns.at(21));
    hooked &= ContextHook<&countHookCall<4, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*>>::create(fns.at(33));
    hooked &= ContextHook<&countHookCall<5, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*>>::create(fns.at(46));
    hooked &= ContextHook<&countHookCall<6, ID3D11Resource*, ID3D11Resource*>>::create(fns.at(47));
    hooked &= ContextHook<&countHookCall<7, ID3D11DepthStencilView*, UINT, FLOAT, UINT8>>::create(fns.at(53));
    hooked &= ContextHook<&countHookCall<8, ID3D11Resource*, UINT, ID3D11Resource*, UINT, DXGI_FORMAT>>::create(fns.at(57));
    EXPECT(hooked, "both working versions of all 9 functions found and hooked");
    MH_EnableHook(MH_ALL_HOOKS);

    // smallest value of the first texel channel over the whole texture (1 = everything written)
    auto lowest = [&](ID3D11Texture2D* tex, ID3D11Texture2D* staging, bool isDepth) {
        ctx->CopyResource(staging, tex);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) return -1.0f;
        float low = 2.0f;
        for (UINT y = 0; y < N; ++y) {
            const auto* row = static_cast<const uint8_t*>(m.pData) + (size_t)y * m.RowPitch;
            for (UINT x = 0; x < N; ++x) low = std::min(low, isDepth ? reinterpret_cast<const float*>(row)[x] : row[x * 4] / 255.0f);
        }
        ctx->Unmap(staging, 0);
        return low;
    };
    auto colorWritten = [&] { return lowest(target.Get(), colorStaging.Get(), false) == 1.0f; };
    ID3D11RenderTargetView* const targetView = rtv.Get();

    const char* const states[] = { "idle", "after a Flush", "right after switching thread protection", "hook flushes the context itself" };
    for (const BOOL protect : { FALSE, TRUE }) for (int state = 0; state < (int)std::size(states); ++state) {
        std::string missed, repeated, broken;
        for (int fn = 0; fn < 9; ++fn) {
            // everything a call needs, then the state under test. binding does not end the time after a flush, gpu work does.
            ctx->ClearState();
            const D3D11_VIEWPORT vp{ 0, 0, (float)N, (float)N, 0, 1 };
            ctx->RSSetViewports(1, &vp);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
            ctx->VSSetShader(vs.Get(), nullptr, 0);
            ctx->PSSetShader(ps.Get(), nullptr, 0);
            if (fn != 4) ctx->OMSetRenderTargets(1, &targetView, nullptr);
            threading->SetMultithreadProtected(state == 2 ? !protect : protect);
            ctx->ClearRenderTargetView(rtv.Get(), black);
            ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
            if (state == 1) ctx->Flush();
            if (state == 2) threading->SetMultithreadProtected(protect);

            memset(g_hookCalls, 0, sizeof(g_hookCalls));
            g_flushInHook = (state == 3);
            const char* name = "";
            switch (fn) {
                case 0: name = "DrawIndexed"; ctx->DrawIndexed(3, 0, 0); break;
                case 1: name = "Draw"; ctx->Draw(3, 0); break;
                case 2: name = "DrawIndexedInstanced"; ctx->DrawIndexedInstanced(3, 1, 0, 0, 0); break;
                case 3: name = "DrawInstanced"; ctx->DrawInstanced(3, 1, 0, 0); break;
                case 4: name = "OMSetRenderTargets"; ctx->OMSetRenderTargets(1, &targetView, nullptr); break;
                case 5: name = "CopySubresourceRegion"; ctx->CopySubresourceRegion(target.Get(), 0, 0, 0, 0, white.Get(), 0, nullptr); break;
                case 6: name = "CopyResource"; ctx->CopyResource(target.Get(), white.Get()); break;
                case 7: name = "ClearDepthStencilView"; ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0); break;
                case 8: name = "ResolveSubresource"; ctx->ResolveSubresource(target.Get(), 0, whiteMs.Get(), 0, rgba); break;
            }
            const int calls = g_hookCalls[fn];
            g_flushInHook = false;
            bool worked = false;
            if (fn == 4) {
                ComPtr<ID3D11RenderTargetView> bound;
                ctx->OMGetRenderTargets(1, &bound, nullptr);
                worked = bound.Get() == targetView;
            } else {
                worked = fn == 7 ? lowest(depth.Get(), depthStaging.Get(), true) == 1.0f : colorWritten();
            }
            if (calls == 0) missed += std::string(" ") + name;
            if (calls > 1) repeated += std::string(" ") + name;
            if (!worked) broken += std::string(" ") + name;
        }
        if (!missed.empty() || !repeated.empty() || !broken.empty()) {
            printf("      missed:%s | seen more than once:%s | without effect:%s\n", missed.c_str(), repeated.c_str(), broken.c_str());
        }
        char msg[160];
        snprintf(msg, sizeof(msg), "thread protection %s, %s: all 9 functions reach their hook once and do their work", protect ? "on" : "off", states[state]);
        EXPECT(missed.empty() && repeated.empty() && broken.empty(), msg);
    }
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
}

// every binding a draw call depends on, as plain values, so two moments can be compared
static std::vector<uint64_t> snapshotPipeline(ID3D11DeviceContext* ctx) {
    std::vector<uint64_t> out;
    auto add = [&](IUnknown* p) { out.push_back(reinterpret_cast<uint64_t>(p)); if (p) p->Release(); };
    auto addAll = [&](auto& arr) { for (auto* p : arr) add(p); };
    ID3D11RenderTargetView* rtvs[8]{}; ID3D11DepthStencilView* dsv = nullptr;
    ctx->OMGetRenderTargets(8, rtvs, &dsv); addAll(rtvs); add(dsv);
    ID3D11BlendState* bs = nullptr; float factor[4]{}; UINT mask = 0;
    ctx->OMGetBlendState(&bs, factor, &mask); add(bs); out.push_back(mask);
    for (float v : factor) out.push_back((uint64_t)(v * 1000.0f));
    ID3D11DepthStencilState* dss = nullptr; UINT ref = 0;
    ctx->OMGetDepthStencilState(&dss, &ref); add(dss); out.push_back(ref);
    ID3D11RasterizerState* rs = nullptr; ctx->RSGetState(&rs); add(rs);
    UINT n = 16; D3D11_VIEWPORT vp[16]{}; ctx->RSGetViewports(&n, vp); out.push_back(n); out.push_back((uint64_t)vp[0].Width);
    n = 16; D3D11_RECT rc[16]{}; ctx->RSGetScissorRects(&n, rc); out.push_back(n); out.push_back((uint64_t)rc[0].right);
    ID3D11InputLayout* il = nullptr; ctx->IAGetInputLayout(&il); add(il);
    D3D11_PRIMITIVE_TOPOLOGY topo{}; ctx->IAGetPrimitiveTopology(&topo); out.push_back(topo);
    ID3D11Buffer* vb[16]{}; UINT stride[16]{}, offset[16]{};
    ctx->IAGetVertexBuffers(0, 16, vb, stride, offset); addAll(vb); out.push_back(stride[0]); out.push_back(offset[0]);
    ID3D11Buffer* ib = nullptr; DXGI_FORMAT ibf{}; UINT ibo = 0; ctx->IAGetIndexBuffer(&ib, &ibf, &ibo); add(ib); out.push_back(ibf); out.push_back(ibo);
    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr; ID3D11GeometryShader* gs = nullptr;
    ID3D11HullShader* hs = nullptr; ID3D11DomainShader* ds = nullptr; ID3D11ComputeShader* cs = nullptr;
    ctx->VSGetShader(&vs, nullptr, nullptr); ctx->PSGetShader(&ps, nullptr, nullptr); ctx->GSGetShader(&gs, nullptr, nullptr);
    ctx->HSGetShader(&hs, nullptr, nullptr); ctx->DSGetShader(&ds, nullptr, nullptr); ctx->CSGetShader(&cs, nullptr, nullptr);
    add(vs); add(ps); add(gs); add(hs); add(ds); add(cs);
#define SNAPSHOT_STAGE(S) { ID3D11ShaderResourceView* srv[16]{}; ID3D11Buffer* cb[14]{}; ID3D11SamplerState* smp[16]{}; \
    ctx->S##GetShaderResources(0, 16, srv); ctx->S##GetConstantBuffers(0, 14, cb); ctx->S##GetSamplers(0, 16, smp); \
    addAll(srv); addAll(cb); addAll(smp); }
    SNAPSHOT_STAGE(VS) SNAPSHOT_STAGE(PS) SNAPSHOT_STAGE(GS) SNAPSHOT_STAGE(CS)
#undef SNAPSHOT_STAGE
    ID3D11UnorderedAccessView* uav[8]{}; ctx->CSGetUnorderedAccessViews(0, 8, uav); addAll(uav);
    return out;
}

static void testRealGpuLatewarpDX11() {
    printf("=== GPU Hardware Tests: Official NVIDIA LatewarpDX11 (Exact Deadlock Formats) ===\n");
    ComPtr<IDXGIFactory4> factory;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d{};
        adapter->GetDesc1(&d);
        if (d.VendorId == 0x10DE) break;
        adapter.Reset();
    }
    EXPECT(adapter != nullptr, "NVIDIA GPU adapter found");
    if (!adapter) return;

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    HRESULT hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    EXPECT(SUCCEEDED(hr), "D3D11CreateDevice succeeded");
    if (FAILED(hr)) return;

    LatewarpDX11 lw;
    bool ok = lw.init(dev.Get(), adapter.Get(), getModuleDirectory(nullptr)); // finds runtime\ next to the folder of this program
    EXPECT(ok && lw.isReady(), "LatewarpDX11::init succeeded with official NVIDIA nvngx_latewarp.dll");
    if (!ok) return;

    auto runResTest = [&](uint32_t W, uint32_t H, bool testNearMask) {
        // deadlock color rt format
        std::vector<uint32_t> img(W * H, 0xFF302010u);
        uint32_t cx = W / 2;
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = cx - 10; x < cx + 10; ++x)
                img[y * W + x] = 0xFF0000FFu; // vertical red bar (background)
        // put a foreground green square on the left side at x=[200..260], y=[200..260]
        for (uint32_t y = 200; y < 260; ++y)
            for (uint32_t x = 200; x < 260; ++x)
                img[y * W + x] = 0xFF00FF00u;

        D3D11_TEXTURE2D_DESC cd{};
        cd.Width = W; cd.Height = H; cd.MipLevels = 1; cd.ArraySize = 1;
        cd.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        cd.SampleDesc.Count = 1; cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initC{ img.data(), W * 4, 0 };
        ComPtr<ID3D11Texture2D> rtTex;
        dev->CreateTexture2D(&cd, &initC, &rtTex);

        // deadlock depth format (znear=7.0: bg=0.01 -> 700u, hero=0.07 -> 100u)
        std::vector<uint32_t> d24(W * H, (uint32_t)(0.01f * 16777215.0f));
        for (uint32_t y = 200; y < 260; ++y)
            for (uint32_t x = 200; x < 260; ++x)
                d24[y * W + x] = (uint32_t)(0.07f * 16777215.0f);
        D3D11_TEXTURE2D_DESC dd = cd;
        dd.Format = DXGI_FORMAT_R24G8_TYPELESS;
        dd.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initD{ d24.data(), W * 4, 0 };
        ComPtr<ID3D11Texture2D> depthTex;
        dev->CreateTexture2D(&dd, &initD, &depthTex);

        D3D11_TEXTURE2D_DESC sd = cd;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stg;
        dev->CreateTexture2D(&sd, nullptr, &stg);

        // zero delta should skip
        WarpRequest req{};
        req.srcColorRT = rtTex.Get();
        req.srcDepth = depthTex.Get();
        req.yawRightDeg = 0.0f;
        req.pitchUpDeg = 0.0f;
        req.customP00 = 0.5926f;
        req.customP11 = 0.7023f;
        req.zNear = 7.0f;
        req.depthInverted = true;
        uint64_t skipsBefore = lw.telemetry().totalSkips;
        EXPECT(lw.warpPreHud(ctx.Get(), req) && lw.telemetry().totalSkips == skipsBefore + 1,
               "Zero-delta skips GPU warp cleanly (0 overhead)");

        // +5 deg yaw warp with hideout projection
        req.yawRightDeg = 5.0f;
        req.nearMaskEnabled = testNearMask;
        req.nearMaskDepth = 0.055f;
        EXPECT(lw.warpPreHud(ctx.Get(), req),
               testNearMask ? "warpPreHud(+5 deg, NearMask ON @ 0.055) succeeded" : "warpPreHud(+5 deg, Deadlock CB proj) succeeded");

        ctx->CopyResource(stg.Get(), rtTex.Get());
        D3D11_MAPPED_SUBRESOURCE map{};
        ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &map);

        int redMin = 99999;
        const uint32_t* rowMid = (const uint32_t*)((const uint8_t*)map.pData + (H / 2) * map.RowPitch);
        for (uint32_t x = 0; x < W; ++x) {
            if ((rowMid[x] & 0xFF) > 200 && ((rowMid[x] >> 8) & 0xFF) < 50) {
                redMin = (int)x; break;
            }
        }
        // theoretical shift at p00=0.5926, w=1280: -tan(5 deg)*0.5926*640 = -33.2 px
        EXPECT(redMin < (int)(cx - 20), "3D background RED bar shifted LEFT by official NVIDIA Reflex 2");

        if (testNearMask) {
            uint32_t fgPx = ((const uint32_t*)((const uint8_t*)map.pData + 230 * map.RowPitch))[230];
            uint32_t leftEdge = ((const uint32_t*)((const uint8_t*)map.pData + 230 * map.RowPitch))[202];
            EXPECT(((fgPx >> 8) & 0xFF) > 200 && ((leftEdge >> 8) & 0xFF) > 200,
                   "Near-depth NoWarpMask pinned hero-distance (0.07 > 0.055) foreground geometry");
        }
        ctx->Unmap(stg.Get(), 0);
    };

    // pitch direction verification (+5 deg up -> scene shifts down, -5 deg down -> scene shifts up)
    auto runPitchTest = [&](float pitchDeg) {
        const uint32_t W = 1280, H = 1080, mid = H / 2;
        std::vector<uint32_t> img(W * H, 0xFF302010u);
        for (uint32_t y = mid - 10; y < mid + 10; ++y)
            for (uint32_t x = 0; x < W; ++x)
                img[y * W + x] = 0xFF0000FFu;
        D3D11_TEXTURE2D_DESC cd{};
        cd.Width = W; cd.Height = H; cd.MipLevels = 1; cd.ArraySize = 1;
        cd.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS; cd.SampleDesc.Count = 1;
        cd.Usage = D3D11_USAGE_DEFAULT; cd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initC{ img.data(), W * 4, 0 };
        ComPtr<ID3D11Texture2D> rtTex; dev->CreateTexture2D(&cd, &initC, &rtTex);
        std::vector<uint32_t> d24(W * H, (uint32_t)(0.01f * 16777215.0f));
        D3D11_TEXTURE2D_DESC dd = cd; dd.Format = DXGI_FORMAT_R24G8_TYPELESS;
        dd.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initD{ d24.data(), W * 4, 0 };
        ComPtr<ID3D11Texture2D> depthTex; dev->CreateTexture2D(&dd, &initD, &depthTex);
        D3D11_TEXTURE2D_DESC sd = cd; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stg; dev->CreateTexture2D(&sd, nullptr, &stg);

        WarpRequest req{};
        req.srcColorRT = rtTex.Get(); req.srcDepth = depthTex.Get();
        req.yawRightDeg = 0.0f; req.pitchUpDeg = pitchDeg;
        req.customP00 = 0.5926f; req.customP11 = 0.7023f; req.zNear = 7.0f; req.depthInverted = true;
        EXPECT(lw.warpPreHud(ctx.Get(), req), pitchDeg > 0 ? "warpPreHud(+5 deg pitch UP) succeeded" : "warpPreHud(-5 deg pitch DOWN) succeeded");

        ctx->CopyResource(stg.Get(), rtTex.Get());
        D3D11_MAPPED_SUBRESOURCE map{}; ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &map);
        int minY = 99999, maxY = -1;
        for (uint32_t y = 0; y < H; ++y) {
            uint32_t px = ((const uint32_t*)((const uint8_t*)map.pData + y * map.RowPitch))[W / 2];
            if ((px & 0xFF) > 200 && ((px >> 8) & 0xFF) < 50) {
                if ((int)y < minY) minY = (int)y;
                if ((int)y > maxY) maxY = (int)y;
            }
        }
        ctx->Unmap(stg.Get(), 0);
        int shiftY = ((minY + maxY) / 2) - (int)mid;
        // theoretical at p11=0.7023, h=1080: tan(5 deg)*0.7023*540 = +/-33.2 px
        if (pitchDeg > 0) {
            EXPECT(shiftY >= 22 && shiftY <= 45, "+5 deg pitch UP shifted horizontal bar DOWN (+33 px expected)");
        } else {
            EXPECT(shiftY <= -22 && shiftY >= -45, "-5 deg pitch DOWN shifted horizontal bar UP (-33 px expected)");
        }
    };

    // colour + depth pair in deadlock's exact formats; row / column painter decides the colour
    struct TestScene { ComPtr<ID3D11Texture2D> color, depth, readback; };
    auto makeScene = [&](uint32_t W, uint32_t H, float depthValue, auto&& paint) {
        TestScene t;
        std::vector<uint32_t> img(W * H), d24(W * H, (uint32_t)(depthValue * 16777215.0f));
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) img[y * W + x] = paint(x, y);
        D3D11_TEXTURE2D_DESC d{};
        d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
        d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA ic{ img.data(), W * 4, 0 }, id{ d24.data(), W * 4, 0 };
        dev->CreateTexture2D(&d, &ic, &t.color);
        d.Format = DXGI_FORMAT_R24G8_TYPELESS; d.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        dev->CreateTexture2D(&d, &id, &t.depth);
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        dev->CreateTexture2D(&d, nullptr, &t.readback);
        return t;
    };

    // flick sideways while aiming 45 degrees up or down: the yaw has to turn around the world's up axis, so the horizon has to
    // stay where it is, as a level line. returns how far (px) the horizon moved at the left and right quarter of the screen.
    struct HorizonShift { float left, right; };
    auto horizonAfterFlick = [&](float cameraPitchDeg, float pitchGivenToWarpDeg, float yawDeg) {
        const uint32_t W = 1280, H = 1080;
        const float p11 = 0.702332f, horizon = 0.5f * H * (1.0f + tanf(cameraPitchDeg * 0.0174532925f) * p11);
        TestScene t = makeScene(W, H, 0.001f, [&](uint32_t, uint32_t y) { return fabsf((float)y + 0.5f - horizon) < 4.0f ? 0xFF0000FFu : 0xFF000000u; });
        WarpRequest req{};
        req.srcColorRT = t.color.Get(); req.srcDepth = t.depth.Get();
        req.yawRightDeg = yawDeg; req.cameraPitchUpRad = pitchGivenToWarpDeg * 0.0174532925f;
        req.customP00 = 0.592593f; req.customP11 = p11; req.zNear = 7.0f;
        const bool ok = lw.warpPreHud(ctx.Get(), req);
        ctx->CopyResource(t.readback.Get(), t.color.Get());
        D3D11_MAPPED_SUBRESOURCE map{};
        ctx->Map(t.readback.Get(), 0, D3D11_MAP_READ, 0, &map);
        auto shiftAt = [&](uint32_t x) {
            double sum = 0.0, weighted = 0.0;
            for (uint32_t y = 0; y < H; ++y) {
                const double r = ((const uint32_t*)((const uint8_t*)map.pData + y * map.RowPitch))[x] & 0xFF;
                sum += r; weighted += r * (y + 0.5);
            }
            return (ok && sum > 0.0) ? (float)(weighted / sum - horizon) : 9999.0f;
        };
        const HorizonShift s{ shiftAt(W / 4), shiftAt(W * 3 / 4) };
        ctx->Unmap(t.readback.Get(), 0);
        return s;
    };
    auto testWorldUpYaw = [&]() {
        for (float pitch : { 45.0f, -45.0f }) {
            const HorizonShift good = horizonAfterFlick(pitch, pitch, 5.0f);
            char msg[200];
            snprintf(msg, sizeof(msg), "camera pitch %+.0f deg, yaw +5 deg: horizon stays level (moved %+.2f px left, %+.2f px right)", pitch, good.left, good.right);
            EXPECT(fabsf(good.left) < 1.0f && fabsf(good.right) < 1.0f, msg);
            const HorizonShift none = horizonAfterFlick(pitch, 0.0f, 5.0f), flipped = horizonAfterFlick(pitch, -pitch, 5.0f);
            snprintf(msg, sizeof(msg), "control at %+.0f deg: missing pitch tilts the horizon by %.0f px, inverted sign by %.0f px", pitch,
                     fabsf(none.left - none.right), fabsf(flipped.left - flipped.right));
            EXPECT(fabsf(none.left - none.right) > 20.0f && fabsf(flipped.left - flipped.right) > 20.0f, msg);
        }
    };

    // the camera circles around a pivot at the hero: what stands there keeps its place on the screen while the world turns behind it
    auto testOrbitOnGpu = [&]() {
        const uint32_t W = 1280, H = 1080;
        const float back = 107.5f, right = 43.3f, p00 = 0.592593f;
        const int heroX = (int)(0.5f * W * (1.0f - right / back * p00));
        for (bool orbit : { true, false }) {
            TestScene t = makeScene(W, H, 7.0f / 700.0f, [&](uint32_t x, uint32_t y) {
                if (abs((int)x - heroX) < 25 && abs((int)y - 540) < 25) return 0xFF00FF00u;
                return abs((int)x - 800) < 4 ? 0xFF0000FFu : 0xFF000000u;
            });
            std::vector<uint32_t> d24(W * H, (uint32_t)(7.0f / 700.0f * 16777215.0f));
            for (int y = 540 - 24; y < 540 + 25; ++y) for (int x = heroX - 24; x < heroX + 25; ++x) d24[y * W + x] = (uint32_t)(7.0f / back * 16777215.0f);
            ctx->UpdateSubresource(t.depth.Get(), 0, nullptr, d24.data(), W * 4, 0);
            WarpRequest req{};
            req.srcColorRT = t.color.Get(); req.srcDepth = t.depth.Get(); req.yawRightDeg = 3.0f;
            req.customP00 = p00; req.customP11 = 0.702332f; req.zNear = 7.0f;
            if (orbit) { req.orbitBack = back; req.orbitRight = right; }
            const bool ok = lw.warpPreHud(ctx.Get(), req);
            ctx->CopyResource(t.readback.Get(), t.color.Get());
            D3D11_MAPPED_SUBRESOURCE map{};
            ctx->Map(t.readback.Get(), 0, D3D11_MAP_READ, 0, &map);
            auto centre = [&](int shift, uint32_t y) {
                double sum = 0.0, weighted = 0.0;
                for (uint32_t x = 0; x < W; ++x) { const double v = (((const uint32_t*)((const uint8_t*)map.pData + y * map.RowPitch))[x] >> shift) & 0xFF; sum += v; weighted += v * (x + 0.5); }
                return sum > 0.0 ? weighted / sum : -9999.0;
            };
            const double hero = centre(8, 540) - (heroX + 0.5), wall = centre(0, 300) - 800.5;
            ctx->Unmap(t.readback.Get(), 0);
            char msg[200];
            // the wall at 700 units: turned around the pivot, seen from the camera's new place
            const double vx = 160.5 / 640.0 / p00 * 700.0 + right, vz = 700.0 - back, s = sin(3.0 * 0.017453292519943), c = cos(3.0 * 0.017453292519943);
            const double expected = ((vx * c - vz * s - right) / (vx * s + vz * c + back) * p00 * 640.0) - 160.5;
            if (orbit) {
                snprintf(msg, sizeof(msg), "yaw 3 deg with orbit: the hero stays (%.2f px), the wall moves %.1f px (%.1f expected)", hero, wall, expected);
                EXPECT(ok && fabs(hero) < 1.0 && fabs(wall - expected) < 1.0, msg);
            } else {
                snprintf(msg, sizeof(msg), "control without orbit: the hero is dragged along (%.1f px)", hero);
                EXPECT(ok && hero < -15.0, msg);
            }
        }
    };

    // turning around the hero uncovers background beside them. it has to look like background, not like a second copy of the hero, and
    // the outline the game draws around the hero on pixels that still have the background's depth has to stay on the hero.
    auto testEdgesAroundTheHero = [&]() {
        const uint32_t W = 1280, H = 1080;
        const float back = 107.5f, p00 = 0.592593f;
        const int heroY = 540, half = 24;
        struct Turn { float yaw, pitch; const char* place = "around the hero"; int heroX = 487; };
        for (const Turn turn : { Turn{ 1.0f, 0.0f }, Turn{ -1.0f, 0.0f }, Turn{ 3.0f, 0.0f }, Turn{ -3.0f, 0.0f }, Turn{ 0.0f, 2.0f }, Turn{ 0.0f, -2.0f }, Turn{ -2.0f, 1.0f },
                                 Turn{ 2.0f, 0.0f, "around a hero at the border", 12 }, Turn{ -2.0f, 0.0f, "around a hero at the border", 12 }, Turn{ 6.0f, -5.0f, "(more than one frame ever turns)" } }) {
            const int heroX = turn.heroX;
            const float right = back / p00 * (1.0f - (heroX + 0.5f) / (0.5f * W)); // puts the pivot there on the screen
            auto ring = [&](int x, int y) { return std::max(abs(x - heroX), abs(y - heroY)); }; // up to half: hero, the next two pixels: outline
            TestScene t = makeScene(W, H, 7.0f / 700.0f, [&](uint32_t x, uint32_t y) {
                const int r = ring((int)x, (int)y);
                return r <= half ? 0xFF00FF00u : r <= half + 2 ? 0xFFFFFFFFu : 0xFFFF0000u; // green hero, white outline, blue wall
            });
            std::vector<uint32_t> d24(W * H, (uint32_t)(7.0f / 700.0f * 16777215.0f));
            for (int y = heroY - half; y <= heroY + half; ++y) for (int x = heroX - half; x <= heroX + half; ++x) d24[y * W + x] = (uint32_t)(7.0f / back * 16777215.0f);
            ctx->UpdateSubresource(t.depth.Get(), 0, nullptr, d24.data(), W * 4, 0);
            WarpRequest req{};
            req.srcColorRT = t.color.Get(); req.srcDepth = t.depth.Get(); req.yawRightDeg = turn.yaw; req.pitchUpDeg = turn.pitch;
            req.customP00 = p00; req.customP11 = 0.702332f; req.zNear = 7.0f; req.orbitBack = back; req.orbitRight = right;
            const bool ok = lw.warpPreHud(ctx.Get(), req);
            ctx->CopyResource(t.readback.Get(), t.color.Get());
            D3D11_MAPPED_SUBRESOURCE map{};
            ctx->Map(t.readback.Get(), 0, D3D11_MAP_READ, 0, &map);
            size_t copies = 0, holes = 0;
            int outline[4]{}; // brightest red (only the outline has any) found on the left, right, upper and lower edge
            for (int y = 0; y < (int)H; ++y) for (int x = 0; x < (int)W; ++x) {
                const uint32_t c = ((const uint32_t*)((const uint8_t*)map.pData + y * map.RowPitch))[x];
                const int r = ring(x, y), red = c & 0xFF, green = (c >> 8) & 0xFF;
                if (r > half + 4 && green > 40) ++copies; // of the hero or of the outline
                if (r < half - 2 && (green < 215 || red > 40)) ++holes;
                if (abs(r - half - 1) <= 2 && y == heroY) outline[x > heroX] = std::max(outline[x > heroX], red);
                if (heroX < half) outline[0] = 255; // out of view
                if (abs(r - half - 1) <= 2 && x == heroX) outline[2 + (y > heroY)] = std::max(outline[2 + (y > heroY)], red);
            }
            ctx->Unmap(t.readback.Get(), 0);
            char msg[240];
            snprintf(msg, sizeof(msg), "yaw %+.0f, pitch %+.0f deg %s: no second copy beside them (%zu px), nothing of them missing (%zu px)", turn.yaw, turn.pitch, turn.place, copies, holes);
            const bool extreme = fabsf(turn.pitch) > 4.0f; // here the search is cut short: a few pixels stay wrong, but nothing may break
            EXPECT(ok && copies <= (extreme ? 150u : 0u) && holes == 0, msg);
            if (extreme) continue;
            snprintf(msg, sizeof(msg), "yaw %+.0f, pitch %+.0f deg %s: the outline stays on them (left %d, right %d, top %d, bottom %d of 255)", turn.yaw, turn.pitch, turn.place, outline[0], outline[1], outline[2], outline[3]);
            EXPECT(*std::min_element(outline, outline + 4) > 150, msg);
        }
    };

    // deadlock's colour target and depth buffer can be read by shaders, so the dll gets them as they are. anything else is copied first.
    auto testInputsAndMask = [&]() {
        const uint32_t W = 1280, H = 1080;
        auto refCount = [](IUnknown* p) { p->AddRef(); return p->Release(); };
        auto pixels = [&](TestScene& t, ID3D11Texture2D* from) {
            std::vector<uint32_t> out((size_t)W * H);
            ctx->CopyResource(t.readback.Get(), from);
            D3D11_MAPPED_SUBRESOURCE map{};
            if (FAILED(ctx->Map(t.readback.Get(), 0, D3D11_MAP_READ, 0, &map))) return std::vector<uint32_t>();
            for (uint32_t y = 0; y < H; ++y) memcpy(&out[(size_t)y * W], (const uint8_t*)map.pData + (size_t)y * map.RowPitch, W * 4);
            ctx->Unmap(t.readback.Get(), 0);
            return out;
        };
        auto recreated = [&](ID3D11Texture2D* tex, UINT flags, DXGI_FORMAT format) {
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            d.BindFlags = flags;
            d.Format = format;
            ComPtr<ID3D11Texture2D> out;
            dev->CreateTexture2D(&d, nullptr, &out);
            ctx->CopyResource(out.Get(), tex);
            return out;
        };
        enum { Direct, Copied, Srgb, Masked, MaskedThenDirect, Variants };
        std::vector<uint32_t> image[Variants], source;
        bool ok = true, copiedAsExpected = true, released = true;
        for (int v = 0; v < Variants; ++v) {
            TestScene t = makeScene(W, H, 0.07f, [](uint32_t x, uint32_t y) { return 0xFF000000u | ((x * 7) & 0xFF) | (((y * 5) & 0xFF) << 8) | (((x ^ y) & 0xFF) << 16); });
            source = pixels(t, t.color.Get());
            ComPtr<ID3D11Texture2D> color = t.color, depth = t.depth;
            if (v == Copied) {
                color = recreated(t.color.Get(), D3D11_BIND_RENDER_TARGET, DXGI_FORMAT_R8G8B8A8_TYPELESS);
                depth = recreated(t.depth.Get(), D3D11_BIND_DEPTH_STENCIL, DXGI_FORMAT_R24G8_TYPELESS);
            }
            if (v == Srgb) color = recreated(t.color.Get(), D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
            const ULONG colorRefs = refCount(color.Get()), depthRefs = refCount(depth.Get());
            WarpRequest req{};
            req.srcColorRT = color.Get(); req.srcDepth = depth.Get(); req.yawRightDeg = 2.0f;
            req.customP00 = 0.592593f; req.customP11 = 0.702332f; req.zNear = 7.0f;
            req.nearMaskEnabled = v == Masked; // everything is nearer than the mask's threshold: nothing may move
            ok &= lw.warpPreHud(ctx.Get(), req);
            copiedAsExpected &= lw.telemetry().inputsCopied == (v == Copied || v == Srgb);
            image[v] = pixels(t, color.Get());
            lw.releaseSwapchainResources(); // what happens before deadlock frees its textures
            ctx->ClearState();
            ctx->Flush();
            released &= refCount(color.Get()) == colorRefs && refCount(depth.Get()) == depthRefs;
            if (v == Masked) { // switch the mask off again without recreating anything
                req.nearMaskEnabled = true;
                ok &= lw.warpPreHud(ctx.Get(), req);
            }
        }
        EXPECT(ok && copiedAsExpected, "colour and depth are only copied when shaders cannot read them or would convert their values");
        EXPECT(!image[Direct].empty() && image[Direct] == image[Copied] && image[Direct] == image[Srgb] && image[Direct] != source, "all ways give exactly the same warped picture");
        EXPECT(image[Masked] == source, "with the near mask on, a scene that is all foreground stays bit-exact");
        EXPECT(image[MaskedThenDirect] == image[Direct], "switching the near mask off brings the full warp back");
        EXPECT(released, "no reference to the game's textures is left once the resolution changes");
    };

    // the warp runs between two of deadlock's draw calls, after the game has bound everything for the second one
    auto testPipelineStateSurvivesWarp = [&]() {
        auto compile = [](const char* src, const char* target) {
            ComPtr<ID3DBlob> blob, err;
            D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, "main", target, 0, 0, &blob, &err);
            return blob;
        };
        ComPtr<ID3DBlob> vsb = compile("float4 main(float4 p : POSITION) : SV_Position { return p; }", "vs_5_0");
        ComPtr<ID3DBlob> psb = compile("float4 main() : SV_Target { return 1; }", "ps_5_0");
        ComPtr<ID3DBlob> gsb = compile("struct V { float4 p : SV_Position; }; [maxvertexcount(3)] void main(triangle V i[3], inout TriangleStream<V> o) { for (int k = 0; k < 3; ++k) o.Append(i[k]); }", "gs_5_0");
        ComPtr<ID3DBlob> csb = compile("[numthreads(1,1,1)] void main() {}", "cs_5_0");
        ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps; ComPtr<ID3D11GeometryShader> gs; ComPtr<ID3D11ComputeShader> cs;
        dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
        dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
        dev->CreateGeometryShader(gsb->GetBufferPointer(), gsb->GetBufferSize(), nullptr, &gs);
        dev->CreateComputeShader(csb->GetBufferPointer(), csb->GetBufferSize(), nullptr, &cs);
        D3D11_INPUT_ELEMENT_DESC el{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
        ComPtr<ID3D11InputLayout> il; dev->CreateInputLayout(&el, 1, vsb->GetBufferPointer(), vsb->GetBufferSize(), &il);

        TestScene t = makeScene(1280, 1080, 0.01f, [](uint32_t x, uint32_t) { return 0xFF000000u | (x & 0xFF); });
        D3D11_RENDER_TARGET_VIEW_DESC rd{}; rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        D3D11_DEPTH_STENCIL_VIEW_DESC dd{}; dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11RenderTargetView> rtv; dev->CreateRenderTargetView(t.color.Get(), &rd, &rtv);
        ComPtr<ID3D11DepthStencilView> dsv; dev->CreateDepthStencilView(t.depth.Get(), &dd, &dsv);
        TestScene atlas = makeScene(256, 256, 0.0f, [](uint32_t, uint32_t) { return 0xFFFFFFFFu; });
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{}; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
        ComPtr<ID3D11ShaderResourceView> srv; dev->CreateShaderResourceView(atlas.color.Get(), &sd, &srv);
        D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 256; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ComPtr<ID3D11Buffer> cb, vb, ib; dev->CreateBuffer(&bd, nullptr, &cb);
        bd.BindFlags = D3D11_BIND_VERTEX_BUFFER; dev->CreateBuffer(&bd, nullptr, &vb);
        bd.BindFlags = D3D11_BIND_INDEX_BUFFER; dev->CreateBuffer(&bd, nullptr, &ib);
        D3D11_SAMPLER_DESC smd{}; smd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT; smd.AddressU = smd.AddressV = smd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        smd.ComparisonFunc = D3D11_COMPARISON_NEVER; smd.MaxLOD = 5.0f;
        ComPtr<ID3D11SamplerState> smp; dev->CreateSamplerState(&smd, &smp);
        D3D11_BLEND_DESC bld{}; bld.RenderTarget[0].RenderTargetWriteMask = 7;
        ComPtr<ID3D11BlendState> bs; dev->CreateBlendState(&bld, &bs);
        D3D11_DEPTH_STENCIL_DESC dsd{}; dsd.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL; dsd.DepthEnable = TRUE;
        ComPtr<ID3D11DepthStencilState> dss; dev->CreateDepthStencilState(&dsd, &dss);
        D3D11_RASTERIZER_DESC rsd{}; rsd.FillMode = D3D11_FILL_SOLID; rsd.CullMode = D3D11_CULL_NONE; rsd.ScissorEnable = TRUE;
        ComPtr<ID3D11RasterizerState> rs; dev->CreateRasterizerState(&rsd, &rs);

        std::vector<ID3D11ShaderResourceView*> srvs(16, srv.Get()); std::vector<ID3D11Buffer*> cbs(14, cb.Get()), vbs(16, vb.Get());
        std::vector<ID3D11SamplerState*> smps(16, smp.Get()); std::vector<UINT> strides(16, 16), offsets(16, 32);
        const float factor[4] = { 0.1f, 0.2f, 0.3f, 0.4f };
        const D3D11_VIEWPORT vp{ 0, 0, 1280, 1080, 0, 1 }; const D3D11_RECT rc{ 0, 0, 1270, 1070 };
        ID3D11RenderTargetView* rt = rtv.Get();
        ctx->OMSetRenderTargets(1, &rt, dsv.Get());
        ctx->OMSetBlendState(bs.Get(), factor, 0xF0F0F0F0u); ctx->OMSetDepthStencilState(dss.Get(), 77);
        ctx->RSSetState(rs.Get()); ctx->RSSetViewports(1, &vp); ctx->RSSetScissorRects(1, &rc);
        ctx->IASetInputLayout(il.Get()); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->IASetVertexBuffers(0, 16, vbs.data(), strides.data(), offsets.data()); ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 64);
        ctx->VSSetShader(vs.Get(), nullptr, 0); ctx->PSSetShader(ps.Get(), nullptr, 0); ctx->GSSetShader(gs.Get(), nullptr, 0); ctx->CSSetShader(cs.Get(), nullptr, 0);
        ctx->VSSetShaderResources(0, 16, srvs.data()); ctx->PSSetShaderResources(0, 16, srvs.data()); ctx->GSSetShaderResources(0, 16, srvs.data()); ctx->CSSetShaderResources(0, 16, srvs.data());
        ctx->VSSetConstantBuffers(0, 14, cbs.data()); ctx->PSSetConstantBuffers(0, 14, cbs.data()); ctx->GSSetConstantBuffers(0, 14, cbs.data()); ctx->CSSetConstantBuffers(0, 14, cbs.data());
        ctx->VSSetSamplers(0, 16, smps.data()); ctx->PSSetSamplers(0, 16, smps.data()); ctx->GSSetSamplers(0, 16, smps.data()); ctx->CSSetSamplers(0, 16, smps.data());

        const std::vector<uint64_t> before = snapshotPipeline(ctx.Get());
        for (bool mask : { false, true }) {
            WarpRequest req{};
            req.srcColorRT = t.color.Get(); req.srcDepth = t.depth.Get(); req.yawRightDeg = 1.0f;
            req.customP00 = 0.592593f; req.customP11 = 0.702332f; req.nearMaskEnabled = mask;
            req.orbitBack = 107.5f; req.orbitRight = 43.3f; // without the mask, the passes for the edges around the hero run as well
            const bool ok = lw.warpPreHud(ctx.Get(), req);
            const std::vector<uint64_t> after = snapshotPipeline(ctx.Get());
            size_t changed = 0, first = 0;
            for (size_t i = 0; i < before.size(); ++i) if (before[i] != after[i] && changed++ == 0) first = i;
            char msg[200];
            snprintf(msg, sizeof(msg), "warp inside a draw call%s leaves all %zu pipeline bindings as the game set them (%zu changed, first #%zu)",
                     mask ? " with near mask" : " around the hero", before.size(), changed, first);
            EXPECT(ok && changed == 0, msg);
        }
        ctx->ClearState();
    };

    // msaa safety rejection test
    {
        D3D11_TEXTURE2D_DESC md{};
        md.Width = 1280; md.Height = 1080; md.MipLevels = 1; md.ArraySize = 1;
        md.Format = DXGI_FORMAT_R8G8B8A8_UNORM; md.SampleDesc.Count = 4;
        md.Usage = D3D11_USAGE_DEFAULT; md.BindFlags = D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> msColor, msDepth;
        dev->CreateTexture2D(&md, nullptr, &msColor);
        md.Format = DXGI_FORMAT_R24G8_TYPELESS; md.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        dev->CreateTexture2D(&md, nullptr, &msDepth);
        WarpRequest mreq{};
        mreq.srcColorRT = msColor.Get(); mreq.srcDepth = msDepth.Get();
        mreq.yawRightDeg = 3.0f;
        EXPECT(!lw.warpPreHud(ctx.Get(), mreq), "warpPreHud safely rejects MSAA textures without D3D11 CopyResource error");
    }

    runResTest(1280, 1080, false);
    runResTest(1280, 1080, true);
    runPitchTest(+5.0f);
    runPitchTest(-5.0f);
    testWorldUpYaw();
    testOrbitOnGpu();
    testEdgesAroundTheHero();
    testInputsAndMask();
    testPipelineStateSurvivesWarp();
    // test dynamic resolution change (resizebuffers / alt-tab)
    lw.releaseSwapchainResources();
    runResTest(1920, 1080, false);
    lw.releaseSwapchainResources();
    runResTest(1280, 1080, false);

    lw.shutdown();
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "launcher") == 0) return runAsLauncher(argc - 1, argv + 1);
    if (argc > 1 && strcmp(argv[1], "game") == 0) { Sleep(30000); return 0; } // the fake deadlock of testVacWarning
    // "cpu" or "gpu" runs one half only, so both halves can run at the same time; no argument runs everything
    const bool cpu = argc < 2 || strcmp(argv[1], "gpu") != 0, gpu = argc < 2 || strcmp(argv[1], "cpu") != 0;
    if (cpu) {
        testConfigParsers();
        testAutoDetection();
        testFindDeadlock();
        testRawInputTracker();
        testLatencyMarkerBaseline();
        testCameraConstantBuffer();
        testCameraOrbit();
        testMouseGain();
        testHipFovTracking();
        testPreHudHandoff();
        testSubmitPacing();
        testSceneProgress();
        testLateMouseRead();
        testSimulationGate();
        testWarpMatrixMath();
        testOrbitMatrices();
        testLaunchOptions();
        testVacWarning();
        testOverlay();
        testContextHooks(D3D_DRIVER_TYPE_WARP, false);
        testContextHooks(D3D_DRIVER_TYPE_WARP, true);
    }
    if (gpu) {
        testContextHooks(D3D_DRIVER_TYPE_HARDWARE, false);
        testContextHooks(D3D_DRIVER_TYPE_HARDWARE, true);
        testRealGpuLatewarpDX11();
    }
    printf("\nSUMMARY: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
