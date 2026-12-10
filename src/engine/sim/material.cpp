#include "sim/material.h"

#include <stdexcept>

// The engine holds no material values of its own: the game registers its table
// (src/game/materials.cpp). Until then only air exists.
static Material gMaterials[kMaxMaterials] = {
    {"air", 0.f, 0.f, 0.f, 0.f, 0.f, FailureCriterion::Rankine, {0.f, 0.f, 0.f}, 0.f, {0.f, 0.f, 0.f}, 0.f, 0},
};
static int gCount = 1;

void set_materials(const Material* table, int count) {
    if (count < 1 || count > kMaxMaterials) throw std::runtime_error("set_materials: 1..kMaxMaterials entries");
    for (int i = 0; i < count; ++i) gMaterials[i] = table[i];
    gCount = count;
}

int material_count() { return gCount; }

const Material& material(uint8_t id) {
    return gMaterials[id < gCount ? id : 0];
}
