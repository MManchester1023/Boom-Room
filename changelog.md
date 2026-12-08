# Changelog

Newest first. ✔ #N marks a finished STATUS item.

## 2026-12-08
- #10 (first pass, still open) Load-path solver about 3–4x faster with the same results: coarse multigrid levels now use the exact Galerkin product of their children (full, uniform cells keep a shared stiffness), Chebyshev smoothing instead of damped Jacobi, thread-pool workers spin briefly between jobs instead of sleeping, and the sim checks its time budget after every iteration instead of every 16. Solver tolerance 1e-4 → 1e-3: stress differs from a 1e-8 solve by at most 0.002% of strength, and collapse results were identical at 1e-3, 1e-4 and 1e-6. Undamaged room: 860 → ~250 ms, 69 → 38 iterations; re-solve per failure wave 0.6–1.5 s → ~0.1–0.35 s. Still far over the 1.5 ms budget.
- Mat confirmed concrete tensile strength 1.5 MPa; noted in `material.cpp`.
- ✔ #12 (B + D) Concrete tensile strength 3 → 1.5 MPa: a tenth (0.3 MPa) overloaded 363 voxels at the tops of the undamaged room's walls, so 1.5 is the lowest round value that keeps it standing (max load 74% of strength). Shock: on the first stress check after voxels fail, each voxel's increase in load counts double (`Tuning::shockFactor` 2, a guess). With both side walls removed the roof now falls; before, it stood. Weak joints (A) and slenderness (C) are not built.
- ✔ #13 Load view: square-root colour scale, so 6% of strength is yellow-green, 25% yellow, 56% orange and 100% red. The health view keeps its linear scale.
- Playtest round 1 logged (load model too forgiving, only falls when fully cut free; load view all green); added STATUS #12 and #13.
- ✔ #3 M1 destruction core: C++/Vulkan app (`build/boomroom.exe`) with one room of concrete, steel, wood and glass; voxel FEM load-path solver (multigrid-preconditioned CG on its own thread); voxels fail when stress exceeds strength (Rankine for brittle, von Mises for steel), all overloaded voxels per wave; unsupported pieces fall and land; damage tool with health and Worley cracks; ImGui lab overlay with load, health and material views and frame timings. 7 sim tests pass; `--selftest` checks renders and a one-wall collapse (32 pieces fall and land). Material strengths, the 400-iteration cap and the 8 ms tick budget are guesses. Added #9 (look it over), #10 (solver speed), #11 (debris).
- ✔ #8 Vulkan SDK 1.4.363.1 checked: glslc compiles and spirv-val passes a compute shader; gcc builds and links a test against vulkan-1; validation layer loads; RX 6650 XT reports Vulkan 1.4.315.
- ✔ #1 Tech stack decided: C++20 + Vulkan + SDL3 + Dear ImGui + VMA, CMake + gcc; recorded as design.md §13.5 (Open Questions moved to §13.6). Added #8: install the Vulkan SDK.
- ✔ #2 Remote added (github.com/MManchester1023/Boom-Room) and first push.
- Repo set up (git, `.gitignore`); Mat's original CLAUDE.md, agents.md and design.md committed unchanged as "Owner's edits".
- CLAUDE.md and agents.md: removed the leftover `rt.c` / sprite / item-model rules from another project; agents.md now lists voxel-project work and uses scripted checks instead of screenshots for review.
- design.md v0.2: fixed contradictions — seven v1 materials everywhere, voxel size 10 cm in §15, no vehicles in the vision, town block is a goal-free sandbox in v1, water basin marked v2, brick removed (not a v1 material), scenario recorder milestone tied to the §13.5 decision, budget warnings go to a lab log, added thermal conductivity to the material table and temperature to the voxel definition.
- Added STATUS.md, changelog.md, playtestnotes.md and CREDITS.md.
