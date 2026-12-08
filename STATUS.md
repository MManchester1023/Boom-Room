# STATUS

Open items, most important first. Finished items move to `changelog.md` (✔ #N).

| # | Item | Needs from owner |
|---|---|---|
| 1 | Pick the tech stack for the game: language, renderer (no 3D engines, so a custom voxel renderer), windowing, build system. Blocks all M1 work. | Decision |
| 2 | Add a git remote (e.g. a GitHub repo) so work can be pushed. `gh` is not installed on this machine. | Create the remote, give the URL |
| 3 | M1 — Destruction core: one room with wood, glass, concrete and steel; load-path collapse; health and visible cracks; lab overlay showing load and health. | Go-ahead once #1 is decided |
| 4 | Palette clash: glass is "cool blue-green" (§16.2) but blues are reserved for water. Pick a glass colour or narrow the water reservation. | Decision |
| 5 | Palette has no colours for dirt, rock and fuel (§16.2). | Decision or OK to propose |
| 6 | Set tolerances and expected values for the validation tests (§11, §6.9, §7.10, §17.4). Needed by M2. | Review proposals later |
| 7 | Replay decision (§13.5): exact cross-machine replay or close match. Needed before the scenario recorder (M5). On hold. | Decision (later) |
