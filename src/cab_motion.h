// cab_motion.h - camera movement inside the cab, on top of the cockpit locks (pure, unit tested).
// BodySway: the upper body as a damped spring on the seat. It is pushed by the vehicle's acceleration, so you move forward when
// braking, outwards in turns and up and down over bumps. levelRotation: turns the view from the cab's up towards the world's up.
#pragma once
#include <algorithm>
#include <cmath>

namespace cabmotion {

constexpr float kTwoPi = 6.2831853f;
constexpr float kSideHz = 1.2f, kSideDamping = 0.7f;  // 3 m/s2 (hard braking) moves the body about 5 cm
constexpr float kUpHz = 1.8f, kUpDamping = 0.45f;
constexpr float kSideLimit = 0.10f, kUpLimit = 0.07f;  // m at 100 %, approached softly
constexpr float kVelocityTau = 0.05f, kAccelTau = 0.05f;  // s
constexpr float kMaxAccel = 20.0f;     // m/s2: a frame that holds two game steps must not count as a crash
constexpr float kMaxStepMove = 4.0f;   // m in one game step: a camera cut
constexpr double kMaxGap = 0.25;       // s without a frame or without a position: start over

class BodySway {
public:
    // Once per frame. pos: the fixed eye spot in the world (null when not known), stepped: the game moved its world for this frame
    // (it steps at 60 Hz, so some frames repeat), now: seconds. The speed is taken per step, with the average time between steps.
    void update(const double *pos, bool stepped, double now) {
        const double frame = now - last_;
        last_ = now;
        if (!(frame > 0.0) || frame > kMaxGap) { reset(); if (pos) begin(pos, now); return; }
        if (pos) {
            if (!have_ || now - seen_ > kMaxGap) begin(pos, now);
            else if (stepped) step(pos, now);
            seen_ = now;
        }
        if (now - stepT_ > 0.1) for (float &a : accel_) a = 0.0f;  // paused, or no position
        const int parts = 1 + static_cast<int>(frame / 0.008);
        const float dt = static_cast<float>(frame / parts);
        for (int n = 0; n < parts; n++)
            for (int i = 0; i < 3; i++) {
                smooth_[i] += dt / (kAccelTau + dt) * (accel_[i] - smooth_[i]);
                const float w = kTwoPi * (i == 1 ? kUpHz : kSideHz), z = i == 1 ? kUpDamping : kSideDamping;
                u_[i] += dt * (-smooth_[i] - w * w * x_[i] - 2.0f * z * w * u_[i]);
                x_[i] += dt * u_[i];
            }
    }
    // World offset of the eye from its fixed spot, strength 1 = 100 %.
    void offset(float strength, float (&out)[3]) const {
        const float side = std::sqrt(x_[0] * x_[0] + x_[2] * x_[2]);
        const float k = side > 1e-6f ? kSideLimit * std::tanh(side / kSideLimit) / side : 1.0f;
        out[0] = strength * k * x_[0];
        out[1] = strength * kUpLimit * std::tanh(x_[1] / kUpLimit);
        out[2] = strength * k * x_[2];
    }
    void reset() {
        have_ = moving_ = false;
        for (int i = 0; i < 3; i++) v_[i] = accel_[i] = smooth_[i] = u_[i] = x_[i] = 0.0f;
    }

private:
    void begin(const double *pos, double now) {  // position known again: the next step gives the speed, without a push
        for (int i = 0; i < 3; i++) { p_[i] = pos[i]; accel_[i] = 0.0f; }
        have_ = true;
        moving_ = false;
        stepT_ = seen_ = now;
    }
    void step(const double *pos, double now) {
        float d[3];
        float len = 0.0f;
        for (int i = 0; i < 3; i++) { d[i] = static_cast<float>(pos[i] - p_[i]); len += d[i] * d[i]; }
        if (std::sqrt(len) > kMaxStepMove) { begin(pos, now); return; }
        const float since = static_cast<float>(now - stepT_);
        stepT_ = now;
        for (int i = 0; i < 3; i++) p_[i] = pos[i];
        if (since > 0.1f) {  // the first step after standing still (a real start) or after a pause at speed (no push)
            moving_ = std::sqrt(len) < 1.5f * period_;
            if (moving_) for (float &v : v_) v = 0.0f;
        } else {  // a step shows up after one frame or two: averaged twice, or the speed would ripple
            rawPeriod_ += 0.02f * (std::clamp(since, 0.004f, 0.05f) - rawPeriod_);
            period_ += 0.02f * (rawPeriod_ - period_);
        }
        if (!moving_) {
            for (int i = 0; i < 3; i++) v_[i] = d[i] / period_;
            moving_ = true;
            return;
        }
        float dv[3], l = 0.0f;
        const float a = period_ / (kVelocityTau + period_);
        for (int i = 0; i < 3; i++) { dv[i] = a * (d[i] / period_ - v_[i]); l += dv[i] * dv[i]; }
        l = std::sqrt(l);
        const float most = kMaxAccel * period_, k = l > most ? most / l : 1.0f;
        for (int i = 0; i < 3; i++) { v_[i] += k * dv[i]; accel_[i] = k * dv[i] / period_; }
    }

    bool have_ = false, moving_ = false;
    double last_ = -1e9, seen_ = -1e9, stepT_ = -1e9;
    double p_[3] = {0, 0, 0};
    float period_ = 1.0f / 60.0f, rawPeriod_ = 1.0f / 60.0f;
    float v_[3] = {0, 0, 0}, accel_[3] = {0, 0, 0}, smooth_[3] = {0, 0, 0}, u_[3] = {0, 0, 0}, x_[3] = {0, 0, 0};
};

// The world rotation (row-major) that brings the cab's up axis towards the world's up (+y) by amount (0..1) of the tilt.
// From 45 to 90 degrees of tilt it fades out, so a vehicle on its side or roof does not spin the view. Returns the turn in radians.
inline float levelRotation(const float (&up)[3], float amount, float (&out)[9]) {
    for (int i = 0; i < 9; i++) out[i] = i % 4 == 0 ? 1.0f : 0.0f;
    const float s = std::sqrt(up[0] * up[0] + up[2] * up[2]);
    const float tilt = std::atan2(s, up[1]);
    if (s < 1e-5f || amount <= 0.0f) return 0.0f;
    const float fade = std::clamp((kTwoPi / 4.0f - tilt) / (kTwoPi / 8.0f), 0.0f, 1.0f);
    const float ang = amount * fade * tilt;
    const float ax = -up[2] / s, az = up[0] / s;  // up x (0, 1, 0), horizontal
    const float c = std::cos(ang), n = std::sin(ang), v = 1.0f - c;
    out[0] = c + v * ax * ax; out[1] = -n * az; out[2] = v * ax * az;
    out[3] = n * az;          out[4] = c;       out[5] = -n * ax;
    out[6] = v * ax * az;     out[7] = n * ax;  out[8] = c + v * az * az;
    return ang;
}

// cam: the game camera in the cab part's frame (row-major, columns right, up, back). out: the same heading, but upright in the cab:
// its up is the part's axis closest to the camera's up (the parts are boxes lined up with the vehicle). Returns how far the camera
// looks down against the cab, radians. Judged by the camera, not by the world, so it also holds for a vehicle on a steep slope.
inline float uprightFrame(const float (&cam)[9], float (&out)[9]) {
    for (int i = 0; i < 9; i++) out[i] = cam[i];
    int k = 0;
    for (int i = 1; i < 3; i++) if (std::fabs(cam[i * 3 + 1]) > std::fabs(cam[k * 3 + 1])) k = i;
    float up[3] = {0.0f, 0.0f, 0.0f};
    up[k] = cam[k * 3 + 1] > 0.0f ? 1.0f : -1.0f;
    const float d = cam[k * 3 + 2] * up[k];  // the camera's back axis along up: above 0 when it looks down
    float z[3] = {cam[2], cam[5], cam[8]};
    z[k] = 0.0f;
    const float l = std::sqrt(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]);
    if (l < 0.2f) return 0.0f;
    for (float &v : z) v /= l;
    const float x[3] = {up[1] * z[2] - up[2] * z[1], up[2] * z[0] - up[0] * z[2], up[0] * z[1] - up[1] * z[0]};
    for (int i = 0; i < 3; i++) { out[i * 3] = x[i]; out[i * 3 + 1] = up[i]; out[i * 3 + 2] = z[i]; }
    return std::asin(std::clamp(d, -1.0f, 1.0f));
}

// The eye's place when walking in first person (v1.1.6-test9), from the character's feet.
// Height: a critically damped spring that gets stiffer the further it trails. test8 had a fixed limit of 30 cm instead: on a slope
// the eye ran into it and jerked (0.5 cm in one frame, 3.5 cm in the next), more often the longer the time was.
// Sideways: the game's steps are uneven (4.4 cm, then 5.6 cm at a steady walk). A second-order follower evens them out; at a steady
// speed it does not trail.
constexpr float kWalkMost = 1.5f;       // s, the longest time that can be set
constexpr float kWalkSoft = 0.40f;      // m of trailing at which the spring is twice as fast
constexpr float kWalkFastest = 60.0f;   // 1/s
constexpr float kWalkSideTime = 0.10f;  // s at most, sideways
constexpr float kWalkCut = 1.2f;        // m in one frame: moved somewhere else, not a step
class WalkEye {
public:
    // Once per frame. in: the feet now, time: seconds (0 = off), dt: seconds this frame is shown after the last one.
    // Returns false when it started over (out = in).
    bool update(const float in[3], float time, double dt, float out[3]) {
        float far2 = 0.0f;
        for (int j = 0; j < 3; j++) far2 += (in[j] - in_[j]) * (in[j] - in_[j]);
        if (!(time > 0.0f) || !have_ || !(dt > 0.0) || dt > kMaxGap || far2 > kWalkCut * kWalkCut) {
            have_ = true;
            for (int j = 0; j < 3; j++) { in_[j] = x_[j] = out[j] = in[j]; v_[j] = 0.0f; }
            return false;
        }
        const float h = static_cast<float>(dt);
        {
            const float d = x_[1] - in[1], s = d / kWalkSoft;
            const float w = std::fmin(2.0f / time * (1.0f + s * s), kWalkFastest), e = std::exp(-w * h);
            const float k = (v_[1] + w * d) * h;
            x_[1] = in[1] + (d + k) * e;
            v_[1] = (v_[1] - w * k) * e;
        }
        const float w = 2.0f / std::fmin(time, kWalkSideTime), e = std::exp(-w * h);
        for (int j = 0; j < 3; j += 2) {  // exact for feet that moved evenly since the last frame
            const float s = (in[j] - in_[j]) / h, r0 = x_[j] - in_[j], c = (v_[j] - s) - w * r0;
            const float r = (r0 + c * h) * e;
            x_[j] = in[j] + r;
            v_[j] = s + c * e + w * r;
        }
        for (int j = 0; j < 3; j++) { in_[j] = in[j]; out[j] = x_[j]; }
        return true;
    }
    float speed(int j) const { return v_[j]; }  // of the smoothed place, m/s

private:
    bool have_ = false;
    float in_[3] = {0, 0, 0}, x_[3] = {0, 0, 0}, v_[3] = {0, 0, 0};
};

}  // namespace cabmotion
