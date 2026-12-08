# STATUS

Open items, most important first. Numbers are stable IDs, not ranks. Finished items move to `changelog.md` (✔ #N).

| # | Item | Needs from owner |
|---|---|---|
| 15 | Floor fails in collapses (playtest round 2 #1). Not a GPU bug: the CPU does the same; landed debris joins the structure and loads the 2-voxel floor slab past 1.5 MPa tension. "Falling upward" not reproduced in the sim. Options in playtestnotes round 2 #1b. | Pick a fix (a–d); describe the upward motion |
| 9 | Look over M1 in the app (`build/boomroom.exe`): cracks, art look, lab overlay views, controls, collapse feel. Only checked by scripts so far. | Playtest |
| 14 | If the room still holds up too well after B + D: weak joints (A) or slenderness (C), from playtest round 1. | Re-test, then pick |
| 10 | Load-path solver still over budget. After three passes (2026-12-08): re-solves stop once the failing set is settled, and the CG solve runs on the GPU (~2.5–3x the CPU under load, ~1.5 ms GPU time per iteration), but big cascades still take 300–400 iterations (~0.5–1 s), and every landing debris piece triggers a re-solve; target 1.5 ms per frame (§13.2). Windowed local re-solves were tried and did not help. Next: rebuilding and uploading the levels after each wave now costs ~80 ms (CPU build + upload), so update the multigrid levels in place; then the coarsest-level solve (~40% of GPU time). | — |
| 11 | Falling pieces drop straight down as blocks, without rotation, and do no damage when they land. Rigid-body debris and impact damage are M2 work. | Nothing yet |
| 4 | Palette clash: glass is "cool blue-green" (§16.2) but blues are reserved for water. Pick a glass colour or narrow the water reservation. | Decision |
| 5 | Palette has no colours for dirt, rock and fuel (§16.2). | Decision or OK to propose |
| 6 | Set tolerances and expected values for the validation tests (§11, §6.9, §7.10, §17.4). Needed by M2. | Review proposals later |
| 7 | Replay decision (§13.6): exact cross-machine replay or close match. Needed before the scenario recorder (M5). On hold. | Decision (later) |
