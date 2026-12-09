# guard hook

Rewrite of the lost `~/.claude/guard.py`, rebuilt from the rules in `CLAUDE.md` (the original may have had
other rules). It is installed and live as of 2026-12-08.

- Script: `C:\Users\multi\.claude\guard.py` (Python 3.14, from MSYS2: `C:\msys64\ucrt64\bin\python.exe`).
- Registered in `C:\Users\multi\.claude\settings.json` as a `PreToolUse` hook, matcher `.*`:
  `C:\msys64\ucrt64\bin\python.exe -I C:\Users\multi\.claude\guard.py`
- Blocks (exit 2):
  1. Screenshots: any tool with "screenshot" in its name, and any computer/browser tool or batch using the
     `screenshot` or `zoom` action.
  2. Force-pushes: `git push` with `--force`, `--force-with-lease`, `--force-if-includes`, a short flag
     containing `f`, or a `+refspec`. Allowed only while `~\.claude\allow-force-push` exists. Mat creates that
     file; Claude never does.
- Tested: 8 sample calls (3 screenshot variants, 3 force-push variants, plain push, click) all behave as
  expected, and the live hook blocked a force-push command during setup.
- Known quirk: the check is on the command text, so even a command that merely mentions a force-push is
  blocked. A standalone `-f` after `git ... push` is also caught.
- Python is not on the system PATH; the hook uses the full path. Tools on PATH per command are
  `C:\msys64\ucrt64\bin` and `C:\Program Files\Git\cmd`.
