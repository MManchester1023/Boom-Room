# STATUS

Open items, most important first. Numbers are stable IDs, not ranks. Finished items move to `changelog.md` (✔ #N).

| # | Item | Needs from owner |
|---|---|---|
| 9 | Look over M1 in the app (`build/boomroom.exe`): cracks, art look, lab overlay views, controls, collapse feel. Only checked by scripts so far. | Playtest |
| 14 | If the room still holds up too well after B + D: weak joints (A) or slenderness (C), from playtest round 1. | Re-test, then pick |
| 10 | Load-path solver still over budget. After the first pass (2026-12-08) a re-solve after a failure wave takes about 0.1–0.35 s (up to ~1 s when the structure is about to give way, where the 400-iteration cap is hit), and the undamaged room solves in ~0.25 s, against 1.5 ms per frame (§13.2). Every landing debris piece also triggers a re-solve. Next options, biggest first: run the solver on the GPU as a compute shader (changes the §13.5 "CPU sim" decision); re-solve only near the change; update the multigrid levels in place instead of rebuilding them. | Pick a direction (GPU solve needs a yes) |
| 11 | Falling pieces drop straight down as blocks, without rotation, and do no damage when they land. Rigid-body debris and impact damage are M2 work. | Nothing yet |
| 4 | Palette clash: glass is "cool blue-green" (§16.2) but blues are reserved for water. Pick a glass colour or narrow the water reservation. | Decision |
| 5 | Palette has no colours for dirt, rock and fuel (§16.2). | Decision or OK to propose |
| 6 | Set tolerances and expected values for the validation tests (§11, §6.9, §7.10, §17.4). Needed by M2. | Review proposals later |
| 7 | Replay decision (§13.6): exact cross-machine replay or close match. Needed before the scenario recorder (M5). On hold. | Decision (later) |
