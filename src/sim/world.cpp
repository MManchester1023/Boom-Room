#include "sim/world.h"

#include <algorithm>

#include "sim/material.h"

void World::resize(int x, int y, int z) {
    nx = x;
    ny = y;
    nz = z;
    mat.assign(count(), 0);
    damage.assign(count(), 0.f);
    chunk.assign(count(), -1);
}

void World::clear() {
    std::fill(mat.begin(), mat.end(), 0);
    std::fill(damage.begin(), damage.end(), 0.f);
    std::fill(chunk.begin(), chunk.end(), -1);
}

void World::set(int x, int y, int z, uint8_t m) {
    if (!inside(x, y, z)) return;
    size_t i = index(x, y, z);
    mat[i] = m;
    damage[i] = 0.f;
    chunk[i] = -1;
}

void World::fill(int x0, int y0, int z0, int x1, int y1, int z1, uint8_t m) {
    for (int z = std::max(z0, 0); z <= std::min(z1, nz - 1); ++z)
        for (int y = std::max(y0, 0); y <= std::min(y1, ny - 1); ++y)
            for (int x = std::max(x0, 0); x <= std::min(x1, nx - 1); ++x) set(x, y, z, m);
}

void build_m1_room(World& w) {
    w.clear();
    // Outer footprint 8.4 m x 8.4 m (x, z 20..103), 0.2 m walls, 8 m x 8 m inside.
    const int lo = 20, hi = 103, t = 2;
    // Ground slab 0.2 m, a little wider than the walls.
    w.fill(lo - 4, 0, lo - 4, hi + 4, 1, hi + 4, MAT_CONCRETE);
    // Walls: y 2..34 (3.3 m).
    const int wy0 = 2, wy1 = 34;
    w.fill(lo, wy0, lo, hi, wy1, lo + t - 1, MAT_CONCRETE);      // -z wall
    w.fill(lo, wy0, hi - t + 1, hi, wy1, hi, MAT_CONCRETE);      // +z wall
    w.fill(lo, wy0, lo, lo + t - 1, wy1, hi, MAT_CONCRETE);      // -x wall
    w.fill(hi - t + 1, wy0, lo, hi, wy1, hi, MAT_CONCRETE);      // +x wall

    // Door in the -x wall: 1.5 m wide, 2.2 m tall, steel lintel above it.
    w.fill(lo, wy0, 55, lo + t - 1, 23, 69, MAT_AIR);
    w.fill(lo, 24, 50, lo + t - 1, 25, 74, MAT_STEEL);

    // Two windows in the +z wall and one in the -z wall: 1.5 m x 1.5 m,
    // glass one voxel thick on the inner face, the outer layer left open.
    auto window = [&](int x0, int zWall, int zGlass) {
        w.fill(x0, 10, zWall, x0 + 14, 24, zWall, MAT_AIR);
        w.fill(x0, 10, zGlass, x0 + 14, 24, zGlass, MAT_GLASS);
    };
    window(35, hi, hi - 1);
    window(75, hi, hi - 1);
    window(55, lo, lo + 1);

    // Roof: three solid steel beams (0.2 m x 0.3 m) spanning x, set into the wall
    // tops, 2 m apart; a 0.1 m wood deck over walls and beams.
    for (int zb : {41, 61, 81}) w.fill(lo, 32, zb, hi, 34, zb + 1, MAT_STEEL);
    w.fill(lo, 35, lo, hi, 35, hi, MAT_WOOD);
}
