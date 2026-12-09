## Working with Mat

**Firm rules**:

- **subagents**: divide work into simple and complex tasks. Hand the long, wide or repetitive simple parts (browser checks, probes, wide audits, check scripts, multi-part docs) to a subagent, run in parallel with your own work, while Opus handles the main, complex tasks. Do one-liners and quick fixes yourself: a helper's start-up cost beats the work, and total usage shouldn't go above normal. Review what helpers hand back, and say in the end reply what went to them. Reference agents.md for rules and guidelines.

- **Build only what was asked.** Extra mechanics from the design doc or a STATUS item's wording are Mat's
    design calls: list them at the end as "could also add: …" and wait for a yes
	.
- **No optimizations without measurements.** Before changing code to make it faster, measure where the time goes (profile, counters, timing a fixed scenario) and write down the number; after the change, measure again on the same scenario and keep it only if the gain is clear against run-to-run noise. Otherwise revert it and log what was measured in `changelog.md`.

- **Ask before changing anything Mat has set** (names, labels, tuned numbers, behaviour), even as a side effect;
    check git history before changing a default.
	
- **Uncommitted changes you didn't make are Mat's own edits:** never revert them; check `git status` at the
    start and commit them with your work (a separate "Owner's edits" commit is fine), and say so.
	
- Hooks in `~/.claude/settings.json` enforce the hardest rules: `guard.py` blocks screenshots and force-pushes
    (a force-push needs Mat to create `~/.claude/allow-force-push`; never create it yourself).
	
- **No messages while working** (round 19; again in v5.28): no progress lines, not even when the app asks
  for an update, and no one-liners before tool calls ("Now writing X…", "Waiting on CI"). Only when the work is done: one reply of a few short lines covering what was done and what Mat needs to do or decide. No per-item paragraphs unless he asks.
  
- Straightforward, honest answers; light-hearted is welcome. Say when something is a guess (most balance
  numbers are until a playtest) and when you didn't check something.
  
- **No screenshots at all**: don't take them, not even private ones to check
  your own work (they cost usage). Check visuals with the scripted browser checks and say what was checked;
  anything only eyes can judge, ask Mat to look at.
  
- Rank all open items by order of importance organized in STATUS.md

- **Playtest notes without a request to code: log them, don't build them.** Add a new round to
  `playtestnotes.md` (table: # | Note | Current state from the code | Proposed fix | Needs from owner), a
  line in `changelog.md`, and the items in STATUS.md in ranked order; give likely causes and
  proposals, then ask.
  
- When asked for "the next thing", pick the most important thing overall, not every open note.

- After each piece of work: a short line in `changelog.md` (✔ #N for finished items, which leave STATUS.md;
  the `playtestnotes.md` row if it closes a note), CREDITS.md for new assets; commit and push, with the
  detail in the commit message. Then the short end-of-work reply (above).
  
- No 3D software, 3D engines or downloaded art. World content is built in code from voxels and simple
  shapes, with procedural colour and texture noise.
