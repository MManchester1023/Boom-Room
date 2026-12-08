# Playtest notes

Each round is a table. Notes are logged here first and only built on request.

<!-- Template for a new round:

## Round N — YYYY-MM-DD (build / version)

| # | Note | Current state from the code | Proposed fix | Needs from owner |
|---|---|---|---|---|
| 1 |  |  |  |  |

-->

## Round 1 — 2026-12-08 (M1, commit 469438f)

| # | Note | Current state from the code | Proposed fix | Needs from owner |
|---|---|---|---|---|
| 1 | Load needs looking at: a room this chewed up would not stand, let alone show almost no load. | Every voxel is glued to all six neighbours through shared FEM nodes, so what's left acts as one cast shell: a thin neck can carry tension and bending, and the roof is rigidly fixed to the walls. Loads are self-weight only (a one-storey room puts roughly 0.1–0.5 MPa in the walls; estimate, not measured) against concrete at 3 MPa tension and 30 MPa compression, and steel at 250 MPa never fails, so the beams tie things together. The solve is linear and static: no buckling of thin slivers and no shock when a support suddenly goes. The values come from `material.cpp` (my guesses) and `fem.cpp` (`compute_stress`). | Pick one or more: **A** weak joints: faces between different materials, or between wall and roof, get a much lower tensile and shear strength than solid material and fail first (biggest change: needs per-face stress). **B** realistic "cracked plain concrete": cut concrete's tensile strength to about a tenth (quick, a numbers change). **C** slenderness: thin compressed pieces lose strength with height-to-thickness, a stand-in for buckling (medium). **D** shock factor: right after something fails, load is doubled for the next check (small). Suggest **B + D** first, then **A** if it still holds up too well. | **Built B + D (Mat's pick):** concrete tension 3 → 1.5 MPa (a tenth, 0.3 MPa, brought the undamaged room down at the wall tops: 363 voxels over strength); shock doubles each voxel's load increase on the first check after a failure. Room with both side walls gone now falls (it stood before). A and C still open. Re-test. |
| 2 | The load view shows nearly the whole wreck as flat green ("perfect structural rigidity"). | The load ramp in `shaders/common.glsl` is linear: green at 0 to yellow at 50% of strength, red at 100%. Most of the room sits at 1–30% of strength (the top is 37%), so it all looks the same green. | Use a log scale (for example 1%, 10%, 100% as green, yellow, red) or show stress in MPa with a legend, so low load still shows where it flows. | **Built:** low end stretched (square-root scale), Mat's pick. |
| 3 | It only started to fall once every connecting piece was broken. | Same root cause as #1. Pieces fall only when the ground check finds no face connection left (`Simulation::rebuild_topology`). Load failure exists, but with every voxel fully bonded the last few connecting voxels stay under strength, so in practice you have to cut through by hand. | Fixed by whatever is picked for #1. A and C in particular make thin necks fail on their own. A test to go with it: cut a wall down to a thin neck and check that it fails under load before the last voxel is removed. | Same as #1. Re-test after B + D. |

## Round 2 — 2026-12-08 (GPU solve, commit 88c6db3)

| # | Note | Current state from the code | Proposed fix | Needs from owner |
|---|---|---|---|---|
| 1 | Things are falling upward, including the floor. | Falling pieces can only move down in the sim (`update_chunks` moves each one voxel lower), so the up movement is probably what the screen shows of something else going wrong: with the in-app 8 ms solve budget, the GPU solve goes bad. Headless probe (room with three walls cut, 8 ms budget): the GPU run ends with peak load 94x strength, solves hitting the 400-iteration cap, the floor layer (y = 0) and all wood and steel lost; the CPU run with the same budget levels off at ~2,580 failed voxels. With no budget (self-test and scenario runs before the push) GPU and CPU matched, so the bug is in a solve that is cut off by the budget and picked up again next tick. Likely causes, not yet confirmed: the GPU's done/breakdown flag or iteration count kept from the cut-off solve; displacements not copied back before the mesh is rebuilt; or the checkpoint logic reading stale GPU residuals. Why it looks like upward motion on screen is not explained yet. | Find which of these it is with the probe, fix it, and add a sim test that runs a collapse with an 8 ms budget on GPU and CPU and compares failed voxels and the floor. Until then, setting `BOOM_CPU_SOLVE=1` before starting the app uses the CPU solve. | Go-ahead to fix |
