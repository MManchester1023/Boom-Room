# guard hook

`C:\Users\multi\.claude\guard.py` (Python 3.14 from MSYS2: `C:\msys64\ucrt64\bin\python.exe`; Python is not
on the system PATH, so the hook uses the full path). Fixed and reinstalled 2026-12-09.

## What it does

1. **Read gate**: until every CLAUDE.md that applies (`~/.claude/CLAUDE.md`, `<project>/CLAUDE.md`,
   `<project>/.claude/CLAUDE.md`, whichever exist) has been read with the Read tool, every other tool call is
   blocked. Reads are recorded by file content, so a helper in a worktree with the same CLAUDE.md is covered.
   Editing CLAUDE.md makes it unread again.
2. **Force-pushes** (`--force`, `--force-with-lease`, `--force-if-includes`, a short flag containing `f` such
   as `-fu`, or a `+refspec`) are blocked unless `~/.claude/allow-force-push` exists. Mat creates that; Claude
   never does.

Not blocked: work in the main agent (Mat dropped the "main agent orchestrates only" rule on 2026-12-09;
CLAUDE.md says to work alongside helpers), and screenshots (CLAUDE.md 2026-12-09 lets Claude take them for its
own checks, just not post them in chat). If the guard itself crashes it lets the call through (fail open) and prints
"guard: internal error", so a bug can never lock a session.

## Where things go

- Script: `C:\Users\multi\.claude\guard.py`. Any path works; this is where `settings.json` points.
- Registration: `C:\Users\multi\.claude\settings.json` (user settings, so it applies to every project).
- Claude Code loads hooks at start-up: restart it after changing either file.
- Backup copy: `Documents\Claude Files\guard.py (backup).py`.

## Registration (`C:\Users\multi\.claude\settings.json`)

Both entries are needed. Without the PostToolUse one, reading CLAUDE.md is never recorded and every tool
stays blocked.

```json
"hooks": {
  "PreToolUse":  [{ "matcher": ".*",   "hooks": [{ "type": "command",
    "command": "C:\\msys64\\ucrt64\\bin\\python.exe -I C:\\Users\\multi\\.claude\\guard.py" }] }],
  "PostToolUse": [{ "matcher": "Read", "hooks": [{ "type": "command",
    "command": "C:\\msys64\\ucrt64\\bin\\python.exe -I C:\\Users\\multi\\.claude\\guard.py" }] }]
}
```

State lives in `~/.claude/claude-md-read/<session>.json` (contents read). Deleting it resets the read
gate for that session.

## Checked

20 sample calls run against the installed script (2026-12-09, after the ack gate was removed), all as
expected: blocked before the read, free right after it (main agent and a worktree helper), a path in another
case/slash style, force-push variants with and without the bypass, screenshots allowed, an edited CLAUDE.md,
bad input. Seen live in the desktop app: the read gate blocked until CLAUDE.md was read. Not checked: whether a
helper's hook input carries the same `session_id` as the main session (if not, each helper has to read
CLAUDE.md itself, which the block message tells it to do).

## History

- 2026-12-08: rewritten after the original was lost (screenshot and force-push blocks only).
- 2026-12-09: Mat added the read, ack and main-agent gates. That version had a stray `}` and no
  `MAIN_AGENT_OK` list, so Python failed to start it and every call went through unchecked; the force-push and
  screenshot code was also missing and PostToolUse was not registered. Fixed as above; the screenshot block was
  left out to match the new CLAUDE.md. Later the same day Mat dropped the main-agent rule.
- 2026-12-09: ack gate removed (Mat). Live in the desktop app it never passed: the session transcript keeps only
  each turn's final reply, so an ack written mid-turn (before a tool call) was never there to find.
