#include "sim/world.h"

#include <algorithm>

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
