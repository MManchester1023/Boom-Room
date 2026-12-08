# STATUS

Open items, most important first. Numbers are stable IDs, not ranks. Finished items move to `changelog.md` (✔ #N).

| # | Item | Needs from owner |
|---|---|---|
| 9 | Look over M1 in the app (`build/boomroom.exe`): cracks, art look, lab overlay views, controls, collapse feel. Only checked by scripts so far. | Playtest |
| 14 | If the room still holds up too well after B + D: weak joints (A) or slenderness (C), from playtest round 1. | Re-test, then pick |
| 10 | Load-path solver too slow for the budget: a full re-solve after each failure wave takes 0.6–1.5 s (up to 4 s on a near-collapse, capped at 400 iterations) against 1.5 ms per frame (§13.2). Collapses play out over seconds instead of instantly. Ideas: reuse multigrid levels between waves, solve only near the change, coarser sim grid. | Nothing yet |
| 11 | Falling pieces drop straight down as blocks, without rotation, and do no damage when they land. Rigid-body debris and impact damage are M2 work. | Nothing yet |
| 4 | Palette clash: glass is "cool blue-green" (§16.2) but blues are reserved for water. Pick a glass colour or narrow the water reservation. | Decision |
| 5 | Palette has no colours for dirt, rock and fuel (§16.2). | Decision or OK to propose |
| 6 | Set tolerances and expected values for the validation tests (§11, §6.9, §7.10, §17.4). Needed by M2. | Review proposals later |
| 7 | Replay decision (§13.6): exact cross-machine replay or close match. Needed before the scenario recorder (M5). On hold. | Decision (later) |
