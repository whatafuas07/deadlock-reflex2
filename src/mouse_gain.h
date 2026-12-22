#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>

// compares, for one axis, how far deadlock turns the camera per mouse count with what its settings files promise.
//
// the files are not the whole truth: deadlock keeps a sensitivity per hero, players change it while they play, and a game update could
// change the formula. sometimes the camera does not follow the mouse at all, for example when it already looks straight up. the
// rendered cameras show what really happens, because the camera of a frame contains exactly the mouse counts up to its input sample.
class MouseGain {
public:
    // real turn / promised turn: 1 until enough turns agree on something else, 0 while the camera ignores the mouse
    float factor() const { return ignored_ ? 0.0f : factor_; }
    bool measured() const { return measured_; }

    // one rendered frame: angle of its camera in degrees, mouse counts it contains (both running sums), promised degrees per count
    void add(double angle, int64_t counts, double degPerCount) {
        if (!std::isfinite(angle) || !std::isfinite(degPerCount) || degPerCount == 0.0) return interrupt();
        const double turned = std::remainder(angle - angle_, 360.0);
        const int64_t moved = counts - counts_;
        const bool continues = degPerCount == degPerCount_; // not while the zoom changes
        angle_ = angle;
        counts_ = counts;
        degPerCount_ = degPerCount;

        if (turned != 0.0 || !continues) {
            ignored_ = ignored_ && turned == 0.0;
            stillFrames_ = 0;
            still_ = 0;
        } else if (moved != 0) {
            still_ += moved;
            ignored_ = ignored_ || (++stillFrames_ >= kStillFrames && std::fabs((double)still_ * degPerCount * factor_) >= kStillDeg);
        }
        if (!continues || ignored_) {
            turned_ = 0.0;
            moved_ = 0;
            return;
        }
        turned_ += turned;
        moved_ += moved;
        if (std::abs(moved_) < kCountsPerTurn || std::fabs(turned_) < kDegPerTurn) return;
        turns_[turnCount_++ % kTurns] = turned_ / ((double)moved_ * degPerCount);
        turned_ = 0.0;
        moved_ = 0;
        if (turnCount_ >= kTurns) vote();
    }

    // the next frame does not continue the last one (menu, loading screen, other zoom)
    void interrupt() {
        degPerCount_ = 0.0;
        ignored_ = false;
    }

private:
    // deadlock turns the camera in steps of 1/32 degree. recoil and other movement never leave the angle exactly as it was
    static constexpr int     kStillFrames = 3;
    static constexpr double  kStillDeg = 0.125;    // the camera should have turned by now
    static constexpr double  kDegPerTurn = 1.5;    // so that a step does not matter much,
    static constexpr int64_t kCountsPerTurn = 32;  // nor a packet that is counted one frame late
    static constexpr size_t  kTurns = 12;
    static constexpr int     kAgreeing = 9;        // of them: recoil and other movement of the camera give a different result every time
    static constexpr double  kTolerance = 0.025;   // a little more than one step
    static constexpr double  kSettingsAreRight = 0.02; // recorded play showed up to 1.1 percent of noise

    void vote() {
        double sorted[kTurns];
        std::copy(std::begin(turns_), std::end(turns_), sorted);
        std::sort(std::begin(sorted), std::end(sorted));
        const double median = 0.5 * (sorted[kTurns / 2 - 1] + sorted[kTurns / 2]);
        double sum = 0.0;
        int agreeing = 0;
        for (const double t : sorted) {
            if (std::fabs(t - median) > kTolerance * std::fabs(median)) continue;
            sum += t;
            ++agreeing;
        }
        if (agreeing < kAgreeing) return;
        const double mean = sum / agreeing;
        factor_ = std::fabs(mean - 1.0) < kSettingsAreRight ? 1.0f : (float)mean;
        measured_ = true;
    }

    double  angle_ = 0.0;
    int64_t counts_ = 0;
    double  degPerCount_ = 0.0; // 0 = the next frame starts anew
    double  turned_ = 0.0;      // since the last entry in turns_
    int64_t moved_ = 0;
    int     stillFrames_ = 0;   // with mouse movement since the angle last changed
    int64_t still_ = 0;         // and how far the mouse has moved in them
    bool    ignored_ = false;
    double  turns_[kTurns]{};
    size_t  turnCount_ = 0;
    float   factor_ = 1.0f;
    bool    measured_ = false;
};
