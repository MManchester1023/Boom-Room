#pragma once
#include <cstdint>

#include "sim/material.h"

// Boom Room's materials (ids stored per voxel; 0 is air, from the engine).
enum GameMaterial : uint8_t {
    MAT_CONCRETE = 1,
    MAT_STEEL = 2,
    MAT_WOOD = 3,
    MAT_GLASS = 4,
    MAT_COUNT
};

// Registers the table below with the engine. Call once at start-up, before creating a
// Simulation or a Renderer.
void register_game_materials();
