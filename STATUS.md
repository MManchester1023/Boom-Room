# STATUS

Open items, most important first. Numbers are stable IDs, not ranks. Finished items move to `changelog.md` (✔ #N).

| # | Item | Needs from owner |
|---|---|---|
| 9 | Look over M1 in the app (`build/boomroom.exe`): cracks, art look, lab overlay views, controls, collapse feel. Only checked by scripts so far. | Playtest |
| 14 | If the room still holds up too well after B + D: weak joints (A) or slenderness (C), from playtest round 1. | Re-test, then pick |
| 10 | Load-path solver still over budget. After two passes (2026-12-08): re-solves that settle which voxels fail stop early (one-wall collapse self-test 31 → 22 s), but big cascades still take 300–400 iterations (~1 s), the undamaged room solves in ~0.25 s, and every landing debris piece triggers a re-solve; target 1.5 ms per frame (§13.2). Windowed local re-solves were tried and did not help (data in changelog). In progress: GPU compute solve (Mat's yes 2026-12-08, §13.5 updated). After that: update the multigrid levels in place instead of rebuilding them. | — |
| 11 | Falling pieces drop straight down as blocks, without rotation, and do no damage when they land. Rigid-body debris and impact damage are M2 work. | Nothing yet |
| 4 | Palette clash: glass is "cool blue-green" (§16.2) but blues are reserved for water. Pick a glass colour or narrow the water reservation. | Decision |
| 5 | Palette has no colours for dirt, rock and fuel (§16.2). | Decision or OK to propose |
| 6 | Set tolerances and expected values for the validation tests (§11, §6.9, §7.10, §17.4). Needed by M2. | Review proposals later |
| 7 | Replay decision (§13.6): exact cross-machine replay or close match. Needed before the scenario recorder (M5). On hold. | Decision (later) |
