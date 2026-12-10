#include "game/camera.h"

#include <algorithm>
#include <cmath>

void Camera::basis(float fwd[3], float right[3], float up[3]) const {
    const float cp = std::cos(pitch), sp = std::sin(pitch), cy = std::cos(yaw), sy = std::sin(yaw);
    fwd[0] = sy * cp; fwd[1] = sp; fwd[2] = cy * cp;
    right[0] = cy; right[1] = 0; right[2] = -sy;
    // up = fwd x right (the world axes here are left-handed, so this points up; right x fwd pointed down)
    up[0] = fwd[1] * right[2] - fwd[2] * right[1];
    up[1] = fwd[2] * right[0] - fwd[0] * right[2];
    up[2] = fwd[0] * right[1] - fwd[1] * right[0];
}

void Camera::move(float f, float r, float u) {
    float fw[3], rt[3], up[3];
    basis(fw, rt, up);
    for (int i = 0; i < 3; ++i) pos[i] += fw[i] * f + rt[i] * r;
    pos[1] += u;
}

void Camera::look(float dYaw, float dPitch) {
    yaw += dYaw;
    pitch = std::clamp(pitch + dPitch, -1.55f, 1.55f);
}

RayHit raycast_voxels(const std::vector<uint32_t>& voxels, int nx, int ny, int nz, const float origin[3],
                      const float dir[3], float maxDist, float h) {
    RayHit out;
    if (voxels.size() != size_t(nx) * ny * nz) return out;
    float ro[3], rd[3];
    for (int i = 0; i < 3; ++i) {
        ro[i] = origin[i] / h;
        rd[i] = dir[i];
    }
    const int n[3] = {nx, ny, nz};
    float tNear = 0, tFar = maxDist / h;
    for (int i = 0; i < 3; ++i) {
        if (std::fabs(rd[i]) < 1e-9f) {
            if (ro[i] < 0 || ro[i] > n[i]) return out;
            continue;
        }
        float a = (0 - ro[i]) / rd[i], b = (n[i] - ro[i]) / rd[i];
        if (a > b) std::swap(a, b);
        tNear = std::max(tNear, a);
        tFar = std::min(tFar, b);
    }
    if (tNear > tFar) return out;
    int c[3], step[3];
    float tNext[3], tDelta[3];
    for (int i = 0; i < 3; ++i) {
        const float p = ro[i] + rd[i] * (tNear + 1e-4f);
        c[i] = std::clamp(int(std::floor(p)), 0, n[i] - 1);
        step[i] = rd[i] > 0 ? 1 : -1;
        tDelta[i] = std::fabs(rd[i]) > 1e-9f ? std::fabs(1 / rd[i]) : 1e30f;
        tNext[i] = std::fabs(rd[i]) > 1e-9f ? ((c[i] + (step[i] > 0 ? 1 : 0)) - ro[i]) / rd[i] : 1e30f;
    }
    float t = tNear;
    while (t <= tFar) {
        const uint32_t v = voxels[size_t(c[0]) + size_t(nx) * (size_t(c[1]) + size_t(ny) * c[2])];
        if (v & 0xff) {
            out.hit = true;
            out.x = c[0]; out.y = c[1]; out.z = c[2];
            for (int i = 0; i < 3; ++i) out.point[i] = (ro[i] + rd[i] * t) * h;
            return out;
        }
        const int a = (tNext[0] < tNext[1]) ? (tNext[0] < tNext[2] ? 0 : 2) : (tNext[1] < tNext[2] ? 1 : 2);
        t = tNext[a];
        tNext[a] += tDelta[a];
        c[a] += step[a];
        if (c[a] < 0 || c[a] >= n[a]) break;
    }
    return out;
}
