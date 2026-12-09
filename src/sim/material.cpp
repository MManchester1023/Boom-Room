#include "sim/material.h"

// Values are typical handbook figures and are placeholders until the validation
// tests set tolerances (STATUS #6). Wood is treated as isotropic in M1; grain
// direction arrives with splitting failure in M2.
// Concrete tensile strength 1.5 MPa is Mat's call (2026-12-08, playtest round 1): ask before changing.
static const Material kMaterials[MAT_COUNT] = {
// impactEnergy (last column) is for falling debris (STATUS #11): J that destroys one 10 cm
// voxel. Order-of-magnitude guesses: concrete ~ compressive strength x strain 0.002 x 1 L, steel
// absorbs by yielding, wood is tough per volume, glass shatters easily.
    {"air",      0.f,    0.f,     0.f,   0.f,     0.f,     FailureCriterion::Rankine,  {0.f, 0.f, 0.f},          0.f},
    {"concrete", 2400.f, 30.0e9f, 0.20f, 30.0e6f, 1.5e6f, FailureCriterion::Rankine,  {0.50f, 0.50f, 0.48f},    60.f},
    {"steel",    7850.f, 200.e9f, 0.30f, 250.e6f, 250.e6f, FailureCriterion::VonMises, {0.36f, 0.38f, 0.40f},    2500.f},
    {"wood",     500.f,  11.0e9f, 0.30f, 30.0e6f, 20.0e6f, FailureCriterion::Rankine,  {0.55f, 0.36f, 0.20f},    150.f},
    {"glass",    2500.f, 70.0e9f, 0.22f, 1.0e9f,  40.0e6f, FailureCriterion::Rankine,  {0.55f, 0.75f, 0.70f},    5.f},
};

const Material& material(uint8_t id) {
    return kMaterials[id < MAT_COUNT ? id : 0];
}
