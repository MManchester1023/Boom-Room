#pragma once
#include <cstdint>
#include <vector>

// Free-fly camera in metres; Y is up. yaw 0 looks along +Z.
struct Camera {
    float pos[3] = {6.2f, 2.0f, -3.0f};
    float yaw = 0.f, pitch = -0.1f;
    float fovY = 1.2f;  // radians

    void basis(float fwd[3], float right[3], float up[3]) const;
    // move: forward, right, up in metres.
    void move(float f, float r, float u);
    void look(float dYaw, float dPitch);
};

struct RayHit {
    bool hit = false;
    int x = 0, y = 0, z = 0;    // voxel
    float point[3] = {0, 0, 0}; // metres
};

// Voxel ray cast on the CPU copy of the grid (used for hover readouts and the damage tool).
RayHit raycast_voxels(const std::vector<uint32_t>& voxels, int nx, int ny, int nz, const float origin[3],
                      const float dir[3], float maxDist, float voxelSize);
