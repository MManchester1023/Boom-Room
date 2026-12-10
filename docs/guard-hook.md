# guard hook

`C:\Users\multi\.claude\guard.py` (Python 3.14 from MSYS2: `C:\msys64\ucrt64\bin\python.exe`; Python is not
on the system PATH, so the hook uses the full path). Fixed and reinstalled 2026-12-09.

## What it does

1. **Read gate**: until every CLAUDE.md that applies (`~/.claude/CLAUDE.md`, `<project>/CLAUDE.md`,
   `<project>/.claude/CLAUDE.md`, whichever exist) has been read with the Read tool, every other tool call is
   blocked. Reads are recorded by file content, so a helper in a worktree with the same CLAUDE.md is covered.
   Editing CLAUDE.md makes it unread again.
2. **Ack gate**: after the read, tool calls stay blocked until Claude writes one line
   `CLAUDE.md ack <token>: <summary>` in a reply. The token is a fingerprint of the CLAUDE.md contents.
3. **Force-pushes** (`--force`, `--force-with-lease`, `--force-if-includes`, a short flag containing `f` such
   as `-fu`, or a `+refspec`) are blocked unless `~/.claude/allow-force-push` exists. Mat creates that; Claude
   never does.
4. **Main agent orchestrates only**: outside a subagent, only orchestration tools are allowed (Agent,
   SendMessage, task tools, AskUserQuestion, ToolSearch, Skill, plan mode, and the app's turn/session/view
   tools). Everything else must go through a subagent. Bypass: `~/.claude/allow-main-agent-work` (Mat creates
   it, never Claude).

Screenshots are no longer blocked: CLAUDE.md (2026-12-09) lets Claude take them for its own checks, just not
post them in chat. If the guard itself crashes it lets the call through (fail open) and prints
"guard: internal error", so a bug can never lock a session.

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

State lives in `~/.claude/claude-md-read/<session>.json` (contents read, tokens acked). Deleting it resets
the gates for that session.

## Checked

21 sample calls run against the script standalone (2026-12-09), all as expected: the gates in order, an ack in
a user message not counting, a path in another case/slash style, a worktree helper, force-push variants with and
without the bypass, screenshots allowed, an edited CLAUDE.md, bad input. Not checked live: whether a helper's
hook input carries the same `session_id` and `transcript_path` as the main session (if not, each helper has to
read and ack CLAUDE.md itself, which the gates' messages tell it to do).

## History

- 2026-12-08: rewritten after the original was lost (screenshot and force-push blocks only).
- 2026-12-09: Mat added the read, ack and main-agent gates. That version had a stray `}` and no
  `MAIN_AGENT_OK` list, so Python failed to start it and every call went through unchecked; the force-push and
  screenshot code was also missing and PostToolUse was not registered. Fixed as above; the screenshot block was
  left out to match the new CLAUDE.md.
