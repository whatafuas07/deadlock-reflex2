#include "d3d11_hooks.h"
#include "camera_orbit.h"
#include "camera_probe.h"
#include "config.h"
#include "context_hooks.h"
#include "late_mouse_read.h"
#include "latewarp_dx11.h"
#include "mouse_gain.h"
#include "prehud_handoff.h"
#include "raw_input.h"
#include "scene_progress.h"
#include "simulation_gate.h"
#include "ui_overlay.h"
#include "verify_harness.h"

#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <MinHook.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace {

constexpr float kRadToDeg = 57.2957795131f;

// global module state
HMODULE g_selfMod = nullptr;
std::wstring g_modDir;
std::wstring g_iniPath;
FILE* g_logFile = nullptr;
std::mutex g_logMtx;

ModConfig g_cfg;
RawInputTracker g_rawInput;
LatewarpDX11 g_latewarp;
UiOverlay g_ui;

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_immCtx = nullptr;
HWND g_gameHwnd = nullptr;
WNDPROC g_origWndProc = nullptr;
uint32_t g_swapW = 0;
uint32_t g_swapH = 0;
bool g_exclusiveFS = false;

// per-frame dx11 render pipeline state (render thread)
PreHudHandoff g_handoff;
SubmitPacer g_submitPacer;
LateMouseRead g_lateMouseRead;
SimulationGate g_simulationGate;
bool g_inGbufPass = false;
bool g_gbufSeenThisFrame = false;
bool g_probedCamThisFrame = false;
bool g_hudHandoffEverSeen = false;
uint64_t g_frameIndex = 0;

// reads deadlock's 640-byte g-buffer camera cb (slot=1) back through 4 staging buffers, so the gpu is never waited for
struct CameraProbeRing {
    static constexpr int kSlots = 4;
    ComPtr<ID3D11Buffer> stg[kSlots];
    UINT stgBytes[kSlots]{};
    bool pending[kSlots]{};
    uint64_t stgFrame[kSlots]{};
    CameraInput stgInput[kSlots]{};
    int  writeIdx = 0;

    CameraSample cam;
    bool valid = false;

    void reset() {
        for (int i = 0; i < kSlots; ++i) {
            stg[i].Reset();
            stgBytes[i] = 0;
            pending[i] = false;
        }
        writeIdx = 0;
        valid = false;
    }

    // reads the copies the gpu has finished, oldest first, so that `cam` ends up as fresh as possible without ever waiting.
    // onsample(cam, mouse input in it) is called for each of them.
    template <class OnSample>
    void poll(ID3D11DeviceContext* ctx, OnSample&& onSample) {
        for (int age = 0; age < kSlots; ++age) {
            const int i = (writeIdx + age) % kSlots;
            if (!pending[i]) continue;
            D3D11_MAPPED_SUBRESOURCE map{};
            if (FAILED(ctx->Map(stg[i].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map))) return; // newer ones are not done either
            const float* cb = static_cast<const float*>(map.pData);
            const int count = (int)(stgBytes[i] / sizeof(float));
            verify::onCameraCb(cb, count);
            if (count == 160) {
                verify::timeline(verify::Ev::CameraCb, 0, stgFrame[i], 0, 0, cb[100], cb[101], cb[102], cb[48]);
                verify::timeline(verify::Ev::CameraPos, 0, stgFrame[i], 0, 0, cb[104], cb[105], cb[106]);
            }
            const bool isCamera = extractCameraSample(cb, count, cam);
            ctx->Unmap(stg[i].Get(), 0);
            pending[i] = false;
            if (!isCamera) continue;
            valid = true;
            onSample(cam, stgInput[i]);
        }
    }

    // copies the camera cb bound for the g-buffer pass (slot 1, 640 bytes; any plausible slot after a game update).
    void capture(ID3D11Device* dev, ID3D11DeviceContext* ctx, uint64_t frameIndex, const CameraInput& input) {
        if (pending[writeIdx]) return; // the gpu is more than kslots frames behind: skip this frame instead of waiting
        ID3D11Buffer* cbs[4]{};
        ctx->VSGetConstantBuffers(0, 4, cbs);
        ID3D11Buffer* chosen = nullptr;
        D3D11_BUFFER_DESC chosenDesc{};

        // prefer slot 1 if size == 640 (deadlock's exact camera cb)
        if (cbs[1]) {
            D3D11_BUFFER_DESC bd{};
            cbs[1]->GetDesc(&bd);
            if (bd.ByteWidth == 640) {
                chosen = cbs[1];
                chosenDesc = bd;
            }
        }
        if (!chosen) {
            for (int s = 0; s < 4; ++s) {
                if (!cbs[s]) continue;
                D3D11_BUFFER_DESC bd{};
                cbs[s]->GetDesc(&bd);
                if (bd.ByteWidth >= 256 && bd.ByteWidth <= 4096) {
                    chosen = cbs[s];
                    chosenDesc = bd;
                    if (s == 1) break;
                }
            }
        }

        if (chosen) {
            if (!stg[writeIdx] || stgBytes[writeIdx] != chosenDesc.ByteWidth) {
                stg[writeIdx].Reset();
                D3D11_BUFFER_DESC sd = chosenDesc;
                sd.Usage = D3D11_USAGE_STAGING;
                sd.BindFlags = 0;
                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                sd.MiscFlags = 0;
                if (SUCCEEDED(dev->CreateBuffer(&sd, nullptr, &stg[writeIdx]))) {
                    stgBytes[writeIdx] = chosenDesc.ByteWidth;
                }
            }
            if (stg[writeIdx]) {
                ctx->CopyResource(stg[writeIdx].Get(), chosen);
                pending[writeIdx] = true;
                stgFrame[writeIdx] = frameIndex;
                stgInput[writeIdx] = input;
                writeIdx = (writeIdx + 1) % kSlots;
            }
        }

        for (int s = 0; s < 4; ++s) {
            if (cbs[s]) cbs[s]->Release();
        }
    }
};

SceneProgress g_sceneProgress;
double g_presentCalledMs = 0.0; // 0 = the render thread has started on the next frame
std::atomic<DWORD> g_renderThread{0};
CameraProbeRing g_camProbe;
HipFovTracker g_hipFov;
CameraOrbit g_orbit[2]; // hipfire, aiming down sights: heroes hold the camera at a different distance in each
struct { MouseGain yaw, pitch; } g_gain[2]; // and deadlock has a sensitivity for each
ContextFunctions g_ctxFunctions;

// aspect ratio deadlock derives its horizontal fov from: r_aspectratio of the installed game config, else the window
float gameAspectRatio() {
    if (g_cfg.foundGameInfoAspect) return g_cfg.detectedAspectRatio;
    return (g_swapH > 0) ? (float)g_swapW / (float)g_swapH : 16.0f / 9.0f;
}

float currentZoomScale() {
    if (!g_cfg.autoZoomScale || !g_camProbe.valid) return 1.0f;
    return zoomSensitivityScale(g_camProbe.cam.p00, g_hipFov.hipP00(), gameAspectRatio(), g_cfg.effectiveZoomSensRatio());
}

bool isAiming(const CameraSample& cam) { return g_hipFov.hipP00() > 0.0f && cam.p00 > 1.1f * g_hipFov.hipP00(); }

// where the camera hangs relative to the point it turns around; zero (turning on the spot) while its position is unknown
CameraOrbit::Offset currentOrbit() {
    const CameraSample& cam = g_camProbe.cam;
    if (!g_cfg.orbitEnabled || !g_camProbe.valid || !cam.hasPose) return { 0.0f, 0.0f };
    return g_orbit[isAiming(cam)].offset();
}

// degrees the camera turns to the right and up per mouse count
struct TurnPerCount {
    double yaw, pitch;
};

// as deadlock's settings files promise
TurnPerCount promisedTurn() {
    const double perCount = g_cfg.deadlockSensScale * g_cfg.effectiveSensitivity() * currentZoomScale();
    return { g_cfg.mYaw * perCount, (g_cfg.effectiveInvertPitch() ? 1.0 : -1.0) * g_cfg.mPitch * g_cfg.effectiveYSensScale() * perCount };
}

bool measuresGain() { return !(g_cfg.sensOverride > 0.0001f); } // a sensitivity typed into the menu is used as it is

// as the rendered cameras show it
TurnPerCount currentTurn() {
    const TurnPerCount promised = promisedTurn();
    if (!measuresGain()) return promised;
    const auto& gain = g_gain[isAiming(g_camProbe.cam)];
    return { promised.yaw * gain.yaw.factor(), promised.pitch * gain.pitch.factor() };
}

// fps & telemetry
LARGE_INTEGER g_qpcFreq{};
LARGE_INTEGER g_tStart{};
LARGE_INTEGER g_lastPresentQpc{};
float g_smoothedFps = 0.0f;
int64_t g_lastRawDx = 0;
int64_t g_lastRawDy = 0;
double g_lastDeltaAgeMs = 0.0;
bool g_lastCamActive = false;
std::atomic<bool> g_cachedOsCursorVisible{false};

// re-entrancy guards
thread_local bool t_inCtxHook = false;
thread_local bool t_inPresent = false;
thread_local bool t_inDummyCreate = false;

// marks d3d11 work issued by the mod itself so neither our own hooks nor verification traces react to it
struct ModD3DScope {
    ModD3DScope() : prev_(t_inCtxHook) { t_inCtxHook = true; }
    ~ModD3DScope() { t_inCtxHook = prev_; }
    ModD3DScope(const ModD3DScope&) = delete;
    ModD3DScope& operator=(const ModD3DScope&) = delete;
private:
    bool prev_;
    verify::ModCodeScope traceScope_;
};

// hook trampolines
using PFN_D3D11CreateDevice = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
                                               const D3D_FEATURE_LEVEL*, UINT, UINT,
                                               ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
using PFN_Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_Present1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using PFN_ResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using PFN_GetRawInputBuffer = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);

struct NV_LATENCY_MARKER_PARAMS_V1 {
    uint32_t version;
    uint32_t pad0;
    uint64_t frameID;
    uint32_t markerType; // 0=sim_start, 1=sim_end, 2=rendersubmit_start, 3=rendersubmit_end, 4=present_start, 5=present_end, 6=input_sample
    uint8_t  rsvd[64];
};
static_assert(sizeof(NV_LATENCY_MARKER_PARAMS_V1) == 0x58, "must match the size encoded in the version Deadlock passes");
using PFN_NvAPI_QueryInterface = void*(__cdecl*)(unsigned int);
using PFN_NvAPI_SetLatencyMarker = int(__cdecl*)(IUnknown*, NV_LATENCY_MARKER_PARAMS_V1*);
using PFN_NvAPI_Sleep = int(__cdecl*)(IUnknown*);

PFN_D3D11CreateDevice oD3D11CreateDevice = nullptr;
PFN_Present oPresent = nullptr;
PFN_Present1 oPresent1 = nullptr;
PFN_ResizeBuffers oResizeBuffers = nullptr;
PFN_GetRawInputBuffer oGetRawInputBuffer = nullptr;
PFN_NvAPI_SetLatencyMarker oNvSetLatencyMarker = nullptr;
PFN_NvAPI_Sleep oNvSleep = nullptr;

double elapsedSec() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return (g_qpcFreq.QuadPart > 0) ? ((double)(now.QuadPart - g_tStart.QuadPart) / (double)g_qpcFreq.QuadPart) : 0.0;
}

HandoffTexture describe(ID3D11Resource* res) {
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    if (res) res->GetType(&dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return {};
    auto* tex = static_cast<ID3D11Texture2D*>(res);
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    return { tex, d.Width, d.Height, d.Format };
}

HandoffTexture describe(ID3D11View* view) {
    if (!view) return {};
    ComPtr<ID3D11Resource> res;
    view->GetResource(&res);
    return describe(res.Get());
}

void onRawMenuMouseThunk(LONG dx, LONG dy, USHORT buttonFlags, SHORT wheelDelta) {
    g_ui.onRawMenuMouse(dx, dy, buttonFlags, wheelDelta);
}

// looks whether the gpu has finished the scene. the more often it is called, the more exact is the time latemouseread gets
void pollSceneProgress(double nowMs) {
    if (g_sceneProgress.pending) g_sceneProgress.poll(g_immCtx, nowMs, [](double ms) { g_lateMouseRead.onSceneFinished(ms); });
}

// first sign that the render thread has a new frame to work on
void onRenderThreadResumed() {
    if (g_presentCalledMs == 0.0) return;
    const double now = elapsedSec() * 1000.0;
    pollSceneProgress(now);
    g_lateMouseRead.onFrame(now - g_presentCalledMs);
    g_presentCalledMs = 0.0;
}

int __cdecl hkNvSetLatencyMarker(IUnknown* dev, NV_LATENCY_MARKER_PARAMS_V1* p) {
    if (p) {
        if (p->markerType == kMarkerSimulationEnd) g_simulationGate.onSimulated(p->frameID);
        if (p->markerType == kMarkerRenderSubmitStart && GetCurrentThreadId() == g_renderThread.load(std::memory_order_relaxed)) {
            onRenderThreadResumed();
            g_simulationGate.beginFrame(p->frameID, elapsedSec() * 1000.0);
        }
        verify::timeline(verify::Ev::Marker, p->markerType, p->frameID, g_rawInput.liveCumX(), g_rawInput.liveCumY());
        g_rawInput.onLatencyMarker(p->markerType, p->frameID);
    }
    return oNvSetLatencyMarker(dev, p);
}

// sleeps while there is enough time left and spins for the rest, because the timer is only accurate to about half a millisecond
void pauseThread(double remainingMs) {
    static thread_local const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const LARGE_INTEGER halfMs{ .QuadPart = -5000 };
    if (remainingMs > 1.5 && timer && SetWaitableTimer(timer, &halfMs, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 10);
    else YieldProcessor();
}

// deadlock's simulation thread calls this before it reads the input for the next frame, so that reflex can hold it back
int __cdecl hkNvSleep(IUnknown* dev) {
    const double called = elapsedSec() * 1000.0;
    const int status = oNvSleep(dev);
    const double slept = elapsedSec() * 1000.0;
    const uint64_t frame = g_rawInput.simulatedFrame();
    double now = slept;
    for (double ms; (ms = g_simulationGate.remainingMs(frame, now)) > 0.0; now = elapsedSec() * 1000.0) pauseThread(ms);
    verify::timeline(verify::Ev::Sleep, 0, frame, 0, 0, slept - called, now - slept);
    return status;
}

UINT WINAPI hkGetRawInputBuffer(PRAWINPUT pData, PUINT pcbSize, UINT cbSizeHeader) {
    UINT ret = oGetRawInputBuffer(pData, pcbSize, cbSizeHeader);
    if (ret != (UINT)-1 && ret > 0 && pData) {
        const bool menuOpen = g_ui.isMenuOpen();
        const bool osCurVis = menuOpen ? RawInputTracker::isOsCursorVisible()
                                       : g_cachedOsCursorVisible.load(std::memory_order_relaxed);
        const bool suppress = g_ui.shouldSuppressGameRawMouse(osCurVis);
        g_rawInput.onGameRawInputBuffer(pData, ret, suppress, suppress ? &onRawMenuMouseThunk : nullptr);
        verify::timeline(verify::Ev::RawInput, ret, 0, g_rawInput.liveCumX(), g_rawInput.liveCumY());
    }
    return ret;
}

LRESULT CALLBACK hkWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    const bool osCursorVis = RawInputTracker::isOsCursorVisible();
    g_cachedOsCursorVisible.store(osCursorVis, std::memory_order_relaxed);
    if (g_ui.handleWndProc(msg, wp, lp, osCursorVis)) {
        return 0;
    }
    return CallWindowProcW(g_origWndProc, hwnd, msg, wp, lp);
}

// without the warp the game keeps its own rhythm, so that f9 compares with an untouched deadlock
bool readsMouseLate() { return g_cfg.enabled && g_cfg.lateMouseRead && g_lateMouseRead.active(); }

// submits the scene and gives the gpu time to catch up before the mouse is read (see latemouseread)
void waitForGpu(ID3D11DeviceContext* ctx) {
    const double handoff = elapsedSec() * 1000.0;
    g_sceneProgress.mark(g_device, ctx, handoff);
    ctx->Flush();
    const double submitted = elapsedSec() * 1000.0;
    const double until = handoff + g_lateMouseRead.waitMs();
    double now = submitted;
    for (; now < until; now = elapsedSec() * 1000.0) {
        pollSceneProgress(now);
        if (g_sceneProgress.pending == 0) break;
        pauseThread(until - now);
    }
    verify::timeline(verify::Ev::Wait, 0, g_frameIndex, 0, 0, now - submitted, until - submitted);
    g_lateMouseRead.onWaited(now - submitted);
    if (g_cfg.holdSimulation) g_simulationGate.endWait(now);
}

// warps the finished 3d scene in place, exactly between deadlock's last 3d and first hud draw call (see prehudhandoff).
// panorama then draws the complete hud natively on top of the warped image.
void warpFinishedScene(ID3D11DeviceContext* ctx) {
    ID3D11Texture2D* color = g_handoff.color();
    ID3D11Texture2D* depth = g_handoff.depth();
    g_hudHandoffEverSeen = true;

    ModD3DScope scope;
    const bool camActive = RawInputTracker::isGameplayCameraActive(g_gameHwnd) && !g_ui.isMenuOpen();
    g_lastCamActive = camActive;
    if (verify::enabled()) verify::addGpuLoad(ctx, color);
    if (camActive && g_latewarp.isReady() && readsMouseLate()) waitForGpu(ctx);
    if (verify::enabled()) {
        const RawDelta d = g_rawInput.samplePostCameraDelta();
        const bool boundDepth = g_handoff.boundDepthIsScene();
        verify::traceNote("*** PRE-HUD HANDOFF *** boundDepthIsScene=%d", boundDepth ? 1 : 0);
        verify::timeline(verify::Ev::Handoff, boundDepth ? 1u : 0u, g_frameIndex,
                         g_rawInput.liveCumX(), g_rawInput.liveCumY(), (double)d.dx, (double)d.dy, d.ageMs, currentZoomScale());
        verify::onHandoffBeforeWarp(ctx, color, depth);
    }

    const bool hasTestWarp = (fabsf(g_cfg.testYawDeg) > 0.001f || fabsf(g_cfg.testPitchDeg) > 0.001f);

    if (verify::hudOnly()) {
        const FLOAT black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        ComPtr<ID3D11RenderTargetView> rtv;
        ctx->OMGetRenderTargets(1, &rtv, nullptr);
        if (rtv) ctx->ClearRenderTargetView(rtv.Get(), black);
    } else if (g_cfg.enabled && g_latewarp.isReady() && (camActive || hasTestWarp)) {
        float yawRightDeg = 0.0f;
        float pitchUpDeg = 0.0f;

        if (hasTestWarp) {
            yawRightDeg = g_cfg.testYawDeg;
            pitchUpDeg = g_cfg.testPitchDeg;
            g_lastRawDx = 0;
            g_lastRawDy = 0;
            g_lastDeltaAgeMs = 0.0;
        } else {
            RawDelta d = g_rawInput.samplePostCameraDelta();
            g_lastRawDx = d.dx;
            g_lastRawDy = d.dy;
            g_lastDeltaAgeMs = d.ageMs;

            const TurnPerCount turn = currentTurn();
            yawRightDeg = (float)((double)d.dx * turn.yaw * g_cfg.warpStrength);
            pitchUpDeg = (float)((double)d.dy * turn.pitch * g_cfg.warpStrength);
        }

        const float lim = g_cfg.maxWarpDeg;
        yawRightDeg = std::max(-lim, std::min(lim, yawRightDeg));
        pitchUpDeg  = std::max(-lim, std::min(lim, pitchUpDeg));

        WarpRequest req{};
        req.srcColorRT = color;
        req.srcDepth = depth;
        req.yawRightDeg = yawRightDeg;
        req.pitchUpDeg = pitchUpDeg;
        req.cameraPitchUpRad = g_camProbe.valid ? g_camProbe.cam.pitchUpRad : 0.0f;
        req.fovYDeg = g_cfg.fovYDeg;
        req.aspect = g_cfg.effectiveAspect(g_swapW, g_swapH);
        req.zNear = g_camProbe.valid ? g_camProbe.cam.zNear : 7.0f;
        if (g_cfg.useAutoProj && g_cfg.aspectOverride <= 0.1f) {
            // until the first camera has been read: the projection deadlock's settings lead to
            req.customP00 = g_camProbe.valid ? g_camProbe.cam.p00 : expectedHipP00(g_cfg.detectedHeroFovDeg, gameAspectRatio());
            req.customP11 = g_camProbe.valid ? g_camProbe.cam.p11 : req.customP00 * (float)g_swapW / (float)g_swapH;
        }
        const CameraOrbit::Offset orbit = currentOrbit();
        req.orbitBack = orbit.back;
        req.orbitRight = orbit.right;
        const auto& gain = g_gain[isAiming(g_camProbe.cam)];
        verify::timeline(verify::Ev::Orbit, 0, g_frameIndex, 0, 0, orbit.back, orbit.right, isAiming(g_camProbe.cam) ? 1.0 : 0.0);
        verify::timeline(verify::Ev::Gain, 0, g_frameIndex, 0, 0, gain.yaw.factor(), gain.pitch.factor(), gain.yaw.measured(), gain.pitch.measured());
        req.depthInverted = true;
        req.nearMaskEnabled = g_cfg.nearMaskEnabled;
        req.nearMaskDepth = g_cfg.nearMaskDepth;
        g_latewarp.warpPreHud(ctx, req);
    } else if (!camActive) {
        g_rawInput.resetBaselineToLive();
        g_lastRawDx = 0;
        g_lastRawDy = 0;
    }

    if (verify::enabled()) verify::onHandoffAfterWarp(ctx, color);
}

bool isGameCall(ID3D11DeviceContext* ctx) { return !t_inCtxHook && ctx == g_immCtx; }

void beforeDraw(ID3D11DeviceContext* ctx, verify::DrawKind kind) {
    if (!isGameCall(ctx)) return;
    pollSceneProgress(elapsedSec() * 1000.0);
    if (g_handoff.armed()) {
        ComPtr<ID3D11ShaderResourceView> ps0;
        ctx->PSGetShaderResources(0, 1, &ps0);
        if (g_handoff.onDraw(describe(ps0.Get()))) warpFinishedScene(ctx);
    }
    if (verify::traceActive()) verify::traceDraw(ctx, kind);
}

void beforeCopy(ID3D11DeviceContext* ctx, const char* call, ID3D11Resource* dst, ID3D11Resource* src) {
    if (!isGameCall(ctx)) return;
    if (g_handoff.tracking() && g_handoff.onCopy(describe(dst).id, describe(src).id)) warpFinishedScene(ctx);
    if (verify::traceActive()) verify::traceCopy(call, dst, src);
}

// called ahead of the functions of the immediate context (see contexthook)
void onDrawIndexed(ID3D11DeviceContext* ctx, UINT, UINT, INT) { beforeDraw(ctx, verify::DrawKind::Indexed); }
void onDraw(ID3D11DeviceContext* ctx, UINT, UINT) { beforeDraw(ctx, verify::DrawKind::NonIndexed); }
void onDrawInstanced(ID3D11DeviceContext* ctx, UINT, UINT, UINT, UINT) { beforeDraw(ctx, verify::DrawKind::Instanced); }

// learns from a rendered camera and the mouse input it contains
void onCameraSample(const CameraSample& cam, const CameraInput& input) {
    if (g_lastCamActive) g_hipFov.update(cam.p00, elapsedSec());
    if (!cam.hasPose || input.timeMs <= 0.0) return;
    g_orbit[isAiming(cam)].add(input.timeMs, cam.position, -cam.pitchUpRad, cam.yawRad);

    const TurnPerCount promised = promisedTurn();
    for (const bool aiming : { false, true }) {
        auto& gain = g_gain[aiming];
        if (g_lastCamActive && measuresGain() && aiming == isAiming(cam)) {
            gain.yaw.add(-(double)cam.yawRad * kRadToDeg, input.x, promised.yaw);
            gain.pitch.add((double)cam.pitchUpRad * kRadToDeg, input.y, promised.pitch);
        } else {
            gain.yaw.interrupt();
            gain.pitch.interrupt();
        }
    }
}

void onDrawIndexedInstanced(ID3D11DeviceContext* ctx, UINT, UINT, UINT, INT, UINT) {
    // the first g-buffer draw call of a frame has the camera cb of the main view bound
    if (g_inGbufPass && !g_probedCamThisFrame && isGameCall(ctx) && g_cfg.useAutoProj && g_device) {
        ModD3DScope scope;
        g_probedCamThisFrame = true;
        g_camProbe.poll(ctx, &onCameraSample);
        g_camProbe.capture(g_device, ctx, g_frameIndex, g_rawInput.cameraInput());
    }
    beforeDraw(ctx, verify::DrawKind::IndexedInstanced);
}

void onCopySubresourceRegion(ID3D11DeviceContext* ctx, ID3D11Resource* dst, UINT, UINT, UINT, UINT,
                             ID3D11Resource* src, UINT, const D3D11_BOX*) {
    beforeCopy(ctx, "CopySubresourceRegion", dst, src);
}
void onCopyResource(ID3D11DeviceContext* ctx, ID3D11Resource* dst, ID3D11Resource* src) { beforeCopy(ctx, "CopyResource", dst, src); }
void onResolve(ID3D11DeviceContext* ctx, ID3D11Resource* dst, UINT, ID3D11Resource* src, UINT, DXGI_FORMAT) {
    beforeCopy(ctx, "Resolve", dst, src);
}

void onClearDepth(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* dsv, UINT flags, FLOAT depth, UINT8) {
    if (!isGameCall(ctx)) return;
    if (g_handoff.tracking() && g_handoff.onClearDepth(describe(dsv).id)) warpFinishedScene(ctx);
    verify::traceClearDSV(dsv, flags, depth);
}

void onSetRenderTargets(ID3D11DeviceContext* ctx, UINT numViews, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    if (!isGameCall(ctx)) return;
    onRenderThreadResumed();
    pollSceneProgress(elapsedSec() * 1000.0);
    // before the first g-buffer pass and after the warp only another g-buffer pass matters
    const bool relevant = numViews >= 4 || g_handoff.tracking();
    const HandoffTexture rt0 = describe((relevant && numViews >= 1 && rtvs) ? rtvs[0] : nullptr);
    const HandoffTexture ds = describe(relevant ? dsv : nullptr);
    if (g_handoff.onSetRenderTargets(numViews, rt0, ds)) warpFinishedScene(ctx);
    if (readsMouseLate() && !g_handoff.done() && g_submitPacer.onSetRenderTargets()) {
        ModD3DScope scope;
        ctx->Flush();
        static uint64_t submittedFrame = 0;
        if (submittedFrame != g_frameIndex) verify::timeline(verify::Ev::Submit, g_sceneProgress.pending ? 0u : 1u, g_frameIndex, 0, 0);
        submittedFrame = g_frameIndex;
    }
    verify::traceOMSetRT(numViews, rtvs, dsv);

    // multi-rt 3d g-buffer pass: exact spot where the slot=1 640-byte camera cb is bound
    g_inGbufPass = (numViews >= 4 && ds.id && ds.width == g_swapW && ds.height == g_swapH);
    if (g_inGbufPass && !g_gbufSeenThisFrame) {
        g_gbufSeenThisFrame = true;
        if (g_rawInput.needsFrameLatch()) g_rawInput.latchFrameCameraBaseline();
        verify::timeline(verify::Ev::GBuffer, 0, g_frameIndex, g_rawInput.liveCumX(), g_rawInput.liveCumY());
    }
}

bool createContextHooks() {
    bool ok = ContextHook<&onDrawIndexed>::create(g_ctxFunctions.at(12));
    ok &= ContextHook<&onDraw>::create(g_ctxFunctions.at(13));
    ok &= ContextHook<&onDrawIndexedInstanced>::create(g_ctxFunctions.at(20));
    ok &= ContextHook<&onDrawInstanced>::create(g_ctxFunctions.at(21));
    ok &= ContextHook<&onSetRenderTargets>::create(g_ctxFunctions.at(33));
    ok &= ContextHook<&onCopySubresourceRegion>::create(g_ctxFunctions.at(46));
    ok &= ContextHook<&onCopyResource>::create(g_ctxFunctions.at(47));
    ok &= ContextHook<&onClearDepth>::create(g_ctxFunctions.at(53));
    ok &= ContextHook<&onResolve>::create(g_ctxFunctions.at(57));
    return ok;
}

// everything that depends on the size of the back buffer
void onSwapchainSize(uint32_t w, uint32_t h) {
    g_swapW = w;
    g_swapH = h;
    g_handoff.resize(w, h);
    g_hipFov.configure(expectedHipP00(g_cfg.detectedHeroFovDeg, gameAspectRatio()));
}

void installDeviceAndNvapiHooks(IDXGISwapChain* sc) {
    static std::once_flag once;
    std::call_once(once, [sc]() {
        DXGI_SWAP_CHAIN_DESC sd{};
        sc->GetDesc(&sd);
        onSwapchainSize(sd.BufferDesc.Width, sd.BufferDesc.Height);
        g_exclusiveFS = (sd.Windowed == FALSE);
        g_gameHwnd = sd.OutputWindow;

        BOOL fsState = FALSE;
        if (SUCCEEDED(sc->GetFullscreenState(&fsState, nullptr))) {
            g_exclusiveFS = (fsState != FALSE);
        }

        sc->GetDevice(IID_PPV_ARGS(&g_device));
        if (!g_device) return;
        g_device->GetImmediateContext(&g_immCtx);

        ComPtr<IDXGIDevice> dxgiDev;
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(g_device->QueryInterface(IID_PPV_ARGS(&dxgiDev)))) {
            dxgiDev->GetAdapter(&adapter);
        }

        modLog("SwapChain ready: %ux%u fmt=%u exclusiveFS=%d hwnd=%p",
               g_swapW, g_swapH, (unsigned)sd.BufferDesc.Format, g_exclusiveFS ? 1 : 0, g_gameHwnd);

        // make sure latewarp is on the game's swapchain device
        if (g_latewarp.device() != g_device) {
            modLog("LatewarpDX11 device mismatch (have=%p, swapDev=%p) -> reinitializing on swapDev",
                   g_latewarp.device(), g_device);
            g_latewarp.shutdown();
        }
        bool ok = g_latewarp.init(g_device, adapter.Get(), g_modDir);
        modLog("LatewarpDX11::init(dev=%p) -> %d (%s) runtime=%s",
               g_device, ok ? 1 : 0, g_latewarp.telemetry().status.c_str(), g_latewarp.telemetry().runtimePath.c_str());

        // init overlay on render thread
        g_ui.init(g_device, g_immCtx);
        if (g_gameHwnd) {
            g_origWndProc = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrW(g_gameHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(hkWndProc)));
        }

        if (g_immCtx) {
            modLog(createContextHooks() ? "Hooked the ID3D11DeviceContext functions" : "ERROR: not all ID3D11DeviceContext functions could be hooked");
            verify::attach(g_device, g_immCtx, g_ctxFunctions);
        }

        // hook nvapi_d3d_setlatencymarker (0xd9984c05) and nvapi_d3d_sleep (0x852cd1d2) if nvapi64.dll is loaded
        if (HMODULE nvapi = GetModuleHandleW(L"nvapi64.dll")) {
            auto qif = reinterpret_cast<PFN_NvAPI_QueryInterface>(GetProcAddress(nvapi, "nvapi_QueryInterface"));
            if (qif) {
                void* pMarker = qif(0xD9984C05u);
                if (pMarker) {
                    MH_STATUS mst = MH_CreateHook(pMarker, (void*)&hkNvSetLatencyMarker, (void**)&oNvSetLatencyMarker);
                    modLog("Hooked NvAPI_D3D_SetLatencyMarker @ %p (MH=%d)", pMarker, (int)mst);
                }
                if (void* pSleep = qif(0x852CD1D2u)) {
                    MH_STATUS sst = MH_CreateHook(pSleep, (void*)&hkNvSleep, (void**)&oNvSleep);
                    modLog("Hooked NvAPI_D3D_Sleep @ %p (MH=%d)", pSleep, (int)sst);
                }
            }
        }

        MH_EnableHook(MH_ALL_HOOKS);
    });
}

void onPresentFrame(IDXGISwapChain* sc) {
    installDeviceAndNvapiHooks(sc);
    g_renderThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    g_frameIndex++;

    // keep exclusive fullscreen status fresh (handles alt-tab transitions without resizebuffers)
    if ((g_frameIndex % 30) == 0) {
        BOOL fsState = FALSE;
        if (SUCCEEDED(sc->GetFullscreenState(&fsState, nullptr))) {
            g_exclusiveFS = (fsState != FALSE);
        }
    }

    // update cursor and focus state each frame
    const bool winFocused = RawInputTracker::isWindowFocused(g_gameHwnd);
    const bool osCurVis = RawInputTracker::isOsCursorVisible();
    g_cachedOsCursorVisible.store(osCurVis, std::memory_order_relaxed);
    const bool camActiveNow = winFocused && !osCurVis && !g_ui.isMenuOpen();
    g_lastCamActive = camActiveNow;

    // update fps
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (g_lastPresentQpc.QuadPart > 0) {
        double dt = (double)(now.QuadPart - g_lastPresentQpc.QuadPart) / (double)g_qpcFreq.QuadPart;
        if (dt > 1e-5 && dt < 1.0) {
            float instFps = (float)(1.0 / dt);
            g_smoothedFps = (g_smoothedFps <= 0.1f) ? instFps : (g_smoothedFps * 0.92f + instFps * 0.08f);
        }
    }
    g_lastPresentQpc = now;

    verify::timeline(verify::Ev::Present, 0, g_frameIndex, g_rawInput.liveCumX(), g_rawInput.liveCumY());
    verify::onPresentBegin(g_cfg, g_ui);

    // draw overlay after the hud
    OverlayStats st{};
    st.width = g_swapW;
    st.height = g_swapH;
    st.exclusiveFullscreen = g_exclusiveFS;
    st.fps = g_smoothedFps;
    st.windowFocused = winFocused;
    st.osCursorVisible = osCurVis;
    st.cameraActive = camActiveNow;
    st.hudHandoffSeen = g_hudHandoffEverSeen;
    st.autoProjActive = g_camProbe.valid;
    st.autoP00 = g_camProbe.cam.p00;
    st.autoP11 = g_camProbe.cam.p11;
    st.autoZNear = g_camProbe.cam.zNear;
    st.autoPitchDeg = g_camProbe.cam.pitchUpRad * kRadToDeg;
    st.zoomScale = currentZoomScale();
    const CameraOrbit::Offset orbit = currentOrbit();
    st.orbitBack = orbit.back;
    st.orbitRight = orbit.right;
    if (measuresGain() && g_gain[0].yaw.measured()) st.measuredSensitivity = std::fabs(g_cfg.effectiveSensitivity() * g_gain[0].yaw.factor());
    st.lastRawDx = g_lastRawDx;
    st.lastRawDy = g_lastRawDy;
    st.lastDeltaAgeMs = g_lastDeltaAgeMs;
    st.rawPackets = g_rawInput.packetCount();
    st.reflexMarkers = !g_rawInput.needsFrameLatch();
    st.iniPath = g_iniPath;

    {
        ModD3DScope scope;
        g_ui.render(sc, g_immCtx, g_cfg, g_latewarp.telemetry(), st);
        verify::onPresentEnd(sc);
    }

    // reset per-frame render flags for next frame
    g_handoff.beginFrame();
    g_submitPacer.beginFrame();
    g_inGbufPass = false;
    g_gbufSeenThisFrame = false;
    g_probedCamThisFrame = false;
}

HRESULT STDMETHODCALLTYPE hkPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!t_inPresent && (flags & DXGI_PRESENT_TEST) == 0) {
        t_inPresent = true;
        onPresentFrame(sc);
        t_inPresent = false;
        g_presentCalledMs = elapsedSec() * 1000.0;
    }
    const HRESULT hr = oPresent(sc, sync, flags);
    if (!t_inPresent) pollSceneProgress(elapsedSec() * 1000.0);
    return hr;
}

HRESULT STDMETHODCALLTYPE hkPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
    if (!t_inPresent && (flags & DXGI_PRESENT_TEST) == 0) {
        t_inPresent = true;
        onPresentFrame(sc);
        t_inPresent = false;
        g_presentCalledMs = elapsedSec() * 1000.0;
    }
    const HRESULT hr = oPresent1(sc, sync, flags, p);
    if (!t_inPresent) pollSceneProgress(elapsedSec() * 1000.0);
    return hr;
}

HRESULT STDMETHODCALLTYPE hkResizeBuffers(IDXGISwapChain* sc, UINT bufCount, UINT w, UINT h,
                                           DXGI_FORMAT fmt, UINT flags) {
    modLog("ResizeBuffers(%ux%u fmt=%u flags=0x%X)", w, h, (unsigned)fmt, flags);
    // drop cached textures before resize
    g_handoff.beginFrame();
    g_inGbufPass = false;
    g_camProbe.reset();
    g_sceneProgress = {};
    g_ui.onBeforeResize();
    g_latewarp.releaseSwapchainResources();

    HRESULT hr = oResizeBuffers(sc, bufCount, w, h, fmt, flags);
    if (SUCCEEDED(hr)) {
        DXGI_SWAP_CHAIN_DESC sd{};
        if (SUCCEEDED(sc->GetDesc(&sd))) {
            onSwapchainSize(sd.BufferDesc.Width, sd.BufferDesc.Height);
            g_exclusiveFS = (sd.Windowed == FALSE);
        }
        BOOL fsState = FALSE;
        if (SUCCEEDED(sc->GetFullscreenState(&fsState, nullptr))) {
            g_exclusiveFS = (fsState != FALSE);
        }
        modLog("ResizeBuffers OK -> %ux%u exclusiveFS=%d", g_swapW, g_swapH, g_exclusiveFS ? 1 : 0);
    } else {
        modLog("ResizeBuffers FAILED: 0x%08X", (unsigned)hr);
    }
    return hr;
}

HRESULT WINAPI hkD3D11CreateDevice(IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE driverType, HMODULE sw,
                                   UINT flags, const D3D_FEATURE_LEVEL* pFLs, UINT numFLs, UINT sdkVer,
                                   ID3D11Device** ppDev, D3D_FEATURE_LEVEL* pFL, ID3D11DeviceContext** ppCtx) {
    HRESULT hr = oD3D11CreateDevice(pAdapter, driverType, sw, flags, pFLs, numFLs, sdkVer, ppDev, pFL, ppCtx);
    if (!t_inDummyCreate && SUCCEEDED(hr) && ppDev && *ppDev && (*ppDev != g_latewarp.device())) {
        ComPtr<IDXGIDevice> dxgiDev;
        ComPtr<IDXGIAdapter> adapter = pAdapter;
        if (!adapter && SUCCEEDED((*ppDev)->QueryInterface(IID_PPV_ARGS(&dxgiDev)))) {
            dxgiDev->GetAdapter(&adapter);
        }
        if (adapter) {
            DXGI_ADAPTER_DESC ad{};
            adapter->GetDesc(&ad);
            if (ad.VendorId == 0x10DE) {
                if (g_latewarp.isReady()) {
                    modLog("[D3D11CreateDevice] New NVIDIA device %p (replacing probe device %p)", *ppDev, g_latewarp.device());
                    g_latewarp.shutdown();
                }
                // init ngx before rendersystemdx11 does
                bool ok = g_latewarp.init(*ppDev, adapter.Get(), g_modDir);
                modLog("[D3D11CreateDevice] Early LatewarpDX11::init(dev=%p) -> %d (%s)",
                       *ppDev, ok ? 1 : 0, g_latewarp.telemetry().status.c_str());
            }
        }
    }
    return hr;
}

void signalLauncherReadyEvent() {
    wchar_t evName[128];
    swprintf(evName, 128, L"Local\\DeadlockReflex2_Ready_%lu", GetCurrentProcessId());
    if (HANDLE hEv = OpenEventW(EVENT_MODIFY_STATE, FALSE, evName)) {
        SetEvent(hEv);
        CloseHandle(hEv);
    }
}

DWORD WINAPI bootstrapThread(LPVOID) {
    QueryPerformanceFrequency(&g_qpcFreq);
    QueryPerformanceCounter(&g_tStart);
    g_modDir = getModuleDirectory(g_selfMod);
    g_iniPath = (fs::path(g_modDir) / L"deadlock_reflex2.ini").wstring();

    std::wstring logPath = (fs::path(g_modDir) / L"deadlock_reflex2.log").wstring();
    g_logFile = _wfopen(logPath.c_str(), L"w");

    const bool verifyMode = verify::init();

    modLog("=== Deadlock Reflex 2 starting in PID %lu ===", GetCurrentProcessId());
    if (verifyMode) modLog("Live-verification harness enabled via REFLEX2_VERIFY_DIR");
    autoDetectDeadlockSettings(g_cfg, steamFolder(), fs::path(getModuleDirectory(nullptr)).parent_path().parent_path().wstring()); // ...\\game\\bin\\win64
    loadConfigFile(g_iniPath, g_cfg);
    modLog("Config: enabled=%d strength=%.2f sens=%.3f (auto=%d) dlScale=%.2fx mYaw=%.4f zoomRatio=%.2f invPitch=%d heroFov=%.1f aspect=%.3f (auto=%d)",
           g_cfg.enabled ? 1 : 0, g_cfg.warpStrength, g_cfg.effectiveSensitivity(),
           g_cfg.foundSensitivityFile ? 1 : 0, g_cfg.deadlockSensScale, g_cfg.mYaw,
           g_cfg.effectiveZoomSensRatio(), g_cfg.effectiveInvertPitch() ? 1 : 0, g_cfg.detectedHeroFovDeg,
           g_cfg.detectedAspectRatio, g_cfg.foundGameInfoAspect ? 1 : 0);

    // track raw input via hook without registering devices
    g_rawInput.start();

    // load d3d11/dxgi early so we can hook device creation
    HMODULE hD3D11 = LoadLibraryW(L"d3d11.dll");
    LoadLibraryW(L"dxgi.dll");

    MH_Initialize();

    // hook getrawinputbuffer early
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
        if (void* pGrib = GetProcAddress(u32, "GetRawInputBuffer")) {
            MH_STATUS gst = MH_CreateHook(pGrib, (void*)&hkGetRawInputBuffer, (void**)&oGetRawInputBuffer);
            MH_EnableHook(pGrib);
            modLog("Hooked user32!GetRawInputBuffer @ %p (MH=%d)", pGrib, (int)gst);
        }
    }

    if (hD3D11) {
        if (void* pCreateDev = GetProcAddress(hD3D11, "D3D11CreateDevice")) {
            MH_STATUS cst = MH_CreateHook(pCreateDev, (void*)&hkD3D11CreateDevice, (void**)&oD3D11CreateDevice);
            MH_EnableHook(pCreateDev);
            modLog("Hooked D3D11CreateDevice @ %p (MH=%d)", pCreateDev, (int)cst);
        }
    }

    // create temporary dummy swapchain to discover idxgiswapchain::present / present1 / resizebuffers addresses
    WNDCLASSEXW wc{ sizeof(wc), CS_CLASSDC, DefWindowProcW, 0, 0, GetModuleHandleW(nullptr),
                    nullptr, nullptr, nullptr, nullptr, L"DeadlockR2DummyWnd", nullptr };
    RegisterClassExW(&wc);
    HWND dummyHwnd = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100,
                                   nullptr, nullptr, wc.hInstance, nullptr);

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = dummyHwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGISwapChain> sc;
    D3D_FEATURE_LEVEL fl{};
    t_inDummyCreate = true;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                               nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
    t_inDummyCreate = false;
    if (SUCCEEDED(hr) && sc) {
        void** scVt = *(void***)sc.Get();
        void* pPresent = scVt[8];
        void* pResize  = scVt[13];
        void* pPresent1 = nullptr;
        ComPtr<IDXGISwapChain1> sc1;
        if (SUCCEEDED(sc.As(&sc1))) {
            pPresent1 = (*(void***)sc1.Get())[22];
        }
        if (!g_ctxFunctions.lookUp(ctx.Get())) modLog("ERROR: ID3D11DeviceContext functions not found");
        sc.Reset(); ctx.Reset(); dev.Reset();

        MH_CreateHook(pPresent, (void*)&hkPresent, (void**)&oPresent);
        MH_CreateHook(pResize, (void*)&hkResizeBuffers, (void**)&oResizeBuffers);
        if (pPresent1) MH_CreateHook(pPresent1, (void*)&hkPresent1, (void**)&oPresent1);
        MH_EnableHook(MH_ALL_HOOKS);
        modLog("Hooked DXGI Present=%p Present1=%p ResizeBuffers=%p", pPresent, pPresent1, pResize);
    } else {
        modLog("ERROR: Dummy SwapChain creation failed: 0x%08X", (unsigned)hr);
    }

    DestroyWindow(dummyHwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    // let the launcher know hooks are up
    signalLauncherReadyEvent();
    return 0;
}

} // namespace

void modLog(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_logMtx);
    if (!g_logFile) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_logFile, fmt, ap);
    fprintf(g_logFile, "\n");
    fflush(g_logFile);
    va_end(ap);
}

bool startDeadlockReflex2(HMODULE selfModule) {
    g_selfMod = selfModule;
    HANDLE h = CreateThread(nullptr, 0, bootstrapThread, nullptr, 0, nullptr);
    if (!h) return false;
    CloseHandle(h);
    return true;
}

void stopDeadlockReflex2() {
    if (g_gameHwnd && g_origWndProc) {
        SetWindowLongPtrW(g_gameHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
        g_origWndProc = nullptr;
    }
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    g_rawInput.stop();
    g_camProbe.reset();
    g_sceneProgress = {};
    g_ui.shutdown();
    g_latewarp.shutdown();
    if (g_immCtx) {
        g_immCtx->Release();
        g_immCtx = nullptr;
    }
    if (g_device) {
        g_device->Release();
        g_device = nullptr;
    }
    if (g_logFile) {
        fclose(g_logFile);
        g_logFile = nullptr;
    }
}
