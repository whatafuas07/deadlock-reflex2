#pragma once
#include <algorithm>

// decides whether the render thread waits for the gpu before the mouse is read for the warp, and for how long.
//
// the warp can only start when the gpu has finished the scene. if the graphics card is the limit, it is most of a frame behind when
// deadlock has recorded the scene, and mouse movement read at that moment is just as old when the picture is done. the render thread
// has nothing else to do in the meantime, it would wait in present. so it waits before the mouse is read instead.
// if the cpu is the limit, the gpu is only a little behind and the render thread has no time to spare: nothing is changed then,
// because waiting (and submitting work early, too) would cost frames.
class LateMouseRead {
public:
    // once per frame. idlems = how long the render thread was in present and then waited for the next frame to render
    void onFrame(double idleMs) {
        spareMs_ += (std::min(idleMs, kLongestIdleMs) + waitedMs_ - spareMs_) / 16.0;
        waitedMs_ = 0.0;
        active_ = spareMs_ > (active_ ? kSpareToStayMs : kSpareToStartMs);
    }

    // the render thread has time to spare: submit the scene early and wait at the handoff
    bool active() const { return active_; }

    // how long to wait at the handoff at most. the wait is also over when the gpu has finished the scene
    double waitMs() const { return active_ ? std::max(0.0, sceneMs_ - kHeadStartMs) : 0.0; }
    void onWaited(double ms) { waitedMs_ = ms; }

    // the gpu worked on a scene until this long after its handoff (see sceneprogress)
    void onSceneFinished(double ms) { sceneMs_ = sceneMs_ > 0.0 ? sceneMs_ + (ms - sceneMs_) / 8.0 : ms; }

private:
    // present alone takes 0.2 ms. submitting early takes the render thread 0.25 to 0.55 ms
    static constexpr double kSpareToStartMs = 1.2;
    static constexpr double kSpareToStayMs = 0.6;
    static constexpr double kLongestIdleMs = 20.0; // loading screens and alt+tab do not count as playing
    // the gpu has to get the warp, the hud and the beginning of the next frame before it runs out of work. measured: with 1.2 ms the
    // frame rate is the same as without waiting, with 0.8 ms it is 3% lower
    static constexpr double kHeadStartMs = 1.2;

    double spareMs_ = 0.0;
    double waitedMs_ = 0.0;
    double sceneMs_ = 0.0;
    bool active_ = false;
};

// decides when the work recorded so far is submitted while latemouseread is active. the driver would keep a frame back until it is
// complete. submitting in between lets the gpu start while deadlock is still recording the rest.
class SubmitPacer {
public:
    void beginFrame() { changes_ = 0; }

    // deadlock changes its render targets 100 to 200 times per frame, spread over all of its rendering work.
    // returns true when it is time to submit.
    bool onSetRenderTargets() { return ++changes_ % kChangesPerSubmit == 0; }

private:
    static constexpr int kChangesPerSubmit = 12;
    int changes_ = 0;
};
