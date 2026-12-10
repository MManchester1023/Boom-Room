// Shared helpers for the voxel ray marcher.

const uint MAT_AIR = 0u;
// Voxel flags byte (Snapshot::voxels bits 24-31). Must match Simulation::kFlagHidden.
const uint FLAG_HIDDEN = 2u;
const uint MAX_MATERIALS = 16u;  // must match kMaxMaterials (sim/material.h)
// Material looks from the game's registered materials, set per pipeline as specialization
// constants (Renderer::init, material_spec), so after specialization the lookups below fold to
// the same few constant compares as hand-written code. A table in a uniform or storage buffer
// made every view ~22% slower (2.38 -> 2.91 ms art view, measured 2026-12-09).
// Constants: 1 transparent mask, 2 wood-grain mask (bit m = material m, MaterialFlags),
// 3 material count, then 7 for each material i (ids 8 + 7i .. 14 + 7i): art RGB, noise, lab RGB.
layout(constant_id = 1) const uint TRANSPARENT_MASK = 0u;
layout(constant_id = 2) const uint WOOD_GRAIN_MASK = 0u;
layout(constant_id = 3) const uint MATERIAL_COUNT = 1u;
bool material_transparent(uint m) { return ((TRANSPARENT_MASK >> m) & 1u) != 0u; }
bool material_wood_grain(uint m) { return ((WOOD_GRAIN_MASK >> m) & 1u) != 0u; }
#define MATERIAL_LOOK(i, b)     layout(constant_id = b + 0) const float MAT_AR##i = 1.0; layout(constant_id = b + 1) const float MAT_AG##i = 0.0;     layout(constant_id = b + 2) const float MAT_AB##i = 1.0; layout(constant_id = b + 3) const float MAT_NOISE##i = 0.05;     layout(constant_id = b + 4) const float MAT_LR##i = 1.0; layout(constant_id = b + 5) const float MAT_LG##i = 0.0;     layout(constant_id = b + 6) const float MAT_LB##i = 1.0;
MATERIAL_LOOK(1, 15)
MATERIAL_LOOK(2, 22)
MATERIAL_LOOK(3, 29)
MATERIAL_LOOK(4, 36)
MATERIAL_LOOK(5, 43)
MATERIAL_LOOK(6, 50)
MATERIAL_LOOK(7, 57)
MATERIAL_LOOK(8, 64)
MATERIAL_LOOK(9, 71)
MATERIAL_LOOK(10, 78)
MATERIAL_LOOK(11, 85)
MATERIAL_LOOK(12, 92)
MATERIAL_LOOK(13, 99)
MATERIAL_LOOK(14, 106)
MATERIAL_LOOK(15, 113)
// Art-view colour (linear RGB), the material's baseColor. Unknown ids are magenta.
vec3 material_color(uint m) {
    if (MATERIAL_COUNT > 1u && m == 1u) return vec3(MAT_AR1, MAT_AG1, MAT_AB1);
    if (MATERIAL_COUNT > 2u && m == 2u) return vec3(MAT_AR2, MAT_AG2, MAT_AB2);
    if (MATERIAL_COUNT > 3u && m == 3u) return vec3(MAT_AR3, MAT_AG3, MAT_AB3);
    if (MATERIAL_COUNT > 4u && m == 4u) return vec3(MAT_AR4, MAT_AG4, MAT_AB4);
    if (MATERIAL_COUNT > 5u && m == 5u) return vec3(MAT_AR5, MAT_AG5, MAT_AB5);
    if (MATERIAL_COUNT > 6u && m == 6u) return vec3(MAT_AR6, MAT_AG6, MAT_AB6);
    if (MATERIAL_COUNT > 7u && m == 7u) return vec3(MAT_AR7, MAT_AG7, MAT_AB7);
    if (MATERIAL_COUNT > 8u && m == 8u) return vec3(MAT_AR8, MAT_AG8, MAT_AB8);
    if (MATERIAL_COUNT > 9u && m == 9u) return vec3(MAT_AR9, MAT_AG9, MAT_AB9);
    if (MATERIAL_COUNT > 10u && m == 10u) return vec3(MAT_AR10, MAT_AG10, MAT_AB10);
    if (MATERIAL_COUNT > 11u && m == 11u) return vec3(MAT_AR11, MAT_AG11, MAT_AB11);
    if (MATERIAL_COUNT > 12u && m == 12u) return vec3(MAT_AR12, MAT_AG12, MAT_AB12);
    if (MATERIAL_COUNT > 13u && m == 13u) return vec3(MAT_AR13, MAT_AG13, MAT_AB13);
    if (MATERIAL_COUNT > 14u && m == 14u) return vec3(MAT_AR14, MAT_AG14, MAT_AB14);
    if (MATERIAL_COUNT > 15u && m == 15u) return vec3(MAT_AR15, MAT_AG15, MAT_AB15);
    return vec3(1.0, 0.0, 1.0);
}
// Surface noise amplitude for the art view.
float material_noise(uint m) {
    if (MATERIAL_COUNT > 1u && m == 1u) return MAT_NOISE1;
    if (MATERIAL_COUNT > 2u && m == 2u) return MAT_NOISE2;
    if (MATERIAL_COUNT > 3u && m == 3u) return MAT_NOISE3;
    if (MATERIAL_COUNT > 4u && m == 4u) return MAT_NOISE4;
    if (MATERIAL_COUNT > 5u && m == 5u) return MAT_NOISE5;
    if (MATERIAL_COUNT > 6u && m == 6u) return MAT_NOISE6;
    if (MATERIAL_COUNT > 7u && m == 7u) return MAT_NOISE7;
    if (MATERIAL_COUNT > 8u && m == 8u) return MAT_NOISE8;
    if (MATERIAL_COUNT > 9u && m == 9u) return MAT_NOISE9;
    if (MATERIAL_COUNT > 10u && m == 10u) return MAT_NOISE10;
    if (MATERIAL_COUNT > 11u && m == 11u) return MAT_NOISE11;
    if (MATERIAL_COUNT > 12u && m == 12u) return MAT_NOISE12;
    if (MATERIAL_COUNT > 13u && m == 13u) return MAT_NOISE13;
    if (MATERIAL_COUNT > 14u && m == 14u) return MAT_NOISE14;
    if (MATERIAL_COUNT > 15u && m == 15u) return MAT_NOISE15;
    return 0.05;
}
// Flat id colours for the lab "material" view; distinct from the load/health ramps.
vec3 material_id_color(uint m) {
    if (MATERIAL_COUNT > 1u && m == 1u) return vec3(MAT_LR1, MAT_LG1, MAT_LB1);
    if (MATERIAL_COUNT > 2u && m == 2u) return vec3(MAT_LR2, MAT_LG2, MAT_LB2);
    if (MATERIAL_COUNT > 3u && m == 3u) return vec3(MAT_LR3, MAT_LG3, MAT_LB3);
    if (MATERIAL_COUNT > 4u && m == 4u) return vec3(MAT_LR4, MAT_LG4, MAT_LB4);
    if (MATERIAL_COUNT > 5u && m == 5u) return vec3(MAT_LR5, MAT_LG5, MAT_LB5);
    if (MATERIAL_COUNT > 6u && m == 6u) return vec3(MAT_LR6, MAT_LG6, MAT_LB6);
    if (MATERIAL_COUNT > 7u && m == 7u) return vec3(MAT_LR7, MAT_LG7, MAT_LB7);
    if (MATERIAL_COUNT > 8u && m == 8u) return vec3(MAT_LR8, MAT_LG8, MAT_LB8);
    if (MATERIAL_COUNT > 9u && m == 9u) return vec3(MAT_LR9, MAT_LG9, MAT_LB9);
    if (MATERIAL_COUNT > 10u && m == 10u) return vec3(MAT_LR10, MAT_LG10, MAT_LB10);
    if (MATERIAL_COUNT > 11u && m == 11u) return vec3(MAT_LR11, MAT_LG11, MAT_LB11);
    if (MATERIAL_COUNT > 12u && m == 12u) return vec3(MAT_LR12, MAT_LG12, MAT_LB12);
    if (MATERIAL_COUNT > 13u && m == 13u) return vec3(MAT_LR13, MAT_LG13, MAT_LB13);
    if (MATERIAL_COUNT > 14u && m == 14u) return vec3(MAT_LR14, MAT_LG14, MAT_LB14);
    if (MATERIAL_COUNT > 15u && m == 15u) return vec3(MAT_LR15, MAT_LG15, MAT_LB15);
    return vec3(1.0, 0.0, 1.0);
}

uint hash_u(uint x) {
    x ^= x >> 16; x *= 0x7feb352du;
    x ^= x >> 15; x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}
uint hash3u(ivec3 p) { return hash_u(uint(p.x) * 73856093u ^ hash_u(uint(p.y) * 19349663u ^ hash_u(uint(p.z) * 83492791u))); }
float hash3(ivec3 p) { return float(hash3u(p) & 0xffffffu) / 16777215.0; }
vec3 hash33(ivec3 p) {
    uint h = hash3u(p);
    return vec3(float(h & 1023u), float((h >> 10) & 1023u), float((h >> 20) & 1023u)) / 1023.0;
}

// Worley noise: returns F2 - F1, small along cell borders (used for crack lines).
float worley_edge(vec3 p) {
    ivec3 c = ivec3(floor(p));
    float f1 = 1e9, f2 = 1e9;
    for (int z = -1; z <= 1; ++z)
        for (int y = -1; y <= 1; ++y)
            for (int x = -1; x <= 1; ++x) {
                ivec3 q = c + ivec3(x, y, z);
                vec3 fp = vec3(q) + hash33(q);
                float d = distance(p, fp);
                if (d < f1) { f2 = f1; f1 = d; }
                else if (d < f2) f2 = d;
            }
    return f2 - f1;
}

// Lab ramps avoid the reserved fire (orange/white) and water (blue) colours as far as a
// readable ramp allows: green (low) -> yellow -> red (at strength) -> magenta (over).
// Green -> yellow at t = 0.5 -> red at t = 1.
vec3 ramp3(float t) {
    if (t < 0.5) return mix(vec3(0.10, 0.45, 0.15), vec3(0.85, 0.85, 0.10), t / 0.5);
    return mix(vec3(0.85, 0.85, 0.10), vec3(0.80, 0.10, 0.10), (t - 0.5) / 0.5);
}
// Load as a fraction of strength. Square-root scale so low loads still show:
// 6% of strength is yellow-green, 25% yellow, 56% orange, 100% red; magenta over strength.
vec3 load_ramp(float u) {
    if (u >= 1.0) return vec3(0.85, 0.10, 0.85);
    return ramp3(sqrt(max(u, 0.0)));
}
vec3 health_ramp(float h) { return ramp3(clamp(1.0 - h, 0.0, 1.0)); }
