#pragma once
#include "sim/world.h"

// Boom Room's levels, built from the game's materials (game/materials.h).

// The M1 test room (docs/design.md §12, M1): concrete slab and walls, glass windows,
// steel lintel and roof beams, wood roof deck. Needs a world of at least 108 x 36 x 108 voxels.
void build_m1_room(World& w);
