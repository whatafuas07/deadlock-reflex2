#pragma once
#include <algorithm>
#include <cmath>

// camera of a rendered frame, read from the constant buffer deadlock binds for its g-buffer pass (vs slot 1, 640 bytes).
struct CameraSample {
    float p00 = 0.0f;
    float p11 = 0.0f;
    float zNear = 7.0f;
    float pitchUpRad = 0.0f;
    bool  hasPose = false;     // yaw and position are known
    float yawRad = 0.0f;       // as in the buffer, 0..2*pi
    float position[3]{};       // world units
};

namespace camera_detail {

inline bool nearZero(float v) { return std::fabs(v) < 1e-4f; }

// plausible projection scales: 14..152 degrees of fov and square pixels on any display from 0.7:1 to 4:1
inline bool plausibleScales(float p00, float p11) {
    return p00 > 0.25f && p00 < 8.0f && p11 > 0.25f && p11 < 8.0f && p11 >= 0.7f * p00 && p11 <= 4.0f * p00;
}

} // namespace camera_detail

// returns false when the buffer holds no perspective projection. `out` keeps its previous pitch / znear if only those are unusable.
//
// layout verified live with setang (values are column-major, right-handed, infinite reverse-z):
//   f[48] = p00, f[53] = p11, f[59] = znear (7.0), f[62] = -1
//   f[100] = pitch in radians, positive = looking down;  f[101] = yaw in radians, 0..2*pi;  f[102] = roll
//   f[104..106] = world position of the camera
inline bool extractCameraSample(const float* f, int count, CameraSample& out) {
    using namespace camera_detail;
    out.hasPose = false;
    if (count == 160 && plausibleScales(f[48], f[53]) &&
        nearZero(f[49]) && nearZero(f[50]) && nearZero(f[52]) && nearZero(f[54]) && nearZero(f[63]) &&
        std::fabs(f[62] + 1.0f) < 1e-3f && f[59] > 0.05f && f[59] < 100.0f) {
        out.p00 = f[48];
        out.p11 = f[53];
        out.zNear = f[59];
        if (std::isfinite(f[100]) && std::fabs(f[100]) <= 1.56f && std::isfinite(f[101]) && std::fabs(f[101]) <= 6.4f) {
            out.pitchUpRad = -f[100];
            out.yawRad = f[101];
            for (int i = 0; i < 3; ++i) out.position[i] = f[104 + i];
            out.hasPose = std::isfinite(f[104]) && std::isfinite(f[105]) && std::isfinite(f[106]);
        }
        return true;
    }

    // any other layout (future deadlock update): look for a perspective matrix, the pitch stays unknown
    for (int i = 0; i + 16 <= count; i += 4) {
        const float* m = f + i;
        const bool diagonalXY = nearZero(m[1]) && nearZero(m[2]) && nearZero(m[3]) && nearZero(m[4]) && nearZero(m[6]) &&
                                nearZero(m[7]) && nearZero(m[15]);
        const bool perspective = std::fabs(std::fabs(m[11]) - 1.0f) < 1e-3f || std::fabs(std::fabs(m[14]) - 1.0f) < 1e-3f;
        const bool identity = std::fabs(m[0] - 1.0f) <= 0.02f && std::fabs(m[5] - 1.0f) <= 0.02f;
        if (!plausibleScales(m[0], m[5]) || !diagonalXY || !perspective || identity) continue;
        out.p00 = m[0];
        out.p11 = m[5];
        if (std::fabs(m[14] + 1.0f) < 1e-3f && m[11] > 0.05f && m[11] < 100.0f) out.zNear = m[11];
        return true;
    }
    return false;
}

// source 2 defines a fov for a 4:3 view and widens it with the aspect ratio (r_aspectratio, or the window when it is not set):
//   p00 = (4/3) / (aspect * tan(fov / 2)).  hero fov 90 at r_aspectratio 2.25 gives 0.592593, exactly what is rendered.
inline float expectedHipP00(float heroFovDeg, float aspectRatio) {
    if (!(heroFovDeg > 1.0f && heroFovDeg < 179.0f) || !(aspectRatio > 0.1f)) return 0.0f;
    return (4.0f / 3.0f) / (aspectRatio * std::tan(heroFovDeg * 0.00872664626f));
}
inline float halfFovRad(float p00, float aspectRatio) { return std::atan((4.0f / 3.0f) / (aspectRatio * p00)); }

// finds the p00 of normal hipfire, the reference for zoomsensitivityscale().
//
// the fov from the game settings is trusted while the game keeps showing it: aiming down sights, sniper scopes and the zipline
// speed boost leave hipfire for seconds to minutes and must not replace it, no matter how ads is bound. if the settings never
// match (file not found) or no longer match (fov changed during the session), the fov shown for most of the recent play time
// is used. everything is measured in seconds of play, so the result does not depend on the frame rate.
class HipFovTracker {
public:
    void configure(float expectedP00) { expected_ = expectedP00; }

    // call once per gameplay frame
    void update(float p00, double nowSec) {
        const double dt = std::clamp(nowSec - lastSec_, 0.0, kMaxStepSec);
        lastSec_ = nowSec;
        expectedAbsentSec_ = sameFov(p00, expected_) ? 0.0 : expectedAbsentSec_ + dt;

        Candidate* current = nullptr;
        for (Candidate& c : candidates_) {
            if (sameFov(p00, c.p00)) current = &c;
            else c.sec = std::max(0.0, c.sec - dt * kForgetRate);
        }
        if (!current) {
            current = std::min_element(std::begin(candidates_), std::end(candidates_), lessTime);
            *current = Candidate{ p00, 0.0 };
        }
        current->sec = std::min(kRememberSec, current->sec + dt);

        hip_ = (expectedAbsentSec_ < kExpectedAbsentSec)
                   ? expected_
                   : std::max_element(std::begin(candidates_), std::end(candidates_), lessTime)->p00;
    }

    float hipP00() const { return hip_; } // 0 = not known yet

private:
    struct Candidate {
        float  p00 = 0.0f;
        double sec = 0.0;
    };
    static constexpr double kMaxStepSec = 0.1;          // longer gaps are menus or loading screens
    static constexpr double kExpectedAbsentSec = 120.0;
    static constexpr double kRememberSec = 60.0;
    static constexpr double kForgetRate = 0.5;

    static bool sameFov(float a, float b) { return b > 0.01f && std::fabs(a - b) < 0.005f * b; }
    static bool lessTime(const Candidate& a, const Candidate& b) { return a.sec < b.sec; }

    float  expected_ = 0.0f;
    float  hip_ = 0.0f;
    double lastSec_ = 0.0;
    double expectedAbsentSec_ = kExpectedAbsentSec;     // not seen yet
    Candidate candidates_[8];
};

// how much slower or faster than in hipfire the mouse turns the camera at the current fov.
// measured live: exactly fov / herofov in both directions (0.5556 in ads at 50 degrees, 1.2222 in the zipline speed boost at 110).
// zoom_sensitivity_ratio is applied by the game only while the fov is zoomed in.
inline float zoomSensitivityScale(float p00, float hipP00, float aspectRatio, float zoomSensRatio) {
    if (p00 <= 0.01f || hipP00 <= 0.01f || aspectRatio <= 0.1f || std::fabs(p00 - hipP00) < 0.005f * hipP00) return 1.0f;
    float scale = halfFovRad(p00, aspectRatio) / halfFovRad(hipP00, aspectRatio);
    if (p00 > hipP00) scale *= zoomSensRatio;
    return std::clamp(scale, 0.05f, 2.0f);
}
