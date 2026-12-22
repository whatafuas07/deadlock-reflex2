#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <cstdint>

struct ModConfig;
class ContextFunctions;
class UiOverlay;

// scriptable live-verification harness for in-game testing.
//
// completely inert unless the reflex2_verify_dir environment variable is set before deadlock starts: no extra
// hooks, no files and no per-frame work beyond a single bool test, so players run exactly the binary that was tested.
//
// driver protocol: write one command per line to <dir>\cmd.tmp, rename it to <dir>\cmd.txt, then wait until
// <dir>\done.txt appears. commands run in order on the render thread:
//   wait n              let n frames pass
//   enabled 0|1         master toggle              yaw d / pitch d   constant calibration warp in degrees
//   nearmask 0|1        foreground mask            menu 0|1          close / open the f8 panel
//   hudonly 0|1         replace the 3d scene by black at the pre-hud handoff (shows what is drawn after it)
//   capture name        save the final backbuffer (after our overlay) as name.bmp
//   prehud name         dump raw colour + depth at the handoff, plus the warped result
//   trace name          write every render-target change, clear, copy and draw count of one frame
//   timeline n name     write markers, raw input, camera cb, handoff and present events of n frames as csv
//   latency n name      write nvidia's own timestamps (nvapi_d3d_getlatency, microseconds) of about n frames as csv
//   orbit 0|1           follow the camera's circle around the hero
//   lateread 0|1        wait for the gpu before the mouse is read, when the graphics card is the limit
//   holdsim 0|1         start the next frame only when that wait is almost over
//   gpuload n           make the graphics card the limit: n rounds of extra work per pixel at the end of the scene (2500 = 6 ms on
//                       an rtx 3070 laptop gpu at 1280x1080)
//   cbdump name         write the 160 floats of the slot=1 camera constant buffer
//   note text           add a line to the mod log
namespace verify {

enum class Ev : uint32_t {
    Marker = 0,     // sub = nvapi marker type, id = marker frameid
    RawInput = 100, // x/y = cumulative counts after this buffer
    GBuffer = 101,  // id = render frame index
    CameraCb = 102, // id = render frame the cb belongs to, a..d = pitch, yaw, roll, p00
    Handoff = 103,  // id = render frame index, sub = bound depth is the scene depth, x/y = live counts, a/b = delta used,
                    // c = age ms, d = zoom scale
    Present = 104,  // id = render frame index
    CameraPos = 105,// id = render frame the cb belongs to, a..c = camera position
    Orbit = 106,    // id = render frame index, a/b = orbit offset (back, right) given to the warp, c = aiming down sights
    Gain = 107,     // id = render frame index, a/b = real / promised turn per mouse count (yaw, pitch), c/d = measured yet
    Sleep = 108,    // id = marker frameid of the last simulated frame, a = ms slept by reflex, b = ms held back by the mod
    Wait = 109,     // id = render frame index, a = ms waited for the gpu at the handoff, b = the longest wait planned
    Submit = 110    // id = render frame index, sub = gpu already done with the scene before it, first early submit of the frame
};

enum class DrawKind { Indexed, NonIndexed, IndexedInstanced, Instanced, Indirect };

bool init();
bool enabled();

// installs trace-only context hooks. must run before mh_enablehook. no-op unless enabled().
void attach(ID3D11Device* device, ID3D11DeviceContext* immediateContext, const ContextFunctions& functions);

bool timelineActive();
void timeline(Ev kind, uint32_t sub, uint64_t id, int64_t x, int64_t y,
              double a = 0.0, double b = 0.0, double c = 0.0, double d = 0.0);

bool traceActive();
void traceOMSetRT(UINT numViews, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv);
void traceClearDSV(ID3D11DepthStencilView* dsv, UINT flags, float depth);
void traceDraw(ID3D11DeviceContext* ctx, DrawKind kind);
void traceCopy(const char* call, ID3D11Resource* dst, ID3D11Resource* src);
void traceNote(const char* fmt, ...);

bool hudOnly();
void addGpuLoad(ID3D11DeviceContext* ctx, ID3D11Texture2D* color);
void onHandoffBeforeWarp(ID3D11DeviceContext* ctx, ID3D11Texture2D* color, ID3D11Texture2D* depth);
void onHandoffAfterWarp(ID3D11DeviceContext* ctx, ID3D11Texture2D* color);
void onCameraCb(const float* f, int count);

void onPresentBegin(ModConfig& cfg, UiOverlay& ui);
void onPresentEnd(IDXGISwapChain* sc);

// set while the mod itself issues d3d11 calls, so traces only contain deadlock's own work.
struct ModCodeScope {
    ModCodeScope();
    ~ModCodeScope();
    ModCodeScope(const ModCodeScope&) = delete;
    ModCodeScope& operator=(const ModCodeScope&) = delete;
private:
    bool prev_;
};

} // namespace verify
