#pragma once
// Render-side smoothing of debris poses (STATUS #26a). The simulation publishes poses every
// 50-80 ms; frames are ~14 ms. Each frame we extrapolate every piece from its snapshot using the
// published velocity (plus gravity) and angular velocity, then blend from what we drew last
// frame towards that target so a fresh snapshot does not snap. Purely cosmetic: the sim never
// sees any of this, and extrapolation is capped at 0.1 s so a piece is never drawn far from it.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "sim/debris_types.h"

class DebrisSmoother {
public:
    // Positions are in voxel units, so gravity is 9.81 m/s^2 divided by the voxel size (0.1 m).
    explicit DebrisSmoother(float gravityVoxels = 98.1f) : g_(gravityVoxels) {}

    // in: latest published poses; debrisTime: when they were taken; now: current time (same clock,
    // seconds). out receives the poses to draw (same cells/dim/com as in).
    void update(const std::vector<DebrisPose>& in, double debrisTime, double now, std::vector<DebrisPose>& out) {
        const double frameDt = haveLast_ ? std::clamp(now - lastNow_, 0.0, 0.1) : 0.0;
        lastNow_ = now;
        haveLast_ = true;
        const double ext = std::clamp(now - debrisTime, 0.0, 0.1);
        const float alpha = float(1.0 - std::exp(-frameDt / 0.03));

        out.assign(in.begin(), in.end());
        std::unordered_map<int32_t, State> next;
        next.reserve(in.size());
        for (DebrisPose& p : out) {
            // Target: the snapshot advanced by ext seconds.
            float vel[3] = {p.vel[0], p.vel[1], p.vel[2]};
            float pos[3] = {p.pos[0], p.pos[1], p.pos[2]};
            float q[4] = {p.quat[0], p.quat[1], p.quat[2], p.quat[3]};
            if (!p.resting) {
                const float t = float(ext);
                for (int i = 0; i < 3; ++i) pos[i] += vel[i] * t;
                pos[1] -= 0.5f * g_ * t * t;
                vel[1] -= g_ * t;
                rotate(q, p.angVel, t);
            }
            State s;
            auto it = last_.find(p.id);
            if (it == last_.end() || p.resting != it->second.resting) {
                // New piece (or it just landed/lifted): draw the target directly.
                for (int i = 0; i < 3; ++i) s.pos[i] = pos[i];
                for (int i = 0; i < 4; ++i) s.quat[i] = q[i];
            } else {
                const State& o = it->second;
                // What we drew last frame, moved on by one frame at the current velocity.
                float ap[3] = {o.pos[0], o.pos[1], o.pos[2]};
                float aq[4] = {o.quat[0], o.quat[1], o.quat[2], o.quat[3]};
                if (!p.resting) {
                    const float t = float(frameDt);
                    for (int i = 0; i < 3; ++i) ap[i] += vel[i] * t;
                    ap[1] -= 0.5f * g_ * t * t;
                    rotate(aq, p.angVel, t);
                }
                const float dx = pos[0] - ap[0], dy = pos[1] - ap[1], dz = pos[2] - ap[2];
                if (dx * dx + dy * dy + dz * dz > 16.f) {  // teleport > 4 voxels: snap
                    for (int i = 0; i < 3; ++i) s.pos[i] = pos[i];
                    for (int i = 0; i < 4; ++i) s.quat[i] = q[i];
                } else {
                    for (int i = 0; i < 3; ++i) s.pos[i] = ap[i] + (pos[i] - ap[i]) * alpha;
                    float d = aq[0] * q[0] + aq[1] * q[1] + aq[2] * q[2] + aq[3] * q[3];
                    const float sgn = d < 0 ? -1.f : 1.f;
                    float r[4];
                    for (int i = 0; i < 4; ++i) r[i] = aq[i] + (sgn * q[i] - aq[i]) * alpha;
                    const float n = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2] + r[3] * r[3]);
                    for (int i = 0; i < 4; ++i) s.quat[i] = n > 1e-6f ? r[i] / n : q[i];
                }
            }
            s.resting = p.resting;
            for (int i = 0; i < 3; ++i) p.pos[i] = s.pos[i];
            for (int i = 0; i < 4; ++i) p.quat[i] = s.quat[i];
            next[p.id] = s;
        }
        last_.swap(next);  // ids no longer present are forgotten
    }

private:
    struct State {
        float pos[3] = {0, 0, 0};
        float quat[4] = {1, 0, 0, 0};
        bool resting = false;
    };

    // q = exp(w * t / 2) * q, w in world axes (exact axis-angle step), q = (w, x, y, z).
    static void rotate(float q[4], const float w[3], float t) {
        const float wl = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
        const float ang = wl * t;
        if (ang < 1e-9f) return;
        const float s = std::sin(0.5f * ang) / wl, c = std::cos(0.5f * ang);
        const float dx = w[0] * s, dy = w[1] * s, dz = w[2] * s;
        const float a = q[0], b = q[1], cc = q[2], d = q[3];
        float r[4] = {c * a - dx * b - dy * cc - dz * d, c * b + dx * a + dy * d - dz * cc,
                      c * cc - dx * d + dy * a + dz * b, c * d + dx * cc - dy * b + dz * a};
        const float n = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2] + r[3] * r[3]);
        for (int i = 0; i < 4; ++i) q[i] = r[i] / n;
    }

    float g_;
    double lastNow_ = 0;
    bool haveLast_ = false;
    std::unordered_map<int32_t, State> last_;
};
