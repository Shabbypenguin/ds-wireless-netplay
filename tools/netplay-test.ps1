param(
    [Parameter(Mandatory=$true)] [string]$Relay,
    [Parameter(Mandatory=$true)] [string]$Room,
    [string]$Password = "",
    [int]$Players = 2,
    [int]$Frames = 0,
    [ValidateRange(0, 5)] [int]$LangP1 = 0,
    [ValidateRange(0, 5)] [int]$LangP2 = 0,
    [ValidateRange(0, 5)] [int]$LangP3 = 0,
    [ValidateRange(0, 5)] [int]$LangP4 = 0,
    [int]$StaggerSeconds = 3,
    [int]$HostBeginFrame = 4200,
    [Parameter(Mandatory=$true)] [string]$Save,
    [string]$Rom = (Join-Path $PSScriptRoot '..\build\release\kq9e\rom.nds'),
    [string]$Module = (Join-Path $PSScriptRoot '..\build\release\kq9e\game\kq9e_game.dll'),
    [switch]$LocalRelay,
    [switch]$Rollback,
    [switch]$Warp,
    [int]$ShotEvery = 0,
    [double]$Fps = 0
)

$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$headless = Join-Path $root "build\release\kq9e\kq9e-headless.exe"
$relayExe = Join-Path $root "build\release\kq9e\kq9e-relay.exe"

$framesSupplied = $PSBoundParameters.ContainsKey('Frames')

if (-not (Test-Path $headless)) { Write-Host "missing $headless"; exit 1 }
if (-not (Test-Path $Save)) { Write-Host "missing save $Save"; exit 1 }
$saveItem = Get-Item $Save
$savePath = (Resolve-Path $Save).Path
Write-Host "save: $savePath $($saveItem.Length) bytes sha256=$((Get-FileHash -Algorithm SHA256 $Save).Hash) mtime=$($saveItem.LastWriteTime.ToString('yyyy-MM-dd HH:mm:ss'))"
if ($saveItem.LastWriteTime -gt (Get-Date).AddMinutes(-30)) {
    Write-Host "WARNING: this save was modified recently - if it came from a previous run rather than the pristine seed, the join may fail with P2 scan count=0" -ForegroundColor Yellow
}
if ($Warp -and $Players -ne 2 -and $Players -ne 4) {
    Write-Host "ERROR: -Warp is supported for 2 or 4 players only. The pads move with player count." -ForegroundColor Red
    exit 2
}
if ($Warp -and $Players -eq 4) {
    Write-Host "WARNING: the 4-player warp route is experimental - it has not been shown to reach the warp; a WARP: False result is expected as often as not." -ForegroundColor Yellow
}

# Resolve effective frame count.
if ($framesSupplied) {
    $minAfterBegin = 1500
    if ($Warp) { $minAfterBegin = 4800 }
    if ($Frames -lt ($HostBeginFrame + $minAfterBegin)) {
        Write-Host "Frames $Frames leaves too little time after Begin (HostBeginFrame $HostBeginFrame). Use at least $($HostBeginFrame + $minAfterBegin), or omit -Frames to use the default."
        exit 1
    }
} else {
    if ($Warp) {
        $Frames = $HostBeginFrame + 5000  # warp scripts run longer
    } else {
        $Frames = $HostBeginFrame + 2000
    }
}

# port from -Relay
$port = 27400
if ($Relay -match ':(\d+)\s*$') { $port = [int]$Matches[1] }

$ts = Get-Date -Format "yyyyMMddHHmmss"
$work = Join-Path $env:TEMP ("opencode\netplay-run-" + $ts)
New-Item -ItemType Directory -Force -Path (Join-Path $env:TEMP "opencode") | Out-Null
New-Item -ItemType Directory -Force -Path $work | Out-Null

# input script writer
function Write-InputScript {
    param([string]$Path, [array]$Presses)
    $entries = New-Object System.Collections.ArrayList
    $idx = 0
    foreach ($p in $Presses) {
        $fr = [int]$p[0]; $btn = [string]$p[1]
        [void]$entries.Add([pscustomobject]@{ Frame = $fr; Idx = $idx++; Line = "$fr $btn" })
        [void]$entries.Add([pscustomobject]@{ Frame = ($fr + 2); Idx = $idx++; Line = "$($fr + 2) -" })
    }
    $sorted = $entries | Sort-Object Frame, Idx
    $lines = @($sorted | ForEach-Object { $_.Line })
    $content = ""
    if ($lines.Count -gt 0) { $content = ($lines -join "`n") + "`n" }
    [System.IO.File]::WriteAllText($Path, $content)
}

# host presses
$hostPresses = @()
for ($f = 300; $f -le 1380; $f += 60) { $hostPresses += ,@($f, "A") }
$hostPresses += ,@($HostBeginFrame, "A")
for ($f = $HostBeginFrame + 120; $f -lt ($Frames - 200); $f += 120) { $hostPresses += ,@($f, "A") }

# joiner presses
$joinerPresses = @()
for ($f = 300; $f -le 1380; $f += 60) { $joinerPresses += ,@($f, "A") }
$joinerPresses += ,@(1500, "DOWN")
$joinerPresses += ,@(1700, "DOWN")
$joinerPresses += ,@(1800, "A")
$joinerPresses += ,@(1860, "A")
for ($f = 1980; $f -lt ($Frames - 200); $f += 120) { $joinerPresses += ,@($f, "A") }

$hostScript = Join-Path $work "host.txt"
$joinerScript = Join-Path $work "joiner.txt"
Write-InputScript -Path $hostScript -Presses $hostPresses
Write-InputScript -Path $joinerScript -Presses $joinerPresses

if ($Warp) {
    if ($Players -eq 2) {
        $hostScript   = Join-Path $root "tools\netplay-scripts\warp2p-green.txt"
        $joinerScript = Join-Path $root "tools\netplay-scripts\warp2p-red.txt"
        if (-not (Test-Path $hostScript) -or -not (Test-Path $joinerScript)) {
            Write-Host "ERROR: -Warp scripts missing under tools\netplay-scripts\" -ForegroundColor Red
            exit 2
        }
    } elseif ($Players -eq 4) {
        $scriptP1 = Join-Path $root "tools\netplay-scripts\warp4p-p1.txt"
        $scriptP2 = Join-Path $root "tools\netplay-scripts\warp4p-p2.txt"
        $scriptP3 = Join-Path $root "tools\netplay-scripts\warp4p-p3.txt"
        $scriptP4 = Join-Path $root "tools\netplay-scripts\warp4p-p4.txt"
        if (-not (Test-Path $scriptP1) -or -not (Test-Path $scriptP2) -or -not (Test-Path $scriptP3) -or -not (Test-Path $scriptP4)) {
            Write-Host "ERROR: -Warp 4-player script missing" -ForegroundColor Red
            exit 2
        }
    }
}

# saves / paths
$saves = @{}
$errs = @{}
$outs = @{}
$scripts = @{}
for ($i = 1; $i -le $Players; $i++) {
    $sp = Join-Path $work ("save_P" + $i + ".sav")
    Copy-Item -Path $Save -Destination $sp
    $saves[$i] = $sp
    $errs[$i] = Join-Path $work ("stderr_P" + $i + ".log")
    $outs[$i] = Join-Path $work ("stdout_P" + $i + ".log")
    if ($Warp -and $Players -eq 2) {
        $scripts[$i] = if ($i -eq 1) { $hostScript } else { $joinerScript }
    } elseif ($Warp -and $Players -eq 4) {
        if ($i -eq 1) { $scripts[$i] = $scriptP1 }
        elseif ($i -eq 2) { $scripts[$i] = $scriptP2 }
        elseif ($i -eq 3) { $scripts[$i] = $scriptP3 }
        elseif ($i -eq 4) { $scripts[$i] = $scriptP4 }
    } else {
        $scripts[$i] = if ($i -eq 1) { $hostScript } else { $joinerScript }
    }
}

# base env
$baseEnv = @{}
foreach ($k in [Environment]::GetEnvironmentVariables().Keys) {
    $baseEnv[$k] = [string][Environment]::GetEnvironmentVariable($k)
}

$relayProc = $null
$procInfos = @()
$launchTimes = @{}
$firstLaunch = $null
$exitCode = 1

function Get-LogText {
    param([string]$Path)
    if (-not (Test-Path $Path)) { return "" }
    try {
        $raw = [System.IO.File]::ReadAllText($Path)
        if ($null -eq $raw) { return "" } else { return $raw }
    } catch { return "" }
}

try {
    if ($LocalRelay) {
        $relayProc = Start-Process -FilePath $relayExe -ArgumentList @("--port", $port) `
            -WorkingDirectory $root -RedirectStandardOutput (Join-Path $work "relay.out") `
            -RedirectStandardError (Join-Path $work "relay.err") -PassThru -NoNewWindow
        Start-Sleep -Seconds 1
    }

    for ($i = 1; $i -le $Players; $i++) {
        if ($i -gt 1) { Start-Sleep -Seconds $StaggerSeconds }
        $argList = @("--rom", $Rom, "--module", $Module, "--frames", $Frames, "--save", $saves[$i], "--script", $scripts[$i], "--shot-every", "$ShotEvery")
        if ($ShotEvery -gt 0) {
            $shotDir = Join-Path $work ("shots_P" + $i)
            New-Item -ItemType Directory -Force -Path $shotDir | Out-Null
            $argList += @("--out", $shotDir)
        }
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $headless
        $psi.Arguments = (($argList | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }) -join ' ')
        $psi.WorkingDirectory = $root
        $psi.RedirectStandardError = $true
        $psi.RedirectStandardOutput = $true
        $psi.UseShellExecute = $false
        $psi.CreateNoWindow = $true
        foreach ($k in $baseEnv.Keys) { $psi.EnvironmentVariables[$k] = [string]$baseEnv[$k] }
        $language = switch ($i) {
            1 { $LangP1 }
            2 { $LangP2 }
            3 { $LangP3 }
            4 { $LangP4 }
            default { 0 }
        }
        if ($language -gt 0) { $psi.EnvironmentVariables["KQ9E_LANGUAGE"] = "$language" }
        $psi.EnvironmentVariables["KQ9E_NET"] = "$Relay/$Room/P$i"
        $psi.EnvironmentVariables["KQ9E_NET_PASS"] = $Password
        $psi.EnvironmentVariables["KQ9E_NET_LOG"] = "1"
        if ($Rollback) { $psi.EnvironmentVariables["KQ9E_NET_ROLLBACK"] = "1" }
        if ($Fps -gt 0) { $psi.EnvironmentVariables["KQ9E_HEADLESS_FPS"] = "$Fps" }

        $p = New-Object System.Diagnostics.Process
        $p.StartInfo = $psi
        [void]$p.Start()
        $errTask = $p.StandardError.ReadToEndAsync()
        $outTask = $p.StandardOutput.ReadToEndAsync()
        $now = Get-Date
        if ($firstLaunch -eq $null) { $firstLaunch = $now }
        $launchTimes[$i] = $now
        $procInfos += [pscustomobject]@{ Proc = $p; ErrTask = $errTask; OutTask = $outTask; Index = $i; ErrPath = $errs[$i]; OutPath = $outs[$i] }
    }

    # Wait for each peer's own final desync/rollback summary; only terminate on timeout.
    $killedCount = 0
    $deadline = (Get-Date).AddMinutes(15)
    while ($true) {
        $running = @($procInfos | Where-Object { -not $_.Proc.HasExited })
        if ($running.Count -eq 0) { break }
        if ((Get-Date) -gt $deadline) { break }
        Start-Sleep -Milliseconds 500
    }
    foreach ($o in $procInfos) {
        if (-not $o.Proc.HasExited) {
            $killedCount++
            try { $o.Proc.Kill() } catch { }
        }
    }
    foreach ($o in $procInfos) {
        try { $o.Proc.WaitForExit(10000) | Out-Null } catch { }
        try { $o.ErrTask.Wait(5000) | Out-Null } catch { }
        try { $o.OutTask.Wait(5000) | Out-Null } catch { }
        $r = ""
        try { if ($o.ErrTask.IsCompleted) { $r = $o.ErrTask.Result } } catch { $r = "" }
        if ($r -eq $null) { $r = "" }
        try { [System.IO.File]::WriteAllText($o.ErrPath, $r) } catch { }
        $r2 = ""
        try { if ($o.OutTask.IsCompleted) { $r2 = $o.OutTask.Result } } catch { $r2 = "" }
        if ($r2 -eq $null) { $r2 = "" }
        try { [System.IO.File]::WriteAllText($o.OutPath, $r2) } catch { }
    }

    # report missing/empty logs
    for ($i = 1; $i -le $Players; $i++) {
        if (-not (Test-Path $errs[$i])) {
            Write-Host "P$i stderr log missing: $($errs[$i])"
        } elseif ((Get-Item $errs[$i]).Length -eq 0) {
            Write-Host "P$i stderr log empty: $($errs[$i])"
        }
    }

    # parse
    $logs = @{}
    for ($i = 1; $i -le $Players; $i++) { $logs[$i] = Get-LogText $errs[$i] }

    $hostChildOk = $false
    try { $hostChildOk = [bool]($logs[1] -match 'child ') } catch { $hostChildOk = $false }

    $joinCounts = @{}
    $invalid = @()
    for ($i = 2; $i -le $Players; $i++) {
        $joinCounts[$i] = [regex]::Matches($logs[$i], 'net: connected as aid \d+').Count
        if ($joinCounts[$i] -ne 1) { $invalid += "P$i joins=$($joinCounts[$i]) (expected 1)" }
    }

    $instanceLfMax = @{}
    for ($i = 1; $i -le $Players; $i++) {
        $maxLf = 0
        try {
            $m = [regex]::Matches($logs[$i], 'link frame (\d+)')
            foreach ($x in $m) { $v = [int]$x.Groups[1].Value; if ($v -gt $maxLf) { $maxLf = $v } }
        } catch { }
        $instanceLfMax[$i] = $maxLf
    }

    $warpLines = @()
    $hostWarpOk = $false
    $hostLog = $errs[1]
    if ($Warp) {
        $warpLines = @(Select-String -Path $hostLog -Pattern 'transition: step \d+ seat 0 (leave|enter) play' -AllMatches | ForEach-Object { $_.Line })
        $leaveStep = -1
        foreach ($line in $warpLines) {
            if ($line -match 'transition: step (\d+) seat 0 leave play link \d+->0' -and [int]$Matches[1] -ge 5000) {
                $leaveStep = [int]$Matches[1]
            } elseif ($leaveStep -ge 0 -and $line -match 'transition: step (\d+) seat 0 enter play' -and [int]$Matches[1] -gt $leaveStep) {
                $hostWarpOk = $true
                break
            }
        }
        if (-not $hostWarpOk) { $invalid += 'no warp leave followed by re-entry' }
    }

    $fatalFound = $false
    $fatalInstances = @()
    for ($i = 1; $i -le $Players; $i++) {
        try { if ($logs[$i] -match 'fatal:') { $fatalFound = $true; $fatalInstances += $i } } catch { }
    }

    $desyncEngineVerdict = $false
    for ($i = 1; $i -le $Players; $i++) {
        try { if ($logs[$i] -match 'DESYNC with') { $desyncEngineVerdict = $true } } catch { }
    }

    $instanceTimingMaxFrame = @{}
    $instanceTimingMaxWait = @{}
    $slowFrames = @{}
    for ($i = 1; $i -le $Players; $i++) {
        $maxFrame = 0.0
        $maxWait = 0.0
        $slow = 0
        try {
            $fm = [regex]::Matches($logs[$i], 'timing: last 120 frames avg [\d.]+ ms, max ([\d.]+) ms')
            foreach ($x in $fm) { $v = [double]$x.Groups[1].Value; if ($v -gt $maxFrame) { $maxFrame = $v } }
            $wm = [regex]::Matches($logs[$i], 'wait max ([\d.]+) ms')
            foreach ($x in $wm) { $v = [double]$x.Groups[1].Value; if ($v -gt $maxWait) { $maxWait = $v } }
            $sm = [regex]::Matches($logs[$i], 'slow frame:')
            $slow = $sm.Count
        } catch { }
        $instanceTimingMaxFrame[$i] = $maxFrame
        $instanceTimingMaxWait[$i] = $maxWait
        $slowFrames[$i] = $slow
    }

    $allOk = $true
    if (-not $hostChildOk) { $allOk = $false }
    if ($invalid.Count) { $allOk = $false }
    for ($i = 1; $i -le $Players; $i++) { if ($instanceLfMax[$i] -le 100) { $allOk = $false } }
    if ($fatalFound) { $allOk = $false }
    if ($desyncEngineVerdict) { $allOk = $false }
    if ($Warp -and -not $hostWarpOk) { $allOk = $false }

    # summary
    Write-Host ""
    Write-Host "Run folder: $work"
    Write-Host "Frames: $Frames"
    $languageLabels = @($LangP1, $LangP2, $LangP3, $LangP4)
    $languageSummary = for ($i = 1; $i -le $Players; $i++) {
        $label = if ($languageLabels[$i - 1] -gt 0) { $languageLabels[$i - 1] } else { "inherited/default" }
        "P$i=$label"
    }
    Write-Host "Languages: $($languageSummary -join ' ')"
    Write-Host "HostBeginFrame: $HostBeginFrame"
    Write-Host "Rollback: $(if ($Rollback) { 'yes' } else { 'no' })"
    Write-Host "ShotEvery: $ShotEvery"
    Write-Host "Fps: $(if ($Fps -gt 0) { "$Fps" } else { "uncapped" })"
    Write-Host ""
    Write-Host "Launch offsets (from first launch):"
    for ($i = 1; $i -le $Players; $i++) {
        $off = [int][Math]::Round(($launchTimes[$i] - $firstLaunch).TotalSeconds)
        Write-Host ("  P{0}: +{1}s" -f $i, $off)
    }
    Write-Host ("  (stagger: {0}s)" -f $StaggerSeconds)
    Write-Host ""
    Write-Host "PASS/FAIL table:"
    $fmt = "{0,-52} {1}"
    Write-Host ($fmt -f "Check", "Result")
    Write-Host ($fmt -f "host has 'child ' line", $(if ($hostChildOk) { "PASS" } else { "FAIL" }))
    for ($i = 2; $i -le $Players; $i++) {
        Write-Host ($fmt -f ("P$i joins=$($joinCounts[$i]) (expected 1)"), $(if ($joinCounts[$i] -eq 1) { "PASS" } else { "FAIL" }))
    }
    for ($i = 1; $i -le $Players; $i++) {
        Write-Host ($fmt -f ("P$i link frame > 100"), $(if ($instanceLfMax[$i] -gt 100) { "PASS" } else { "FAIL" }))
    }
    Write-Host ($fmt -f "no 'fatal:' in any log", $(if (-not $fatalFound) { "PASS" } else { "FAIL" }))
    Write-Host ($fmt -f "no engine 'DESYNC with' line", $(if (-not $desyncEngineVerdict) { "PASS" } else { "FAIL" }))
    if ($Warp) {
        Write-Host ($fmt -f "WARP", $hostWarpOk)
        foreach ($wl in $warpLines) { Write-Host $wl }
    }

    Write-Host ""
    if ($fatalFound) { $invalid += 'fatal error' }
    if ($desyncEngineVerdict) { $invalid += 'engine DESYNC' }
    if (-not $Warp) { $invalid += 'warp not tested' }
    if (-not $allOk -and -not $invalid.Count) { $invalid += 'session checks failed' }
    if ($invalid.Count) {
        Write-Host ("INVALID " + ($invalid -join '; '))
    } else {
        Write-Host "Per instance (max frame time / max wait time / slow frames):"
        for ($i = 1; $i -le $Players; $i++) {
            Write-Host ("  P{0}: {1:N1} ms / {2:N1} ms / {3}" -f $i, $instanceTimingMaxFrame[$i], $instanceTimingMaxWait[$i], $slowFrames[$i])
        }
    }

    if ($ShotEvery -gt 0) {
        Write-Host ""
        Write-Host "PPM screenshots were produced (ShotEvery=$ShotEvery)."
        for ($i = 1; $i -le $Players; $i++) {
            Write-Host ("  shots_P{0}: {1}" -f $i, (Join-Path $work ("shots_P" + $i)))
        }
    }

    Write-Host ""
    Write-Host "Instance exit codes:"
    for ($i = 0; $i -lt $procInfos.Count; $i++) {
        Write-Host ("  P{0}: {1}" -f ($i + 1), $procInfos[$i].Proc.ExitCode)
    }
    Write-Host ""
    Write-Host ("Processes killed at end: " + $killedCount)

    if ($fatalFound) {
        Write-Host ("fatal: in instances: " + ($fatalInstances -join ", "))
    }

    $exitCode = if ($allOk) { 0 } else { 1 }
}
finally {
    if ($relayProc -and -not $relayProc.HasExited) {
        try { Stop-Process -Id $relayProc.Id -Force } catch { }
    }
    foreach ($p in $procInfos) {
        if ($p -and $p.Proc -and -not $p.Proc.HasExited) {
            try { Stop-Process -Id $p.Proc.Id -Force } catch { }
        }
    }
}

exit $exitCode
