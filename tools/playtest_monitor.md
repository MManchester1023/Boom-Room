# Playtest monitor
Run `powershell -ExecutionPolicy Bypass -File tools\playtest_monitor.ps1` to play with logging; the summary prints when you close the game. Logs: `tools\playtest_logs\` (git-ignore it).
`-Summarize <log>` re-summarizes an old log; the result is also saved as `<log>.summary.txt`.
An event starts when voxels begin to fail and ends after 2 s with no new failures and nothing falling. Pressing R closes the open event.
- **duration**: first to last activity (s). **failed**: voxels failed in the event.
- **bursts**: 100 ms log lines in which `failed` rose. **longest pause**: biggest gap between bursts (s).
- **peak falling / debris**: most falling pieces / rigid pieces drawn at once.
- **worst frame**: longest frame (ms). **stutter**: share of 100 ms lines with a worst frame over 33 ms.
- **stiff_updates / rebuilds**: solver work done during the event.
- **sim busy while falling**: the sim thread's tick time divided by wall time per 100 ms line (`sim_busy_pct`, 12th log column; can exceed 100), shown as median and 90th percentile over the event's lines with pieces falling. Only printed for logs that have the column. `tick_ms` is only the last tick before each line, so it is not a good measure of sim load (STATUS #33).
Session line: total time, lines, events, resets, worst frame, overall stutter.
