// dynres.h - dynamic render scale: which scale to use next, decided once a second (pure, unit tested).
#pragma once
#include <cmath>

namespace dynres {

// The headset's real refresh period. When the game misses it, the runtime (SteamVR's motion smoothing) halves the rate and reports
// 22.2 ms instead of 11.1 ms: taken as the target, 45 fps looked like full speed and the scale never went down.
class Refresh {
public:
    double update(double reportedMs) {
        if (reportedMs <= 1.0) return native_;
        if (native_ <= 0.0) {  // no headset runs below 57 Hz: a slower first value is already a fraction of the rate
            native_ = reportedMs / std::ceil(reportedMs / kSlowestMs);
            return native_;
        }
        const double ratio = reportedMs / native_, whole = std::round(ratio);
        if (whole < 2.0 || std::fabs(ratio - whole) > 0.08) native_ = reportedMs / (ratio > 1.0 ? std::ceil(reportedMs / kSlowestMs) : 1.0);
        return native_;
    }
private:
    static constexpr double kSlowestMs = 17.5;
    double native_ = 0.0;
};

class Scaler {
public:
    void pause() { late_ = good_ = 0; settle_ = kSettle; }
    // fps over the last second, the headset's period, how long the game waited for the headset per frame
    int step(double fps, double periodMs, double waitMs, int cur, int minS, int maxS) {
        if (periodMs <= 1.0 || fps <= 1.0) return cur;
        if (minS > maxS) minS = maxS;
        if (cur > maxS) return maxS;
        if (sinceUp_ < 1000) sinceUp_++;
        if (settle_ > 0) { settle_--; late_ = good_ = 0; return cur; }
        const double target = 1000.0 / periodMs;
        if (fps < 0.28 * target && ++stall_ < 8) return cur;  // loading, not a heavy scene
        if (fps >= 0.28 * target) stall_ = 0;
        if (fps < 0.92 * target) { late_++; good_ = 0; } else { late_ = 0; good_++; }
        if (failWait_ > 0) failWait_--;
        if (late_ >= 2 && cur > minS) {
            if (sinceUp_ <= kTrial) {  // the last step up did not hold: back to the scale before it, and wait longer before that one again
                failHold_ = cur == failed_ ? (failHold_ * 2 > kMaxHold ? kMaxHold : failHold_ * 2) : kFirstHold * 2;
                failed_ = cur;
                failWait_ = failHold_;
                sinceUp_ = 1000;
                return change(cur, cur - 5, minS, maxS);
            }
            return change(cur, cur - (fps < 0.7 * target ? 15 : 5), minS, maxS);
        }
        // Full speed. The runtime can hide the spare time (it waits inside its own calls), so a step up is simply tried after a
        // while, sooner when there is spare time to see.
        const int next = cur + 5 > maxS ? maxS : cur + 5;
        const bool blocked = failWait_ > 0 && next >= failed_;
        if (cur < maxS && !blocked && good_ >= (waitMs >= 0.22 * periodMs ? 8 : kFirstHold)) { sinceUp_ = 0; return change(cur, next, minS, maxS); }
        return cur;
    }
private:
    static constexpr int kSettle = 3, kTrial = 15, kFirstHold = 20, kMaxHold = 600;
    int change(int cur, int next, int minS, int maxS) {
        next = next < minS ? minS : (next > maxS ? maxS : next);
        if (next != cur) { settle_ = kSettle; late_ = good_ = 0; }
        return next;
    }
    int stall_ = 0, late_ = 0, good_ = 0, settle_ = kSettle, sinceUp_ = 1000;
    int failed_ = 0, failWait_ = 0, failHold_ = 0;  // the last scale that was too much, s until it may be tried again
};

}  // namespace dynres
