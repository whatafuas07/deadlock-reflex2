#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>

// keeps the simulation from running far ahead of a render thread that waits for the gpu (see latemouseread).
//
// deadlock simulates the next frame while the render thread works on the current one. if the render thread is busy waiting, the next
// frame has read its input much too early and gets old until the render thread has time for it: clicks and everything that moves
// would be shown later than without the late mouse read (measured: 2.4 ms later at 175 fps, 12 ms at 55 fps). so the simulation reads
// the input only when it is just in time for the render thread.
//
// "just in time" is measured instead of predicted: the simulation starts so early that 9 of 10 frames are finished when the render
// thread is ready for them. with more late frames the gpu would run out of work and the frame rate would drop.
class SimulationGate {
public:
    // render thread: starts to work on this frame
    void beginFrame(uint64_t frame, double nowMs) {
        if (waited_) {
            const bool late = simulated_.load(std::memory_order_acquire) < frame;
            leadMs_ = std::clamp(leadMs_ + (late ? 9.0 * kStepMs : -kStepMs), 0.0, kLongestLeadMs);
        }
        frameStartMs_ = nowMs;
        // a frame without a wait (menus, loading screens, the cpu is the limit) lets go of the simulation
        inputAtMs_.store(waited_ ? nowMs + waitEndMs_ - leadMs_ : 0.0, std::memory_order_relaxed);
        rendered_.store(frame, std::memory_order_release);
        waited_ = false;
    }

    // render thread: has waited for the gpu in this frame and goes on
    void endWait(double nowMs) {
        waitEndMs_ += std::min((nowMs - frameStartMs_ - waitEndMs_) / 8.0, kFastestRiseMs); // a stutter must not hold back the frames after it
        inputAtMs_.store(std::min(inputAtMs_.load(std::memory_order_relaxed), nowMs), std::memory_order_release);
        waited_ = true;
    }

    // simulation thread: this frame is ready for the render thread
    void onSimulated(uint64_t frame) { simulated_.store(frame, std::memory_order_release); }

    // simulation thread, before it reads the input for the frame after this one: how long it should wait. 0 = go
    double remainingMs(uint64_t frame, double nowMs) const {
        // the render thread always works on this frame already when the simulation thread asks
        if (rendered_.load(std::memory_order_acquire) != frame) return 0.0;
        return std::max(0.0, inputAtMs_.load(std::memory_order_acquire) - nowMs);
    }

private:
    static constexpr double kStepMs = 0.02;
    static constexpr double kLongestLeadMs = 15.0;
    static constexpr double kFastestRiseMs = 0.5; // per frame

    // render thread only
    double leadMs_ = 5.0;       // how long before the end of the wait the input is read
    double waitEndMs_ = 0.0;    // usual end of the wait, counted from the start of the frame
    double frameStartMs_ = 0.0;
    bool waited_ = false;       // in this frame

    std::atomic<double> inputAtMs_{0.0}; // when the input for the next frame should be read, 0 = at any time
    std::atomic<uint64_t> rendered_{0};  // newest frame of the render thread
    std::atomic<uint64_t> simulated_{0}; // newest finished frame of the simulation thread
};
