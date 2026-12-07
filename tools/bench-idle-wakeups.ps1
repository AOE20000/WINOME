# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors
#
# External idle wakeup rate & telemetry benchmark for WINOME (winome.exe +
# winome-worker.exe). Supports:
#   -Mode etw      : Kernel ETW CSwitch/ReadyThread capture via built-in wpr.exe
#                    and winome-idle-wakeup.wprp (requires Administrator).
#   -Mode counters : Unprivileged fallback via Win32_PerfRawData_PerfProc_Thread
#                    cumulative ContextSwitchesPersec deltas (no elevation needed).
#   -Mode auto     : Uses 'etw' when elevated, otherwise falls back to 'counters'.

[CmdletBinding()]
param(
    [ValidateSet('auto', 'etw', 'counters')]
    [string]$Mode = 'auto',

    [ValidateSet('Light', 'Verbose')]
    [string]$ProfileDetail = 'Light',

    [ValidateRange(3, 600)]
    [int]$DurationSec = 20,

    [ValidateRange(0, 60)]
    [int]$WarmupSec = 2,

    [string[]]$ProcessNames = @('winome', 'winome-worker'),

    [double]$MaxWakeupsPerSec = 200.0,
    [double]$MaxCpuPercent = 1.5,
    [int]$MaxHandleDelta = 64,

    [string]$OutDir = '',
    [string]$OutJson = '',
    [switch]$KeepEtl
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# Native helper for exact Win32 GDI / USER handle counts per PID.
if (-not ('WinomeBenchGuiRes' -as [type])) {
    Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;

public static class WinomeBenchGuiRes {
    private const uint PROCESS_QUERY_LIMITED_INFORMATION = 0x1000;
    private const int GR_GDIOBJECTS = 0;
    private const int GR_USEROBJECTS = 1;

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr OpenProcess(uint dwDesiredAccess, bool bInheritHandle, int dwProcessId);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool CloseHandle(IntPtr hObject);

    [DllImport("user32.dll", SetLastError = true)]
    private static extern uint GetGuiResources(IntPtr hProcess, int uiFlags);

    public static uint[] GetCounts(int pid) {
        IntPtr h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, pid);
        if (h == IntPtr.Zero) return new uint[] { 0, 0 };
        try {
            return new uint[] { GetGuiResources(h, GR_GDIOBJECTS), GetGuiResources(h, GR_USEROBJECTS) };
        } finally {
            CloseHandle(h);
        }
    }
}
"@ | Out-Null
}

function Test-IsAdministrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-WinomeTargets {
    param([string[]]$Names)
    $cimProcs = @{}
    try {
        foreach ($p in (Get-CimInstance Win32_Process -ErrorAction SilentlyContinue)) {
            $cimProcs[[int]$p.ProcessId] = $p
        }
    } catch { }

    $targets = @()
    foreach ($name in $Names) {
        foreach ($proc in (Get-Process -Name $name -ErrorAction SilentlyContinue)) {
            $cmdLine = ''
            if ($cimProcs.ContainsKey($proc.Id) -and $null -ne $cimProcs[$proc.Id].CommandLine) {
                $cmdLine = [string]$cimProcs[$proc.Id].CommandLine
            }
            $role = $proc.ProcessName
            if ($cmdLine -match '--domain[=\s]+([A-Za-z0-9_-]+)') {
                $role = "$($proc.ProcessName)($($Matches[1]))"
            } elseif ($cmdLine -match '--watchdog') {
                $role = "$($proc.ProcessName)(watchdog)"
            }
            $procPath = ''
            try {
                if ($null -ne $proc.Path) { $procPath = [string]$proc.Path }
            } catch { }
            $targets += [PSCustomObject]@{
                Id          = [int]$proc.Id
                ProcessName = $proc.ProcessName
                Role        = $role
                Path        = $procPath
                CommandLine = $cmdLine
            }
        }
    }
    return @($targets | Sort-Object ProcessName, Id)
}

function Get-ProcessMetricSnapshot {
    param([int[]]$Pids)
    $map = @{}
    foreach ($procId in $Pids) {
        $p = Get-Process -Id $procId -ErrorAction SilentlyContinue
        if ($null -eq $p) { continue }
        $gui = [WinomeBenchGuiRes]::GetCounts($procId)
        $cpuMs = 0.0
        try { $cpuMs = [double]$p.TotalProcessorTime.TotalMilliseconds } catch { }
        $map[$procId] = [PSCustomObject]@{
            Pid        = $procId
            CpuMs      = $cpuMs
            WorkingSet = [int64]$p.WorkingSet64
            PrivateMem = [int64]$p.PrivateMemorySize64
            Handles    = [int]$p.HandleCount
            GdiObjects = [int]$gui[0]
            UserObjects = [int]$gui[1]
        }
    }
    return $map
}

function Get-ThreadContextSwitchSnapshot {
    param([int[]]$Pids)
    $pidSet = @{}
    foreach ($procId in $Pids) { $pidSet[$procId] = $true }

    $out = @{}
    $rows = Get-CimInstance Win32_PerfRawData_PerfProc_Thread -ErrorAction Stop
    foreach ($r in $rows) {
        $ownerPid = [int]$r.IDProcess
        if (-not $pidSet.ContainsKey($ownerPid)) { continue }
        $tid = [int]$r.IDThread
        if ($tid -le 0) { continue }
        $key = "$ownerPid`:$tid"
        $out[$key] = [PSCustomObject]@{
            Pid      = $ownerPid
            Tid      = $tid
            Switches = [uint64]$r.ContextSwitchesPersec
        }
    }
    return $out
}

function Parse-EtlCSwitchCsv {
    param(
        [string]$CsvPath,
        [int[]]$Pids
    )
    $pidSet = @{}
    foreach ($procId in $Pids) { $pidSet[$procId] = $true }

    $procCounts = @{}
    $threadCounts = @{}
    foreach ($procId in $Pids) { $procCounts[$procId] = [uint64]0 }

    $reader = [System.IO.StreamReader]::new($CsvPath)
    try {
        $header = $reader.ReadLine()
        if ([string]::IsNullOrEmpty($header)) {
            return @{ ProcCounts = $procCounts; ThreadCounts = $threadCounts }
        }
        $cols = $header.Split(',') | ForEach-Object { $_.Trim().Trim('"') }
        $eventIdx = -1
        $newTidIdx = -1
        $pidIdx = -1
        for ($i = 0; $i -lt $cols.Length; $i++) {
            if ($cols[$i] -match 'Event Name') { $eventIdx = $i }
            elseif ($cols[$i] -match '^NewThreadId$|^New Thread Id$') { $newTidIdx = $i }
            elseif ($cols[$i] -match '^PID$|^Process ID$') { $pidIdx = $i }
        }

        # Map TID -> PID from running process threads (plus tracerpt PID column when present).
        $tidToPid = @{}
        foreach ($procId in $Pids) {
            $p = Get-Process -Id $procId -ErrorAction SilentlyContinue
            if ($null -ne $p) {
                foreach ($th in $p.Threads) {
                    $tidToPid[[int]$th.Id] = $procId
                }
            }
        }

        while ($null -ne ($line = $reader.ReadLine())) {
            if ($line.IndexOf('CSwitch', [System.StringComparison]::OrdinalIgnoreCase) -lt 0) {
                continue
            }
            $parts = $line.Split(',')
            if ($eventIdx -ge 0 -and $eventIdx -lt $parts.Length) {
                if ($parts[$eventIdx].Trim().Trim('"') -notmatch 'CSwitch') { continue }
            }

            $matchedPid = -1
            $matchedTid = -1
            if ($newTidIdx -ge 0 -and $newTidIdx -lt $parts.Length) {
                $rawTid = $parts[$newTidIdx].Trim().Trim('"')
                $parsedTid = 0
                if ($rawTid -match '^0x([0-9a-fA-F]+)$') {
                    $parsedTid = [Convert]::ToInt32($Matches[1], 16)
                } elseif ([int]::TryParse($rawTid, [ref]$parsedTid)) {
                    # parsed decimal
                }
                if ($parsedTid -gt 0 -and $tidToPid.ContainsKey($parsedTid)) {
                    $matchedTid = $parsedTid
                    $matchedPid = $tidToPid[$parsedTid]
                }
            }
            if ($matchedPid -lt 0 -and $pidIdx -ge 0 -and $pidIdx -lt $parts.Length) {
                $rawPid = $parts[$pidIdx].Trim().Trim('"')
                $parsedPid = 0
                if ($rawPid -match '^0x([0-9a-fA-F]+)$') {
                    $parsedPid = [Convert]::ToInt32($Matches[1], 16)
                } elseif ([int]::TryParse($rawPid, [ref]$parsedPid)) {
                    # parsed decimal
                }
                if ($parsedPid -gt 0 -and $pidSet.ContainsKey($parsedPid)) {
                    $matchedPid = $parsedPid
                }
            }

            if ($matchedPid -gt 0) {
                $procCounts[$matchedPid] = $procCounts[$matchedPid] + 1
                if ($matchedTid -gt 0) {
                    $tk = "$matchedPid`:$matchedTid"
                    if (-not $threadCounts.ContainsKey($tk)) { $threadCounts[$tk] = [uint64]0 }
                    $threadCounts[$tk] = $threadCounts[$tk] + 1
                }
            }
        }
    } finally {
        $reader.Dispose()
    }

    return @{ ProcCounts = $procCounts; ThreadCounts = $threadCounts }
}

function Try-QueryWinomeCtlStatus {
    param([object[]]$Targets)
    $candidates = @()
    foreach ($t in $Targets) {
        if (-not [string]::IsNullOrEmpty($t.Path)) {
            $dir = Split-Path -Parent $t.Path
            $candidates += (Join-Path $dir 'winome-ctl.exe')
            $candidates += (Join-Path (Split-Path -Parent $dir) 'ctl\winome-ctl.exe')
        }
    }
    $winomeRoot = Split-Path -Parent $PSScriptRoot
    $candidates += (Join-Path $winomeRoot 'build-release\ctl\winome-ctl.exe')
    $candidates += (Join-Path $winomeRoot 'build\ctl\winome-ctl.exe')

    foreach ($ctl in ($candidates | Select-Object -Unique)) {
        if (Test-Path -LiteralPath $ctl) {
            try {
                $raw = & $ctl status 2>$null
                if ($LASTEXITCODE -eq 0 -and -not [string]::IsNullOrWhiteSpace($raw)) {
                    return ($raw | Out-String | ConvertFrom-Json)
                }
            } catch { }
        }
    }
    return $null
}

$targets = @(Get-WinomeTargets -Names $ProcessNames)
if ($targets.Count -eq 0) {
    Write-Error "No running target processes found ($($ProcessNames -join ', ')). Start WINOME first and re-run."
    exit 2
}

$isAdmin = Test-IsAdministrator
$effectiveMode = $Mode
if ($effectiveMode -eq 'auto') {
    $effectiveMode = if ($isAdmin) { 'etw' } else { 'counters' }
}
if ($effectiveMode -eq 'etw' -and -not $isAdmin) {
    Write-Error "ETW/WPR capture requires Administrator privileges. Re-run elevated or use -Mode counters."
    exit 3
}

$wprpPath = Join-Path $PSScriptRoot 'winome-idle-wakeup.wprp'
if ($effectiveMode -eq 'etw' -and -not (Test-Path -LiteralPath $wprpPath)) {
    Write-Error "Missing WPR profile: $wprpPath"
    exit 4
}

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $env:TEMP "winome-bench-$stamp"
}
if ($effectiveMode -eq 'etw' -or -not [string]::IsNullOrWhiteSpace($OutJson)) {
    New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
}

Write-Host "=== WINOME Idle Wakeup Benchmark ===" -ForegroundColor Cyan
Write-Host ("Mode          : {0}{1}" -f $effectiveMode, $(if ($Mode -eq 'auto' -and -not $isAdmin) { ' (auto fallback: not elevated)' } else { '' }))
Write-Host ("Duration      : {0}s (warmup {1}s)" -f $DurationSec, $WarmupSec)
Write-Host ("Targets       : {0} process(es)" -f $targets.Count)
foreach ($t in $targets) {
    Write-Host ("  - PID {0,-6} {1}" -f $t.Id, $t.Role)
}

if ($WarmupSec -gt 0) {
    Write-Host "Warming up ($WarmupSec s) - keep mouse/keyboard idle..."
    Start-Sleep -Seconds $WarmupSec
}

$pids = @($targets | ForEach-Object { $_.Id })
$procWakeups = @{}
$threadWakeups = @{}
foreach ($procId in $pids) { $procWakeups[$procId] = [uint64]0 }

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$beforeProc = Get-ProcessMetricSnapshot -Pids $pids
$etlPath = ''

if ($effectiveMode -eq 'etw') {
    $etlPath = Join-Path $OutDir "winome-idle-$ProfileDetail.etl"
    $csvPath = Join-Path $OutDir "winome-idle-$ProfileDetail.csv"
    $profileSpec = "${wprpPath}!WinomeIdleWakeup.${ProfileDetail}"
    $wprStarted = $false
    try {
        Write-Host "Starting WPR ($profileSpec)..."
        & wpr.exe -start $profileSpec -filemode | Out-Null
        if ($LASTEXITCODE -ne 0) {
            throw "wpr.exe -start failed with exit code $LASTEXITCODE"
        }
        $wprStarted = $true
        $sw.Restart()
        Start-Sleep -Seconds $DurationSec
        $elapsedSec = $sw.Elapsed.TotalSeconds
        $afterProc = Get-ProcessMetricSnapshot -Pids $pids
        Write-Host "Stopping WPR -> $etlPath"
        & wpr.exe -stop $etlPath | Out-Null
        if ($LASTEXITCODE -ne 0) {
            throw "wpr.exe -stop failed with exit code $LASTEXITCODE"
        }
        $wprStarted = $false
    } finally {
        if ($wprStarted) {
            & wpr.exe -cancel 2>$null | Out-Null
        }
    }

    Write-Host "Exporting CSwitch events via tracerpt.exe..."
    & tracerpt.exe $etlPath -o $csvPath -of CSV -y | Out-Null
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $csvPath)) {
        throw "tracerpt.exe failed to export $etlPath"
    }
    $parsed = Parse-EtlCSwitchCsv -CsvPath $csvPath -Pids $pids
    $procWakeups = $parsed.ProcCounts
    $threadWakeups = $parsed.ThreadCounts

    Remove-Item -LiteralPath $csvPath -ErrorAction SilentlyContinue
    if (-not $KeepEtl) {
        Remove-Item -LiteralPath $etlPath -ErrorAction SilentlyContinue
    }
} else {
    $beforeThreads = Get-ThreadContextSwitchSnapshot -Pids $pids
    $sw.Restart()
    Start-Sleep -Seconds $DurationSec
    $afterThreads = Get-ThreadContextSwitchSnapshot -Pids $pids
    $elapsedSec = $sw.Elapsed.TotalSeconds
    $afterProc = Get-ProcessMetricSnapshot -Pids $pids

    foreach ($key in $afterThreads.Keys) {
        $endRec = $afterThreads[$key]
        $startVal = [uint64]0
        if ($beforeThreads.ContainsKey($key)) {
            $startVal = $beforeThreads[$key].Switches
        }
        $delta = if ($endRec.Switches -ge $startVal) { $endRec.Switches - $startVal } else { [uint64]0 }
        $procWakeups[$endRec.Pid] = $procWakeups[$endRec.Pid] + $delta
        if ($delta -gt 0) {
            $threadWakeups[$key] = $delta
        }
    }
}

$ctlStatus = Try-QueryWinomeCtlStatus -Targets $targets

$rows = @()
$totalWakeups = [uint64]0
$totalCpuPct = 0.0
$maxHandleDeltaSeen = 0
$logicalCores = [Math]::Max(1, [Environment]::ProcessorCount)

foreach ($t in $targets) {
    $procId = $t.Id
    $b = $beforeProc[$procId]
    $a = $afterProc[$procId]
    if ($null -eq $b -or $null -eq $a) { continue }

    $wCount = $procWakeups[$procId]
    $wRate = [Math]::Round($wCount / [Math]::Max(0.1, $elapsedSec), 2)
    $cpuDeltaMs = [Math]::Max(0.0, $a.CpuMs - $b.CpuMs)
    $cpuPct = [Math]::Round(($cpuDeltaMs / ($elapsedSec * 1000.0 * $logicalCores)) * 100.0, 3)
    $hDelta = $a.Handles - $b.Handles
    $gdiDelta = $a.GdiObjects - $b.GdiObjects
    $usrDelta = $a.UserObjects - $b.UserObjects

    $totalWakeups += $wCount
    $totalCpuPct += $cpuPct
    if ($hDelta -gt $maxHandleDeltaSeen) { $maxHandleDeltaSeen = $hDelta }
    if ($gdiDelta -gt $maxHandleDeltaSeen) { $maxHandleDeltaSeen = $gdiDelta }
    if ($usrDelta -gt $maxHandleDeltaSeen) { $maxHandleDeltaSeen = $usrDelta }

    $rows += [PSCustomObject]@{
        Pid             = $procId
        Role            = $t.Role
        Wakeups         = $wCount
        WakeupsPerSec   = $wRate
        CpuMs           = [Math]::Round($cpuDeltaMs, 2)
        CpuPercent      = $cpuPct
        WorkingSetMiB   = [Math]::Round($a.WorkingSet / 1MB, 2)
        PrivateMiB      = [Math]::Round($a.PrivateMem / 1MB, 2)
        Handles         = $a.Handles
        HandleDelta     = $hDelta
        GdiObjects      = $a.GdiObjects
        GdiDelta        = $gdiDelta
        UserObjects     = $a.UserObjects
        UserDelta       = $usrDelta
    }
}

$totalWakeupsPerSec = [Math]::Round($totalWakeups / [Math]::Max(0.1, $elapsedSec), 2)
$totalCpuPct = [Math]::Round($totalCpuPct, 3)

$topThreads = @()
foreach ($k in $threadWakeups.Keys) {
    $parts = $k.Split(':')
    $topThreads += [PSCustomObject]@{
        Pid           = [int]$parts[0]
        Tid           = [int]$parts[1]
        Wakeups       = $threadWakeups[$k]
        WakeupsPerSec = [Math]::Round($threadWakeups[$k] / [Math]::Max(0.1, $elapsedSec), 2)
    }
}
$topThreads = @($topThreads | Sort-Object Wakeups -Descending | Select-Object -First 8)

Write-Host ""
Write-Host ("Elapsed: {0:N2}s | Total Wakeups/s: {1:N2} (budget <= {2:N1}) | Total CPU: {3:N3}% (budget <= {4:N2}%)" -f `
    $elapsedSec, $totalWakeupsPerSec, $MaxWakeupsPerSec, $totalCpuPct, $MaxCpuPercent) -ForegroundColor White

Write-Host ("{0,-7} {1,-24} {2,8} {3,7} {4,8} {5,8} {6,6} {7,5} {8,5} {9,5}" -f `
    'PID', 'Role', 'Wake/s', 'CPU%', 'RSS_MB', 'Priv_MB', 'Hdl', 'dHdl', 'GDI', 'USER') -ForegroundColor Cyan
foreach ($r in $rows) {
    Write-Host ("{0,-7} {1,-24} {2,8:N2} {3,7:N3} {4,8:N1} {5,8:N1} {6,6} {7,5} {8,5} {9,5}" -f `
        $r.Pid, $r.Role, $r.WakeupsPerSec, $r.CpuPercent, $r.WorkingSetMiB, $r.PrivateMiB, `
        $r.Handles, $r.HandleDelta, $r.GdiObjects, $r.UserObjects)
}

if ($topThreads.Count -gt 0) {
    Write-Host ""
    Write-Host "Top waking threads:" -ForegroundColor Gray
    Write-Host ("  {0,-7} {1,-7} {2,9} {3,9}" -f 'PID', 'TID', 'Wakeups', 'Wake/s') -ForegroundColor Gray
    foreach ($tt in $topThreads) {
        Write-Host ("  {0,-7} {1,-7} {2,9} {3,9:N2}" -f $tt.Pid, $tt.Tid, $tt.Wakeups, $tt.WakeupsPerSec)
    }
}

if ($null -ne $ctlStatus -and $null -ne $ctlStatus.result -and $null -ne $ctlStatus.result.overview_frames) {
    $of = $ctlStatus.result.overview_frames
    $hzNote = ''
    if ($of.PSObject.Properties['refresh_hz'] -and $of.PSObject.Properties['drop_threshold_ms']) {
        $hzNote = (" (>={0}ms @ {1}Hz)" -f $of.drop_threshold_ms, $of.refresh_hz)
    }
    Write-Host ("Shell Frame Telemetry: frames={0} dropped={1}{2} avg={3}ms p95={4}ms max={5}ms" -f `
        $of.frames, $of.dropped, $hzNote, $of.avg_ms, $of.p95_ms, $of.max_ms) -ForegroundColor Gray
}

$failures = @()
if ($totalWakeupsPerSec -gt $MaxWakeupsPerSec) {
    $failures += ("Wakeups/s {0:N2} exceeded budget {1:N1}" -f $totalWakeupsPerSec, $MaxWakeupsPerSec)
}
if ($totalCpuPct -gt $MaxCpuPercent) {
    $failures += ("CPU {0:N3}% exceeded budget {1:N2}%" -f $totalCpuPct, $MaxCpuPercent)
}
if ($maxHandleDeltaSeen -gt $MaxHandleDelta) {
    $failures += ("Handle/GDI/USER delta +{0} exceeded budget +{1}" -f $maxHandleDeltaSeen, $MaxHandleDelta)
}

$passed = ($failures.Count -eq 0)
$report = [PSCustomObject]@{
    timestamp          = (Get-Date).ToString('o')
    mode               = $effectiveMode
    profile_detail     = $ProfileDetail
    duration_sec       = [Math]::Round($elapsedSec, 2)
    total_wakeups      = $totalWakeups
    total_wakeups_sec  = $totalWakeupsPerSec
    total_cpu_percent  = $totalCpuPct
    max_handle_delta   = $maxHandleDeltaSeen
    budgets            = [PSCustomObject]@{
        max_wakeups_per_sec = $MaxWakeupsPerSec
        max_cpu_percent     = $MaxCpuPercent
        max_handle_delta    = $MaxHandleDelta
    }
    passed             = $passed
    failures           = $failures
    processes          = $rows
    top_threads        = $topThreads
    etl_path           = if ($KeepEtl -and -not [string]::IsNullOrEmpty($etlPath)) { $etlPath } else { '' }
}

if (-not [string]::IsNullOrWhiteSpace($OutJson)) {
    $jsonParent = Split-Path -Parent $OutJson
    if (-not [string]::IsNullOrWhiteSpace($jsonParent)) {
        New-Item -ItemType Directory -Path $jsonParent -Force | Out-Null
    }
    $report | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $OutJson -Encoding UTF8
    Write-Host "JSON report saved: $OutJson" -ForegroundColor Gray
}

if ($passed) {
    Write-Host "RESULT: PASS" -ForegroundColor Green
    exit 0
} else {
    Write-Host ("RESULT: FAIL - {0}" -f ($failures -join '; ')) -ForegroundColor Red
    exit 1
}
