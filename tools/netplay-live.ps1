param(
    [Parameter(Mandatory=$true)] [string]$Relay,
    [Parameter(Mandatory=$true)] [string]$Room,
    [string]$Password = "",
    [int]$Players = 3,
    [string]$Save = "",
    [string]$Rom = (Join-Path $PSScriptRoot '..\build\release\kq9e\rom.nds'),
    [string]$Module = (Join-Path $PSScriptRoot '..\build\release\kq9e\game\kq9e_game.dll'),
    [int]$Frames = 36000,
    [double]$Fps = 60,
    [string]$Script = "",
    [int]$InputAfter = 6000
)

$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$headless = Join-Path $root "build\release\kq9e\kq9e-headless.exe"

if (-not (Test-Path $headless)) { Write-Host "missing $headless"; exit 1 }
if ($Save -eq "") { Write-Host "missing -Save"; exit 1 }
if (-not (Test-Path $Save)) { Write-Host "missing save $Save"; exit 1 }

$ts = Get-Date -Format "yyyyMMddHHmmss"
$work = Join-Path $env:TEMP ("opencode\netplay-live-" + $ts)
New-Item -ItemType Directory -Force -Path (Join-Path $env:TEMP "opencode") | Out-Null
New-Item -ItemType Directory -Force -Path $work | Out-Null

for ($i = 1; $i -le $Players; $i++) {
    $sp = Join-Path $work ("save_P" + $i + ".sav")
    Copy-Item -Path $Save -Destination $sp
    $inputPath = Join-Path $work ("input_P" + $i + ".txt")
    [System.IO.File]::WriteAllText($inputPath, "-")
}

for ($i = 1; $i -le $Players; $i++) {
    $saves_i = Join-Path $work ("save_P" + $i + ".sav")
    $errs_i  = Join-Path $work ("stderr_P" + $i + ".log")
    $outs_i  = Join-Path $work ("stdout_P" + $i + ".log")
    $inp_i   = Join-Path $work ("input_P" + $i + ".txt")

    $env:KQ9E_NET = "$Relay/$Room/P$i"
    $env:KQ9E_NET_PASS = $Password
    $env:KQ9E_NET_LOG = "1"
    $env:KQ9E_NET_ROLLBACK = "1"
    if ($Fps -gt 0) { $env:KQ9E_HEADLESS_FPS = "$Fps" } else { Remove-Item Env:KQ9E_HEADLESS_FPS -ErrorAction SilentlyContinue }

    $argList = @("--rom", $Rom, "--module", $Module, "--frames", $Frames, "--save", $saves_i, "--input-file", $inp_i, "--shot-every", "0")
    if ($Script -ne "") {
        $argList += @("--script", $Script, "--input-after", "$InputAfter")
    }

    Start-Process -FilePath $headless -ArgumentList $argList -WorkingDirectory $root `
        -RedirectStandardError $errs_i -RedirectStandardOutput $outs_i -WindowStyle Hidden | Out-Null
}

Write-Host "Run folder: $work"
Write-Host "Input files:"
for ($i = 1; $i -le $Players; $i++) {
    $inp_i = Join-Path $work ("input_P" + $i + ".txt")
    Write-Host "  $inp_i"
}
Write-Host ""
Write-Host "Drive a joiner with: echo LEFT > <run>\input_P2.txt   (use - for no buttons, or e.g. ""A B RIGHT"", ""TOUCH:100,200"")"