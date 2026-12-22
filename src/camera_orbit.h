#pragma once
#include <algorithm>
#include <cmath>

// learns where deadlock's camera sits relative to the point it turns around.
//
// the camera looks over the hero's shoulder: it hangs `back` units behind and `right` units beside a pivot at the hero, so turning
// the mouse also moves the camera on a circle. the offset is not a constant: 100 / 41 and 122 / 43 units were measured for two heroes
// in hipfire, 103 / 41 and 57 / 43 while they aim, and walls push the camera closer. it is found by comparing how far the camera moved
// with how far it turned.
//
// the pivot itself moves with the hero. steady movement cancels out in the second difference of three camera positions. an
// accelerating hero cannot be told from an orbit, so a result only counts while it explains the movement of the camera completely.
class CameraOrbit {
public:
    struct Offset {
        float back = 105.0f;
        float right = 42.0f;
    };

    Offset offset() const { return { (float)back_, (float)right_ }; }

    // one rendered frame: when its mouse input was sampled, and the camera it was rendered with (angles as in the constant buffer)
    void add(double timeMs, const float position[3], float pitchDownRad, float yawRad) {
        if (!std::isfinite(timeMs) || !std::isfinite(pitchDownRad) || !std::isfinite(yawRad)) return;
        for (int i = 0; i < 3; ++i) if (!std::isfinite(position[i])) return;

        const double cp = std::cos(pitchDownRad), sp = std::sin(pitchDownRad), cy = std::cos(yawRad), sy = std::sin(yawRad);
        const Pose now{ timeMs, { position[0], position[1], position[2] }, { cp * cy, cp * sy, -sp }, { sy, -cy, 0.0 } };
        const double dt = poses_.size() ? timeMs - poses_.newest().timeMs : 0.0;
        if (poses_.size() && (dt <= 0.0 || dt > kMaxGapMs || moved(poses_.newest(), now) > kMaxStep)) {
            poses_.clear(); // loading screen, respawn, camera cut
            terms_.clear();
        }
        poses_.push(now);

        int mid = 1;
        while (mid < poses_.size() && now.timeMs - poses_.back(mid).timeMs < kSpanMs) ++mid;
        int old = mid + 1;
        while (old < poses_.size() && poses_.back(mid).timeMs - poses_.back(old).timeMs < kSpanMs) ++old;
        if (old >= poses_.size()) return;

        terms_.push(compare(now, poses_.back(mid), poses_.back(old), dt));
        solve(dt);
    }

private:
    struct Pose {
        double timeMs;
        double pos[3];
        double fwd[3];
        double side[3];
    };
    // second difference of the movement (y) and what one unit of `back` (b) or `right` (r) would contribute to it, as sums over x, y, z
    struct Term {
        double timeMs, weight;
        double bb, br, rr, by, ry, yy;
    };

    template <class T>
    class History {
    public:
        void clear() { size_ = 0; }
        int size() const { return size_; }
        const T& back(int age) const { return items_[(next_ + kSize - 1 - age) % kSize]; } // 0 = newest
        const T& newest() const { return back(0); }
        void push(const T& v) {
            items_[next_] = v;
            next_ = (next_ + 1) % kSize;
            size_ = std::min(size_ + 1, kSize);
        }
    private:
        static constexpr int kSize = 256;
        T   items_[kSize]{};
        int next_ = 0;
        int size_ = 0;
    };

    static constexpr double kSpanMs = 20.0;       // between the three compared positions: long enough to tower above the rounding
    static constexpr double kWindowMs = 200.0;    // of play that has to agree on one offset
    static constexpr double kMinWindowMs = 40.0;
    static constexpr double kBlendMs = 30.0;
    static constexpr double kMaxGapMs = 150.0;
    static constexpr double kMaxStep = 150.0;     // units per frame
    static constexpr double kNoise = 0.045;       // units; camera positions are rounded to 1/32
    static constexpr double kNoiseOfSignal = 0.07;
    static constexpr double kMinTurn = 0.0013;    // rad; the angles are rounded to 1/32 degree = 0.0005
    static constexpr double kHoldBack = 3e-4;     // keeps directions the mouse says nothing about at the current value
    static constexpr double kHoldRight = 3e-3;

    static double moved(const Pose& a, const Pose& b) {
        return std::hypot(a.pos[0] - b.pos[0], a.pos[1] - b.pos[1], a.pos[2] - b.pos[2]);
    }

    static Term compare(const Pose& now, const Pose& mid, const Pose& old, double weight) {
        const double ratio = (now.timeMs - mid.timeMs) / (mid.timeMs - old.timeMs);
        Term t{ now.timeMs, weight };
        for (int i = 0; i < 3; ++i) {
            const double y = now.pos[i] - (1.0 + ratio) * mid.pos[i] + ratio * old.pos[i];
            const double b = -(now.fwd[i] - (1.0 + ratio) * mid.fwd[i] + ratio * old.fwd[i]);
            const double r = now.side[i] - (1.0 + ratio) * mid.side[i] + ratio * old.side[i];
            t.bb += b * b; t.br += b * r; t.rr += r * r;
            t.by += b * y; t.ry += r * y; t.yy += y * y;
        }
        return t;
    }

    // least squares over the window
    void solve(double dt) {
        Term s{};
        for (int i = 0; i < terms_.size() && terms_.newest().timeMs - terms_.back(i).timeMs < kWindowMs; ++i) {
            const Term& t = terms_.back(i);
            s.weight += t.weight;
            s.bb += t.weight * t.bb; s.br += t.weight * t.br; s.rr += t.weight * t.rr;
            s.by += t.weight * t.by; s.ry += t.weight * t.ry; s.yy += t.weight * t.yy;
        }
        if (s.weight < kMinWindowMs || s.bb < kMinTurn * kMinTurn * s.weight) return;

        const double errB = s.by - s.bb * back_ - s.br * right_, errR = s.ry - s.br * back_ - s.rr * right_;
        const double bb = s.bb + kHoldBack, rr = s.rr + kHoldRight, det = bb * rr - s.br * s.br;
        const double dBack = (rr * errB - s.br * errR) / det, dRight = (bb * errR - s.br * errB) / det;

        const double b = back_ + dBack, r = right_ + dRight;
        const double unexplained = s.yy - 2.0 * (b * s.by + r * s.ry) + b * b * s.bb + 2.0 * b * r * s.br + r * r * s.rr;
        const double residual = std::sqrt(std::max(0.0, unexplained) / (3.0 * s.weight)), signal = std::sqrt(s.yy / (3.0 * s.weight));
        if (!(residual < std::max(kNoise, kNoiseOfSignal * signal))) return;

        const double blend = 1.0 - std::exp(-dt / kBlendMs);
        back_ = std::clamp(back_ + blend * dBack, 0.0, 250.0);
        right_ = std::clamp(right_ + blend * dRight, -80.0, 80.0);
    }

    History<Pose> poses_;
    History<Term> terms_;
    double back_ = Offset{}.back;
    double right_ = Offset{}.right;
};
