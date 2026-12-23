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

// The eye's height when walking in first person (v1.1.6-test8): the character's feet jump up and down over rough ground, the eye
// follows as a critically damped spring. On a steady slope it trails by about its speed times `time`; never by more than kWalkLimit.
constexpr float kWalkLimit = 0.30f;  // m
constexpr float kWalkCut = 1.2f;     // m in one frame: moved somewhere else, not a step
class WalkHeight {
public:
    // Once per frame. y: the height now, time: seconds (0 = off), now: seconds. Returns the smoothed height.
    float update(float y, float time, double now) {
        const double dt = now - last_;
        last_ = now;
        if (!(time > 0.0f) || !have_ || !(dt > 0.0) || dt > kMaxGap || std::fabs(y - in_) > kWalkCut) {
            have_ = true; in_ = out_ = y; v_ = 0.0f;
            return y;
        }
        in_ = y;
        const float w = 2.0f / time, h = static_cast<float>(dt), e = std::exp(-w * h);  // exact for any frame rate
        const float d = out_ - y, k = (v_ + w * d) * h;
        out_ = y + (d + k) * e;
        v_ = (v_ - w * k) * e;
        out_ = std::clamp(out_, y - kWalkLimit, y + kWalkLimit);
        return out_;
    }

private:
    bool have_ = false;
    float in_ = 0.0f, out_ = 0.0f, v_ = 0.0f;
    double last_ = -1e9;
};

}  // namespace cabmotion
