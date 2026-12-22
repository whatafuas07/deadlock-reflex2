#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <atomic>
#include <cstdint>

struct RawDelta {
    int64_t dx = 0;
    int64_t dy = 0;
    double  ageMs = 0.0;
};

// mouse input contained in the camera of a frame
struct CameraInput {
    int64_t x = 0;        // counts so far, as in livecumx()
    int64_t y = 0;
    double  timeMs = 0.0; // when it was sampled (qpc), 0 = unknown. deadlock moves the camera by exactly the time between these samples
};

using RawMenuMouseCallback = void(*)(LONG dx, LONG dy, USHORT buttonFlags, SHORT wheelDelta);

// marker types of nvapi_d3d_setlatencymarker that the mod reacts to (nv_latency_marker_type)
enum LatencyMarkerType : uint32_t {
    kMarkerSimulationStart = 0,
    kMarkerSimulationEnd = 1,
    kMarkerRenderSubmitStart = 2,
    kMarkerInputSample = 6
};

class RawInputTracker {
public:
    bool start();
    void stop();

    // called from getrawinputbuffer hook, never registers raw input devices
    // when suppressformenu is set, sends mouse input to menucb and zeroes it for sdl
    void onGameRawInputBuffer(RAWINPUT* buf, UINT count, bool suppressForMenu = false,
                              RawMenuMouseCallback menuCb = nullptr);

    // reports a reflex marker of a frame. deadlock sends most markers from its simulation thread and rendersubmit_start from
    // the render thread, so the markers of one frame can arrive in any order.
    //
    // measured live in the hero sandbox: the camera of frame n contains exactly the mouse input received up to
    // input_sample(n). that is the baseline of frame n. simulation_start (0.06 ms later) only stands in when the game sends no
    // input_sample, and simulation_end (1.6 ms later, which drops half of the motion) only when there is nothing else.
    void onLatencyMarker(uint32_t markerType, uint64_t frameId);

    // true while no markers arrive (reflex switched off): the render thread then has to call latchframecamerabaseline() at the
    // start of every 3d scene.
    bool needsFrameLatch() const;
    void latchFrameCameraBaseline();

    // reset baseline to current live cumulative counter (e.g., when menu/cursor is open)
    void resetBaselineToLive();

    // sample post-camera-latch mouse counts for frame warp right before evaluatefeature
    RawDelta samplePostCameraDelta() const;

    // mouse input in the camera of the frame being rendered
    CameraInput cameraInput() const;

    // newest frame of the simulation thread, ~0 = none yet
    uint64_t simulatedFrame() const { return latestFrameId_.load(std::memory_order_acquire); }

    static bool isWindowFocused(HWND gameHwnd);
    static bool isOsCursorVisible();
    static bool isGameplayCameraActive(HWND gameHwnd);

    int64_t  liveCumX() const { return liveCumX_.load(std::memory_order_acquire); }
    int64_t  liveCumY() const { return liveCumY_.load(std::memory_order_acquire); }
    uint64_t packetCount() const { return mousePackets_.load(std::memory_order_relaxed); }

private:
    static constexpr uint64_t kNoFrame = ~0ull;

    struct Baseline {
        int64_t x = 0;
        int64_t y = 0;
        int64_t qpc = 0; // 0 = never latched
    };
    struct FrameBaselineSlot {
        std::atomic<uint64_t> frameId{kNoFrame}; // knoframe while the other fields are being rewritten
        std::atomic<uint32_t> priority{0};
        std::atomic<int64_t>  x{0};
        std::atomic<int64_t>  y{0};
        std::atomic<int64_t>  qpc{0};
    };

    // stores the live counts as baseline of this frame unless a marker with a higher priority already did
    void latchFrameBaselineForId(uint64_t frameId, uint32_t priority);
    bool readFrameBaseline(uint64_t frameId, Baseline& out) const;
    Baseline currentBaseline(int64_t nowQpc) const;
    bool markersAlive(int64_t nowQpc) const;

    static constexpr size_t kRingSize = 32;
    FrameBaselineSlot ring_[kRingSize];
    std::atomic<uint64_t> activeRenderFrameId_{kNoFrame};
    std::atomic<uint64_t> latestFrameId_{kNoFrame}; // newest frame with a committed baseline
    std::atomic<int64_t>  lastMarkerQpc_{0};

    std::atomic<bool> running_{false};

    // high-frequency live cumulative raw counts observed from sdl3's dedicated getrawinputbuffer thread
    std::atomic<int64_t> liveCumX_{0};
    std::atomic<int64_t> liveCumY_{0};

    // baseline latched by the render thread while no markers arrive
    std::atomic<int64_t> frameBaseX_{0};
    std::atomic<int64_t> frameBaseY_{0};
    std::atomic<int64_t> frameBaseQpc_{0};

    // telemetry
    std::atomic<uint64_t> mousePackets_{0};
    double qpcToMs_ = 0.0;
};
