#pragma once
#include <cstdint>
#include <vector>

#include "sim/world.h"

// Weak-link pre-check (STATUS #10). Before the finite-element solve, ask a cheaper question:
// can the weight of every grounded voxel reach the ground through the strength of the faces
// between voxels at all? Each face carries a limited force in each direction (compression
// downward is huge, tension upward and shear sideways are limited by the material), and each
// voxel injects its own weight. If the maximum flow to the ground is smaller than the total
// weight, a part of the structure hangs by connections that cannot hold it, whatever the
// stiffness: the finite elements would only find that out after hundreds of iterations on a
// near-mechanism. This is a necessary condition only (it knows nothing of bending), so it
// never fails anything the solid mechanics would keep; the solver still checks the rest.
struct WeakLinkResult {
    std::vector<uint32_t> fail;   // voxels on the unsupported side of the cut, next to the weak link
    size_t unsupported = 0;       // voxels in the unsupported part
    double flowRatio = 1;         // carried weight / total weight
};

// `grounded`: per voxel, nonzero = part of the structure connected to the ground.
void find_weak_links(const World& w, const std::vector<uint8_t>& grounded, WeakLinkResult& out);
