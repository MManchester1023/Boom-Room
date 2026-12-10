// Shared helpers for the voxel ray marcher.

const uint MAT_AIR = 0u, MAT_CONCRETE = 1u, MAT_STEEL = 2u, MAT_WOOD = 3u, MAT_GLASS = 4u;
// Voxel flags byte (Snapshot::voxels bits 24-31). Must match Simulation::kFlagHidden.
const uint FLAG_HIDDEN = 2u;

// Must match src/sim/material.cpp baseColor (linear RGB).
vec3 material_color(uint m) {
    if (m == MAT_CONCRETE) return vec3(0.50, 0.50, 0.48);
    if (m == MAT_STEEL) return vec3(0.36, 0.38, 0.40);
    if (m == MAT_WOOD) return vec3(0.55, 0.36, 0.20);
    if (m == MAT_GLASS) return vec3(0.55, 0.75, 0.70);
    return vec3(1.0, 0.0, 1.0);
}

// Flat id colours for the lab "material" view; distinct from the load/health ramps.
vec3 material_id_color(uint m) {
    if (m == MAT_CONCRETE) return vec3(0.60, 0.60, 0.60);
    if (m == MAT_STEEL) return vec3(0.30, 0.30, 0.45);
    if (m == MAT_WOOD) return vec3(0.65, 0.45, 0.20);
    if (m == MAT_GLASS) return vec3(0.40, 0.80, 0.75);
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
