#include "raw_input.h"

namespace {

constexpr double kMaxBaselineAgeMs = 100.0;  // older baselines come from a loading hitch: warping would only jump
constexpr double kMarkerTimeoutMs = 250.0;   // deadlock sends seven markers per frame while reflex is on

int64_t qpcNow() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

} // namespace

bool RawInputTracker::start() {
    if (running_.exchange(true, std::memory_order_acq_rel)) return true;
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    qpcToMs_ = (freq.QuadPart > 0) ? (1000.0 / (double)freq.QuadPart) : 0.0;
    return true;
}

void RawInputTracker::stop() {
    running_.store(false, std::memory_order_release);
}

void RawInputTracker::onGameRawInputBuffer(RAWINPUT* buf, UINT count, bool suppressForMenu,
                                           RawMenuMouseCallback menuCb) {
    if (!buf || count == 0) return;

    BYTE* ptr = reinterpret_cast<BYTE*>(buf);
    int64_t sumDx = 0;
    int64_t sumDy = 0;
    uint64_t pkts = 0;

    for (UINT i = 0; i < count; ++i) {
        auto* ri = reinterpret_cast<RAWINPUT*>(ptr);
        if (ri->header.dwType == RIM_TYPEMOUSE) {
            const bool isRelative = (ri->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0;
            const LONG dx = isRelative ? ri->data.mouse.lLastX : 0;
            const LONG dy = isRelative ? ri->data.mouse.lLastY : 0;
            const USHORT btnFlags = ri->data.mouse.usButtonFlags;
            const SHORT wheel = (btnFlags & RI_MOUSE_WHEEL)
                                    ? static_cast<SHORT>(ri->data.mouse.usButtonData)
                                    : 0;

            if (suppressForMenu) {
                if (menuCb && (dx != 0 || dy != 0 || btnFlags != 0)) {
                    menuCb(dx, dy, btnFlags, wheel);
                }
                // swallow mouse movement & button clicks from sdl3 so f8 menu never spins camera or fires
                if (isRelative) {
                    ri->data.mouse.lLastX = 0;
                    ri->data.mouse.lLastY = 0;
                }
                ri->data.mouse.usButtonFlags = 0;
                ri->data.mouse.usButtonData = 0;
            } else if (isRelative && (dx != 0 || dy != 0)) {
                sumDx += dx;
                sumDy += dy;
                pkts++;
            }
        }
        if (ri->header.dwSize < sizeof(RAWINPUTHEADER)) break;
        const uintptr_t align = sizeof(void*) - 1;
        ptr = reinterpret_cast<BYTE*>((reinterpret_cast<uintptr_t>(ptr) + ri->header.dwSize + align) & ~align);
    }

    if (pkts > 0) {
        liveCumX_.fetch_add(sumDx, std::memory_order_release);
        liveCumY_.fetch_add(sumDy, std::memory_order_release);
        mousePackets_.fetch_add(pkts, std::memory_order_relaxed);
    }
}

void RawInputTracker::latchFrameCameraBaseline() {
    frameBaseX_.store(liveCumX(), std::memory_order_relaxed);
    frameBaseY_.store(liveCumY(), std::memory_order_relaxed);
    frameBaseQpc_.store(qpcNow(), std::memory_order_release);
}

void RawInputTracker::onLatencyMarker(uint32_t markerType, uint64_t frameId) {
    switch (markerType) {
        case kMarkerInputSample:       latchFrameBaselineForId(frameId, 3); break;
        case kMarkerSimulationStart:   latchFrameBaselineForId(frameId, 2); break;
        case kMarkerSimulationEnd:     latchFrameBaselineForId(frameId, 1); break;
        case kMarkerRenderSubmitStart: activeRenderFrameId_.store(frameId, std::memory_order_release); break;
        default: break;
    }
}

void RawInputTracker::latchFrameBaselineForId(uint64_t frameId, uint32_t priority) {
    const int64_t now = qpcNow();
    lastMarkerQpc_.store(now, std::memory_order_release);

    FrameBaselineSlot& slot = ring_[frameId & (kRingSize - 1)];
    if (slot.frameId.load(std::memory_order_relaxed) == frameId &&
        slot.priority.load(std::memory_order_relaxed) > priority) {
        return;
    }
    slot.frameId.store(kNoFrame, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    slot.priority.store(priority, std::memory_order_relaxed);
    slot.x.store(liveCumX(), std::memory_order_relaxed);
    slot.y.store(liveCumY(), std::memory_order_relaxed);
    slot.qpc.store(now, std::memory_order_relaxed);
    slot.frameId.store(frameId, std::memory_order_release);
    latestFrameId_.store(frameId, std::memory_order_release);
}

bool RawInputTracker::readFrameBaseline(uint64_t frameId, Baseline& out) const {
    if (frameId == kNoFrame) return false;
    const FrameBaselineSlot& slot = ring_[frameId & (kRingSize - 1)];
    if (slot.frameId.load(std::memory_order_acquire) != frameId) return false;
    out.x = slot.x.load(std::memory_order_relaxed);
    out.y = slot.y.load(std::memory_order_relaxed);
    out.qpc = slot.qpc.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    return slot.frameId.load(std::memory_order_relaxed) == frameId;
}

bool RawInputTracker::markersAlive(int64_t nowQpc) const {
    const int64_t last = lastMarkerQpc_.load(std::memory_order_acquire);
    return last != 0 && (double)(nowQpc - last) * qpcToMs_ < kMarkerTimeoutMs;
}

bool RawInputTracker::needsFrameLatch() const { return !markersAlive(qpcNow()); }

void RawInputTracker::resetBaselineToLive() {
    latchFrameCameraBaseline();
    for (auto& slot : ring_) {
        slot.x.store(liveCumX(), std::memory_order_relaxed);
        slot.y.store(liveCumY(), std::memory_order_relaxed);
        slot.qpc.store(frameBaseQpc_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
}

RawInputTracker::Baseline RawInputTracker::currentBaseline(int64_t nowQpc) const {
    Baseline base{};
    if (markersAlive(nowQpc)) {
        // the frame being rendered normally has its own baseline; if its markers went missing, the newest committed one is at
        // most a frame off, while anything older would replay motion that is already on screen.
        if (!readFrameBaseline(activeRenderFrameId_.load(std::memory_order_acquire), base)) {
            readFrameBaseline(latestFrameId_.load(std::memory_order_acquire), base);
        }
    } else {
        base.qpc = frameBaseQpc_.load(std::memory_order_acquire);
        base.x = frameBaseX_.load(std::memory_order_relaxed);
        base.y = frameBaseY_.load(std::memory_order_relaxed);
    }
    return base;
}

CameraInput RawInputTracker::cameraInput() const {
    const Baseline base = currentBaseline(qpcNow());
    return { base.x, base.y, (double)base.qpc * qpcToMs_ };
}

RawDelta RawInputTracker::samplePostCameraDelta() const {
    RawDelta out{};
    const int64_t now = qpcNow();
    const Baseline base = currentBaseline(now);
    if (base.qpc == 0) return out; // nothing latched yet

    out.ageMs = (double)(now - base.qpc) * qpcToMs_;
    if (out.ageMs > kMaxBaselineAgeMs) return out;
    out.dx = liveCumX() - base.x;
    out.dy = liveCumY() - base.y;
    return out;
}

bool RawInputTracker::isWindowFocused(HWND gameHwnd) {
    if (!gameHwnd || !IsWindow(gameHwnd)) return false;
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    if (fg == gameHwnd) return true;
    DWORD fgPid = 0, myPid = GetCurrentProcessId();
    GetWindowThreadProcessId(fg, &fgPid);
    return (fgPid == myPid);
}

bool RawInputTracker::isOsCursorVisible() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (GetCursorInfo(&ci)) {
        return (ci.flags & CURSOR_SHOWING) != 0;
    }
    return false;
}

bool RawInputTracker::isGameplayCameraActive(HWND gameHwnd) {
    if (!isWindowFocused(gameHwnd)) return false;
    if (isOsCursorVisible()) return false;
    return true;
}
