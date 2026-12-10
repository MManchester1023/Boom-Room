#pragma once
#include <cstdint>
#include <vector>

constexpr float kVoxelSize = 0.1f;  // metres (docs/design.md §13.1)
constexpr float kGravity = 9.81f;   // m/s^2

// Dense voxel grid. Y is up; y = 0 rests on the fixed ground plane.
// Dense storage is enough for M1's single room; sparse storage comes with bigger maps.
struct World {
    int nx = 0, ny = 0, nz = 0;
    std::vector<uint8_t> mat;      // MaterialId per voxel
    std::vector<float> damage;     // 0 = intact, 1 = failed
    std::vector<int32_t> chunk;    // -1 = static; otherwise id of the falling chunk

    void resize(int x, int y, int z);
    void clear();
    size_t count() const { return size_t(nx) * ny * nz; }
    bool inside(int x, int y, int z) const {
        return x >= 0 && y >= 0 && z >= 0 && x < nx && y < ny && z < nz;
    }
    size_t index(int x, int y, int z) const { return size_t(x) + size_t(nx) * (size_t(y) + size_t(ny) * z); }
    void coords(size_t i, int& x, int& y, int& z) const {
        x = int(i % nx);
        y = int((i / nx) % ny);
        z = int(i / (size_t(nx) * ny));
    }
    bool solid(int x, int y, int z) const { return inside(x, y, z) && mat[index(x, y, z)] != 0; }
    void set(int x, int y, int z, uint8_t m);
    // Fills the box [x0,x1] x [y0,y1] x [z0,z1] (inclusive).
    void fill(int x0, int y0, int z0, int x1, int y1, int z1, uint8_t m);
};

// The M1 test room (docs/design.md §12, M1): concrete slab and walls, glass windows,
// steel lintel and roof beams, wood roof deck.
void build_m1_room(World& w);
