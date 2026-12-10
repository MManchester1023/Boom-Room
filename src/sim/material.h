#pragma once
#include <cstdint>

// Material ids are stored per voxel (uint8). 0 is air.
enum MaterialId : uint8_t {
    MAT_AIR = 0,
    MAT_CONCRETE = 1,
    MAT_STEEL = 2,
    MAT_WOOD = 3,
    MAT_GLASS = 4,
    MAT_COUNT
};

enum class FailureCriterion : uint8_t {
    Rankine,   // brittle: max principal stress vs tensile, min vs compressive
    VonMises,  // ductile: von Mises stress vs yield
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
};

// Starting values are textbook-typical numbers, not tuned (docs/design.md §4).
const Material& material(uint8_t id);
