# STATUS

Open items, most important first. Numbers are stable IDs, not ranks. Finished items move to `changelog.md` (✔ #N).

| # | Item | Needs from owner |
|---|---|---|
| 11 | Rotating debris is built (changelog, 2026-12-08): small pieces tumble as rigid bodies; pieces over the size caps still fall straight down inside the grid. Not built: pieces pass through each other in flight, no initial spin from where a piece broke off (spin comes only from landing), glass in a tumbling piece draws opaque, fragments/particles (§5.5). Impact damage and tumbling values are guesses. | Look at a collapse in the app; say which of the not-built items you want |
| 6 | Set tolerances and expected values for the validation tests (§11, §6.9, §7.10, §17.4). Needed by M2. | Review proposals later |
| 10 | Load-path solver still over budget (target 1.5 ms per frame, §13.2). After four passes (2026-12-08), measured on the room collapse (~70 solves, ~7,600 iterations, ~9 s unbudgeted): an iteration is ~1.0 ms on the GPU, a mesh rebuild ~22 ms (upload ~6, Galerkin ~5, power iteration ~4, mesh ~4, coarse levels ~2). The big cost is 10 of the 71 solves hit the 400-iteration cap (about half of all iterations): a piece hanging by a few weak links is nearly a mechanism, the residual runs to 10²–10³ times the load, and the overloaded set keeps changing, so the early stop never fires. Not a precision or warm-start problem (the CPU solver does the same; a cold start was re-tested and did not help). Built (a) and (b) as the fifth pass (see changelog): about 23% faster collapses on average, same end states. Ideas 2 (weak-link max-flow) and 3 (local window re-solve) are built but off, neither helped yet (changelog 2026-12-09). (c) was measured on 2026-12-09 and gave nothing (changelog): the 350 us coarse-level solve is 30% of an iteration but cheaper versions cost more outer iterations; a fused matvec gave ~5%, within noise. What is left: the capped solves are still about half the iterations. Mat ruled out lowering the 400 cap (2026-12-09): it could make collapses look clunky. Even so, big cascades will take seconds, not one frame. | Parked by Mat 2026-12-08 (recheck after M2 debris); no option left that he wants |
| 7 | Replay decision (§13.6): exact cross-machine replay or close match. Needed before the scenario recorder (M5). On hold. | Decision (later) |



