#pragma once
// What the renderer needs to draw a rotating piece of debris (STATUS #11). Published by the
// simulation thread with every snapshot; the voxel cells only change when the piece is damaged.
#include <cstdint>
#include <memory>
#include <vector>

struct DebrisPose {
    int32_t id = 0;
    // All lengths in voxel units. The piece's local grid has its corner at the local origin;
    // cell (x, y, z) fills [x, x+1) x [y, y+1) x [z, z+1).
    float pos[3] = {0, 0, 0};   // world position of the centre of mass
    float quat[4] = {1, 0, 0, 0};  // rotation local -> world, (w, x, y, z)
    float com[3] = {0, 0, 0};   // centre of mass in local coordinates
    // Motion at the moment the pose was taken (STATUS #26), for smoothing between snapshots:
    float vel[3] = {0, 0, 0};    // centre-of-mass velocity, voxels per second (world)
    float angVel[3] = {0, 0, 0}; // angular velocity, radians per second (world axes)
    bool resting = false;        // touching something and nearly still: do not extrapolate
    int dim[3] = {0, 0, 0};     // local grid size in cells
    // dim[0] * dim[1] * dim[2] cells, x fastest. RGBA8 like Snapshot::voxels: material, damage * 255, 0, 0.
    std::shared_ptr<const std::vector<uint32_t>> cells;
};
