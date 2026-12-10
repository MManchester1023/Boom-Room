## Working with Mat

General rules for any project. Project-specific rules go in a section at the end ("This project").

**Firm rules**:

- **docs folder**: all important project documents live in `docs/`. In a new project, create what is missing
  on first use: `STATUS.md` (open items, ranked), `completed.md` (finished items), `changelog.md` (newest
  first), `CREDITS.md` (assets, libraries, tools with source and licence), `agents.md` (copy from
  Mat's template), plus the design doc and `playtestnotes.md` for games. `CLAUDE.md` stays at the root.

- **subagents**: divide work with subagent swarms while you work alongside them. Total usage shouldn't go
  above normal. Review what helpers hand back, and say in the end reply what went to them. Reference
  @docs/agents.md for rules and guidelines.

- **Build only what was asked.** Extra mechanics or features from the design doc or a STATUS item's wording
  are Mat's design calls: list them at the end as "could also add: …" and wait for a yes.

- **No optimizations without measurements.** Before changing code to make it faster, measure where the time
  goes (profile, counters, timing a fixed scenario) and write down the number; after the change, measure
  again on the same scenario and keep it only if the gain is clear against run-to-run noise. Otherwise
  revert it and log what was measured in `docs/changelog.md`.

- **Ask before changing anything Mat has set** (names, labels, tuned numbers, behaviour), even as a side
  effect; check git history before changing a default.

- **Uncommitted changes you didn't make are Mat's own edits:** note but never revert them; check
  `git status` at the start and commit them with your work (a separate "Owner's edits" commit is fine), and
  say so.

- **No messages while working**: no progress lines, not even when the app asks for an update, and no
  one-liners before tool calls ("Now writing X…", "Waiting on CI"). Only when the work is done: one reply of
  a few short lines covering what was done and what Mat needs to do or decide. No per-item paragraphs unless
  he asks.

- Straightforward, honest answers; light-hearted is welcome. Say when something is a guess (most balance
  numbers are until a playtest) and when you didn't check something.

- **No screenshots in chat**: do not post screenshots in the chat unless asked to or clearly necessary.
  You're allowed to take them for yourself.

- **Check before you commit**: build and run the project's tests (or its scripted checks) before each
  commit, and say in the end reply what ran and what was not checked.

- **New dependencies, assets or tools**: ask first, then list each in `docs/CREDITS.md` with its source and
  licence.

- **Keep engine code and game code separate** (for apps: reusable core/library code apart from
  app-specific content). Content, levels and tuning never go inside the engine.

- Rank all open items by order of importance in `docs/STATUS.md`.

- **Feedback without a request to code: log it, don't build it.** For games, add a new round to
  `docs/playtestnotes.md` (table: # | Note | Current state from the code | Proposed fix | Needs from owner);
  for other projects, add the items to `docs/STATUS.md` directly. Add a line in `docs/changelog.md` and the
  items in `docs/STATUS.md` in ranked order; give likely causes and proposals, then ask.

- When asked for "the next thing", pick the most important thing overall, not every open note.

- After each piece of work: a short line in `docs/changelog.md` (✔ #N for finished items; the
  `docs/playtestnotes.md` row if it closes a note); move the finished item from `docs/STATUS.md` to
  `docs/completed.md`; `docs/CREDITS.md` for new assets; commit and push, with the detail in the commit
  message. Then the short end-of-work reply (above).

- **Guard hook** (`~/.claude/guard.py`): before any other tool call, read this file with the Read tool and
  write the one-line `CLAUDE.md ack <token>: <summary>` it asks for. Editing CLAUDE.md asks for a new ack.

## This project

Boom Room: a voxel destruction sandbox and physics lab (C++20, Vulkan, SDL3, Dear ImGui, VMA; CMake + gcc
from MSYS2 UCRT64). Design: `docs/design.md`. Helper rules: `docs/agents.md`. Hook details: `docs/guard-hook.md`.

- **Build**: `cmake -S . -B build -G Ninja` once, then `cmake --build build` (tools on PATH per command:
  `C:\msys64\ucrt64\bin`, `C:\Program Files\Git\cmd`; Python is only at `C:\msys64\ucrt64\bin\python.exe`).
- **Check**: `build/sim_tests.exe` (all tests must pass) and, for anything visible,
  `build/boomroom.exe --selftest out.json` (renders offscreen and writes numbers).
- **Playtests**: `tools/playtest_monitor.ps1` logs a session to `tools/playtest_logs/` and prints a summary
  (`tools/playtest_monitor.md`).
- **Engine vs game**: engine is `src/engine` (`core`, `sim`, `render`, `shaders`; CMake libraries `boomsim`
  and `boomrender`), game is `src/game` (library `boomgame`: materials and levels; exe `boomroom`: main,
  camera, lab UI, self-test). The engine never includes game headers: the game registers its materials
  (`register_game_materials`) and its level (`Simulation::set_scene`) at start-up. Tests link both.
- No git identity is set on this PC: commit with `git -c user.name=Mat -c user.email=mathew.manchester97@gmail.com`.
