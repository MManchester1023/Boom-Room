# STATUS

Open items, most important first. Numbers are stable IDs, not ranks. Finished items move to `changelog.md` (✔ #N).

| # | Item | Needs from owner |
|---|---|---|
| 10 | Load-path solver still over budget (target 1.5 ms per frame, §13.2). After four passes (2026-12-08), measured on the room collapse (~70 solves, ~7,600 iterations, ~9 s unbudgeted): an iteration is ~1.0 ms on the GPU, a mesh rebuild ~22 ms (upload ~6, Galerkin ~5, power iteration ~4, mesh ~4, coarse levels ~2). The big cost is 10 of the 71 solves hit the 400-iteration cap (about half of all iterations): a piece hanging by a few weak links is nearly a mechanism, the residual runs to 10²–10³ times the load, and the overloaded set keeps changing, so the early stop never fires. Not a precision or warm-start problem (the CPU solver does the same; a cold start was re-tested and did not help). Built (a) and (b) as the fifth pass (see changelog): about 23% faster collapses on average, same end states. What is left: the capped solves are still about half the iterations; (c) engineering only, about 25% on the iteration: a node-centric matvec kernel on the GPU, update multigrid levels in place; or lower the 400 cap (changes results). Even so, big cascades will take seconds, not one frame. | Look at the collapse in the app; then pick (c), cap, or leave #10 |
| 11 | Falling pieces drop straight down as blocks, without rotation, and do no damage when they land. Rigid-body debris and impact damage are M2 work. | Nothing yet |
| 4 | Palette clash: glass is "cool blue-green" (§16.2) but blues are reserved for water. Pick a glass colour or narrow the water reservation. | Decision |
| 5 | Palette has no colours for dirt, rock and fuel (§16.2). | Decision or OK to propose |
| 6 | Set tolerances and expected values for the validation tests (§11, §6.9, §7.10, §17.4). Needed by M2. | Review proposals later |
| 7 | Replay decision (§13.6): exact cross-machine replay or close match. Needed before the scenario recorder (M5). On hold. | Decision (later) |
