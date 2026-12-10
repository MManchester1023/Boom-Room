<#
Playtest monitor for Boom Room (Windows PowerShell 5.1).

Usage:
  powershell -ExecutionPolicy Bypass -File tools\playtest_monitor.ps1
      Launches build\boomroom.exe (repo root as working directory) with BOOM_LOG set to a
      timestamped file under tools\playtest_logs\, waits for exit, then prints the summary.
  powershell -ExecutionPolicy Bypass -File tools\playtest_monitor.ps1 -Summarize path\to\log.txt
      Only summarizes an existing log.

Logs folder: tools\playtest_logs\  (should be git-ignored; .gitignore is not edited here).
The summary is also written next to the log as <log>.summary.txt.

Log format: header line, then one line per 100 ms:
  t_s worst_frame_ms failed falling debris tick_ms rebuilds stiff_updates stress_checks iterations max_util [sim_busy_pct]
(sim_busy_pct is an optional 12th column; old logs have 11.)
Collapse event: starts when 'failed' rises while no event is open; ends when nothing has failed
and falling==0 for 2 s. A drop in 'failed' (room reset with R) re-baselines the counters and
closes any open event.
#>
param([string]$Summarize)

$ErrorActionPreference = 'Stop'
$inv = [System.Globalization.CultureInfo]::InvariantCulture
$root = Split-Path -Parent $PSScriptRoot

function Get-Summary([string]$logPath) {
    $out = New-Object System.Collections.ArrayList
    $rows = New-Object System.Collections.ArrayList
    $first = $true
    foreach ($ln in [System.IO.File]::ReadAllLines($logPath)) {
        $p = $ln.Trim() -split '\s+'
        if ($p.Count -lt 10) { continue }
        $d = 0.0
        if (-not [double]::TryParse($p[0], [System.Globalization.NumberStyles]::Float, $inv, [ref]$d)) { continue }
        $r = New-Object psobject -Property @{
            t = $d
            worst = [double]::Parse($p[1], $inv)
            failed = [int64]$p[2]; falling = [int64]$p[3]; debris = [int64]$p[4]
            rebuilds = [int64]$p[6]; stiff = [int64]$p[7]
        }
        # optional 12th column (sim_busy_pct); absent in old logs
        $busy = $null
        if ($p.Count -ge 12) { $bd = 0.0; if ([double]::TryParse($p[11], [System.Globalization.NumberStyles]::Float, $inv, [ref]$bd)) { $busy = $bd } }
        Add-Member -InputObject $r -NotePropertyName busy -NotePropertyValue $busy
        [void]$rows.Add($r)
    }
    if ($rows.Count -eq 0) { [void]$out.Add("No data lines in $logPath"); return $out }

    # per-line reset-safe deltas
    $resets = 0
    for ($i = 0; $i -lt $rows.Count; $i++) {
        $r = $rows[$i]
        $dF = 0; $dS = 0; $dR = 0; $reset = $false
        if ($i -gt 0) {
            $q = $rows[$i - 1]
            if ($r.failed -lt $q.failed) { $reset = $true; $resets++ } else { $dF = $r.failed - $q.failed }
            if ($r.stiff -ge $q.stiff) { $dS = $r.stiff - $q.stiff }
            if ($r.rebuilds -ge $q.rebuilds) { $dR = $r.rebuilds - $q.rebuilds }
        }
        Add-Member -InputObject $r -NotePropertyName dF -NotePropertyValue $dF
        Add-Member -InputObject $r -NotePropertyName dS -NotePropertyValue $dS
        Add-Member -InputObject $r -NotePropertyName dR -NotePropertyValue $dR
        Add-Member -InputObject $r -NotePropertyName reset -NotePropertyValue $reset
    }

    $events = New-Object System.Collections.ArrayList
    $cur = $null
    $lastActive = 0.0
    for ($i = 0; $i -lt $rows.Count; $i++) {
        $r = $rows[$i]
        if ($null -ne $cur -and $r.reset) {
            [void]$events.Add($cur); $cur = $null
        }
        if ($null -eq $cur -and $r.dF -gt 0) {
            $cur = New-Object System.Collections.ArrayList
            $lastActive = $r.t
        }
        if ($null -ne $cur) {
            if ($r.dF -gt 0 -or $r.falling -gt 0) { $lastActive = $r.t }
            if (($r.t - $lastActive) -ge 2.0) {
                [void]$events.Add($cur); $cur = $null
            } else {
                [void]$cur.Add($r)
            }
        }
    }
    if ($null -ne $cur) { [void]$events.Add($cur) }

    $n = 0
    foreach ($ev in $events) {
        # trim the quiet tail: keep lines up to the last active one
        $last = 0
        for ($k = 0; $k -lt $ev.Count; $k++) { if ($ev[$k].dF -gt 0 -or $ev[$k].falling -gt 0) { $last = $k } }
        $lines = @($ev[0..$last])
        $n++
        $t0 = $lines[0].t; $t1 = $lines[$lines.Count - 1].t
        $vox = 0; $bursts = 0; $pk = 0; $pd = 0; $ww = 0.0; $st = 0; $stf = 0; $rb = 0
        $prevB = $null; $maxPause = 0.0
        $busyVals = New-Object System.Collections.ArrayList
        foreach ($l in $lines) {
            $vox += $l.dF
            if ($l.dF -gt 0) {
                $bursts++
                if ($null -ne $prevB) { $g = $l.t - $prevB; if ($g -gt $maxPause) { $maxPause = $g } }
                $prevB = $l.t
            }
            if ($l.falling -gt $pk) { $pk = $l.falling }
            if ($l.debris -gt $pd) { $pd = $l.debris }
            if ($l.worst -gt $ww) { $ww = $l.worst }
            if ($l.worst -gt 33) { $stf++ }
            $st += $l.dS; $rb += $l.dR
            if ($l.falling -gt 0 -and $null -ne $l.busy) { [void]$busyVals.Add([double]$l.busy) }
        }
        $share = 100.0 * $stf / $lines.Count
        [void]$out.Add(("Event {0}: start {1:F1}s, duration {2:F1}s, failed {3}, bursts {4}, longest pause {5:F1}s" -f $n, $t0, ($t1 - $t0), $vox, $bursts, $maxPause))
        [void]$out.Add(("   peak falling {0}, peak debris {1}, worst frame {2:F1} ms, stutter (>33 ms) {3:F0}% of lines, stiff_updates {4}, rebuilds {5}" -f $pk, $pd, $ww, $share, $st, $rb))
        if ($busyVals.Count -gt 0) {
            $sb = @($busyVals | Sort-Object)
            $c = $sb.Count
            if ($c % 2 -eq 1) { $med = $sb[($c - 1) / 2] } else { $med = ($sb[$c / 2 - 1] + $sb[$c / 2]) / 2.0 }
            $p90 = $sb[[int][math]::Ceiling(0.9 * $c) - 1]
            [void]$out.Add(("   sim busy while falling: median {0:F0}%, p90 {1:F0}%" -f $med, $p90))
        }
    }
    if ($n -eq 0) { [void]$out.Add("No collapse events found.") }

    $sw = 0.0; $sc = 0
    foreach ($r in $rows) { if ($r.worst -gt $sw) { $sw = $r.worst }; if ($r.worst -gt 33) { $sc++ } }
    [void]$out.Add(("Session: {0:F1}s, {1} lines, {2} collapse event(s), {3} reset(s), worst frame {4:F1} ms, stutter {5:F1}% of lines" -f $rows[$rows.Count - 1].t, $rows.Count, $n, $resets, $sw, (100.0 * $sc / $rows.Count)))
    return $out
}

function Write-Summary([string]$logPath) {
    $s = Get-Summary $logPath
    $s | ForEach-Object { Write-Host $_ }
    [System.IO.File]::WriteAllLines("$logPath.summary.txt", [string[]]@($s))
}

if ($Summarize) {
    Write-Summary (Resolve-Path $Summarize).Path
    exit 0
}

$exe = Join-Path $root 'build\boomroom.exe'
if (-not (Test-Path $exe)) { Write-Host "Not found: $exe"; exit 1 }
$dir = Join-Path $PSScriptRoot 'playtest_logs'
if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir | Out-Null }
$log = Join-Path $dir ("playlog_{0}.txt" -f (Get-Date -Format 'yyyyMMdd_HHmmss'))
$env:BOOM_LOG = $log
Write-Host "Logging to $log"
Start-Process -FilePath $exe -WorkingDirectory $root -Wait
Remove-Item Env:BOOM_LOG -ErrorAction SilentlyContinue
if (Test-Path $log) { Write-Summary $log } else { Write-Host "No log was written." }
