#pragma once
#include <cstdint>

// Material ids are stored per voxel (uint8). 0 is always air; the game registers the rest
// (set_materials) before it creates a Simulation or a Renderer.
constexpr uint8_t MAT_AIR = 0;
constexpr int kMaxMaterials = 16;  // engine limit, air included (the renderer's table size)

enum class FailureCriterion : uint8_t {
    Rankine,   // brittle: max principal stress vs tensile, min vs compressive
    VonMises,  // ductile: von Mises stress vs yield
};

// Look flags for the renderer.
enum MaterialFlags : uint8_t {
    kMatTransparent = 1,  // see-through in the art view (glass)
    kMatWoodGrain = 2,    // banded grain on the surface (wood)
};

struct Material {
    const char* name;
    float density;          // kg/m^3
    float youngs;           // Pa
    float poisson;          // -
    float compressive;      // Pa, strength before crushing
    float tensile;          // Pa, strength before tearing (yield for ductile)
    FailureCriterion criterion;
    float baseColor[3];     // linear RGB for the art view
    float impactEnergy;     // J of impact energy that destroys one voxel (guess, STATUS #11)
    float labColor[3];      // flat colour for the lab "material" view
    float noiseAmp;         // brightness variation of the surface noise in the art view
    uint8_t flags;          // MaterialFlags
};

// Registers the game's materials. table[0] must be air; count is at most kMaxMaterials.
// Call once at start-up, before creating a Simulation or a Renderer.
void set_materials(const Material* table, int count);
int material_count();
// Unknown ids read as air.
const Material& material(uint8_t id);
