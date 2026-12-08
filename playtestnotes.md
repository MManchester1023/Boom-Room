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
