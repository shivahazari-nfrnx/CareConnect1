<#
.SYNOPSIS
    Build and flash one CareConnect board with the settings for its place in the building.

.DESCRIPTION
    Every board gets its own build folder (build-<board>) and its own sdkconfig, made fresh
    each time from the project's sdkconfig plus boards\common.cfg, boards\<board>.cfg and
    (with -Bench) boards\bench.cfg. The network key comes from boards\network_key.txt.
    After building, the script reads the settings back from the build and stops if any of
    them did not take, so a board is never flashed with another board's settings.

    Run it from an ESP-IDF PowerShell (where idf.py works), in the project folder.

.EXAMPLE
    .\cc_build.ps1 -NewKey
    Makes boards\network_key.txt with a new random key (once per building).

.EXAMPLE
    .\cc_build.ps1 hub -Port COM7
    .\cc_build.ps1 relay2 -Port COM3 -Monitor
    .\cc_build.ps1 patient2 -Id 0x2005 -Port COM4
    .\cc_build.ps1 relay1 -Port COM3 -Bench -Monitor     # with PRG-button test calls
    .\cc_build.ps1 patient1 -Id 0x1001 -Port COM5 -AutoTest 180   # TEST: presses itself every ~3 min
    .\cc_build.ps1 patient1 -Id 0x1003 -Port COM5 -AutoTest 300 -Random   # TEST: random quiet calls, bursts
    .\cc_build.ps1 patient1 -Id 0x1001 -Port COM5 -AutoTest 600 -Random -MaxPerHour 20   # TEST: 3 buttons share one relay
                                                                         # and long silences, max 60 calls an hour

.EXAMPLE
    .\cc_build.ps1 relay3 -DryRun
    Writes build-relay3\sdkconfig and shows the idf.py command without running it.
#>
[CmdletBinding()]
param(
    [Parameter(Position = 0)]
    [ValidateSet('hub', 'relay1', 'relay2', 'relay3', 'patient1', 'patient2', 'patient3', 'patient1_nokey2')]
    [string]$Board,
    [string]$Port,
    [string]$Id,
    [switch]$Bench,
    [int]$AutoTest = 0,
    [switch]$Random,
    [int]$MaxPerHour = 0,
    [switch]$Monitor,
    [switch]$BuildOnly,
    [switch]$DryRun,
    [switch]$NewKey
)

$ErrorActionPreference = 'Stop'
$Root      = $PSScriptRoot
$BoardsDir = Join-Path $Root 'boards'
$KeyFile   = Join-Path $BoardsDir 'network_key.txt'
$BenchKey  = '6b3e1c9a52f04d87a1e6c3b9d2f05e74'   # the public default in components/radio/Kconfig

function Fail([string]$msg) {
    Write-Host ''
    Write-Host "STOPPED: $msg" -ForegroundColor Red
    exit 1
}

# ---------------------------------------------------------------------------
# -NewKey: one random network key for the whole building
# ---------------------------------------------------------------------------
if ($NewKey) {
    if (Test-Path $KeyFile) {
        Fail "boards\network_key.txt already exists. Delete it first if you really want a new key (then flash EVERY board again)."
    }
    $bytes = New-Object byte[] 16
    $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
    $rng.GetBytes($bytes)
    $hex = -join ($bytes | ForEach-Object { $_.ToString('x2') })
    [System.IO.File]::WriteAllText($KeyFile, $hex)
    Write-Host 'New network key saved in boards\network_key.txt.' -ForegroundColor Green
    Write-Host 'Flash every board again so they all use it. Keep this file out of chats, emails and shared folders.'
    exit 0
}

if (-not $Board) { Fail 'Name the board: hub, relay1, relay2, relay3, patient1, patient2 or patient3 (patient1_nokey2 = test build with key 2 off).' }
if (-not ($BuildOnly -or $DryRun) -and -not $Port) { Fail 'Give the board''s port, for example -Port COM3 (see Device Manager or "mode").' }

# ---------------------------------------------------------------------------
# Settings: common.cfg, then <board>.cfg, then bench.cfg
# ---------------------------------------------------------------------------
function Read-Cfg([string]$path) {
    if (-not (Test-Path $path)) { Fail "Missing $path" }
    $map = [ordered]@{}
    foreach ($line in Get-Content $path) {
        $t = $line.Trim()
        if ($t -eq '' -or $t.StartsWith('#')) { continue }
        $pair = $t -split '=', 2
        if ($pair.Count -ne 2) { Fail "Bad line in ${path}: $t" }
        $map[$pair[0].Trim()] = $pair[1].Trim()
    }
    return $map
}

$cfg = [ordered]@{}
$sources = @('common.cfg', "$Board.cfg")
if ($Bench) { $sources += 'bench.cfg' }
foreach ($f in $sources) {
    $m = Read-Cfg (Join-Path $BoardsDir $f)
    foreach ($k in $m.Keys) { $cfg[$k] = $m[$k] }
}
$role  = $cfg['ROLE'];  $cfg.Remove('ROLE')
$floor = $cfg['FLOOR']; $cfg.Remove('FLOOR')
if ($role -notin @('hub', 'relay', 'patient')) { Fail "boards\$Board.cfg needs ROLE=hub, relay or patient." }

# Device ID
if ($role -eq 'patient') {
    if (-not $Id) { Fail "A patient button needs its own ID, for example -Id 0x${floor}001 (floor $floor, bed 1)." }
    if ($Id -notmatch '^0x[0-9A-Fa-f]{4}$') { Fail "ID must look like 0x${floor}005 (0x and 4 hex digits)." }
    $n = [Convert]::ToInt32($Id.Substring(2), 16)
    if ($n -lt 0x0200 -or $n -gt 0xEFFF) { Fail 'Patient IDs must be between 0x0200 and 0xEFFF.' }
    if ($Id.Substring(2, 1) -ne $floor) {
        Write-Host "Note: $Id does not start with $floor. Floor $floor buttons are 0x${floor}001 to 0x${floor}099 (bed 5 = 0x${floor}005)." -ForegroundColor Yellow
    }
    $cfg['CONFIG_CC_PATIENT_ID'] = '0x' + $Id.Substring(2).ToUpper()
} elseif ($Id) {
    if ($role -ne 'relay' -or $Id -notmatch '^0x[Ff][0-9A-Fa-f]{3}$') { Fail '-Id is for patient buttons (or a relay ID like 0xF202).' }
    $cfg['CONFIG_CC_RELAY_ID'] = '0x' + $Id.Substring(2).ToUpper()
}
# Automatic test calls (patient only). Always written, so a build without -AutoTest switches them off.
if ($AutoTest -ne 0 -and $role -ne 'patient') { Fail '-AutoTest is for patient buttons only.' }
if ($role -eq 'patient') {
    if ($AutoTest -ne 0 -and ($AutoTest -lt 60 -or $AutoTest -gt 3600)) {
        Fail '-AutoTest is the seconds between automatic calls: 60 to 3600 (use 180 or more with three buttons on one relay).'
    }
    $cfg['CONFIG_CC_PATIENT_AUTOTEST_S'] = "$AutoTest"
    # -Random: quiet calls averaging -AutoTest seconds, bursts and long silences (always written, so
    # a build without -Random switches it off)
    if ($Random -and $AutoTest -eq 0) { Fail '-Random needs -AutoTest <seconds> (the average wait between single calls, for example -AutoTest 300).' }
    $cfg['CONFIG_CC_PATIENT_AUTOTEST_RANDOM'] = $(if ($Random) { 'y' } else { 'n' })
    # -MaxPerHour: cap on test calls in any 60 minutes (random mode). Three buttons on one relay: 20 each.
    if ($MaxPerHour -ne 0) {
        if (-not $Random) { Fail '-MaxPerHour works with -Random only.' }
        if ($MaxPerHour -lt 1 -or $MaxPerHour -gt 240) { Fail '-MaxPerHour is 1 to 240 calls an hour (20 each for three buttons on one relay).' }
        $cfg['CONFIG_CC_PATIENT_AUTOTEST_MAX_PER_HOUR'] = "$MaxPerHour"
    }
} elseif ($Random) {
    Fail '-Random is for patient buttons only (with -AutoTest).'
}
if ($role -eq 'relay' -and $Bench) {
    $cfg['CONFIG_CC_RELAY_TEST_SRC_ID'] = "0x${floor}0FE"
}

# Network key
if (Test-Path $KeyFile) {
    $key = ([System.IO.File]::ReadAllText($KeyFile)).Trim().ToLower()
    if ($key -notmatch '^[0-9a-f]{32}$') { Fail 'boards\network_key.txt must hold 32 hex characters (make one with -NewKey).' }
    if ($key -eq $BenchKey -and -not $Bench) { Fail 'boards\network_key.txt holds the public bench key. Make a real one with -NewKey.' }
    $keySource = 'boards\network_key.txt'
} elseif ($Bench) {
    $key = $BenchKey
    $keySource = 'bench default (no boards\network_key.txt)'
    Write-Host 'Note: no boards\network_key.txt, so the public bench key is used. Fine on the bench only.' -ForegroundColor Yellow
} else {
    Fail 'No boards\network_key.txt. Run  .\cc_build.ps1 -NewKey  once, or add -Bench for a bench build.'
}
$cfg['CONFIG_CC_LORA_NETWORK_KEY'] = '"' + $key + '"'

# ---------------------------------------------------------------------------
# Board sdkconfig: project sdkconfig + the settings above
# ---------------------------------------------------------------------------
$base = Join-Path $Root 'sdkconfig'
if (-not (Test-Path $base)) { Fail 'No sdkconfig in the project folder. Build once with plain "idf.py build" first.' }

$buildDir = Join-Path $Root "build-$Board"
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null
$sdk = Join-Path $buildDir 'sdkconfig'

$lines = New-Object System.Collections.Generic.List[string]
foreach ($l in Get-Content $base) { $lines.Add($l) }
foreach ($k in $cfg.Keys) {
    $v = $cfg[$k]
    $new = if ($v -eq 'n') { "# $k is not set" } else { "$k=$v" }
    $set = "^$([regex]::Escape($k))="
    $unset = "# $k is not set"
    $found = $false
    for ($i = 0; $i -lt $lines.Count; $i++) {
        if ($lines[$i] -match $set -or $lines[$i] -eq $unset) { $lines[$i] = $new; $found = $true; break }
    }
    if (-not $found) { $lines.Add($new) }
}
[System.IO.File]::WriteAllLines($sdk, $lines)

# ---------------------------------------------------------------------------
# idf.py
# ---------------------------------------------------------------------------
$roleArgs = @('-D', 'CC_ROLE_RELAY=0', '-D', 'CC_ROLE_HUB=0', '-D', 'CC_ROLE_STRESS=0')
if ($role -eq 'relay') { $roleArgs[1] = 'CC_ROLE_RELAY=1' }
if ($role -eq 'hub')   { $roleArgs[3] = 'CC_ROLE_HUB=1' }
$common = @('-B', $buildDir, '-D', "SDKCONFIG=$sdk") + $roleArgs
$portShown = if ($Port) { $Port } else { 'COMx' }
$action = if ($BuildOnly) { @('build') } else { @('-p', $portShown, 'flash') }

$label = "$Board ($role, floor $floor" + $(if ($role -eq 'patient') { ", ID $($cfg['CONFIG_CC_PATIENT_ID'])" } else { '' }) + $(if ($Bench) { ', bench' } else { '' }) + $(if ($AutoTest -and $Random) { ", AUTO TEST random, ~$AutoTest s" } elseif ($AutoTest) { ", AUTO TEST every $AutoTest s" } else { '' }) + ')'
Write-Host ''
Write-Host "Board: $label" -ForegroundColor Cyan

if ($DryRun) {
    Write-Host "Settings written to $sdk"
    Write-Host ('Would run: idf.py ' + (($common + $action) -join ' '))
    exit 0
}

# ESP-IDF not loaded in this window: load it (IDF_PATH, or the newest install under C:\Espressif)
if (-not (Get-Command idf.py -ErrorAction SilentlyContinue)) {
    $export = $null
    if ($env:IDF_PATH -and (Test-Path (Join-Path $env:IDF_PATH 'export.ps1'))) {
        $export = Join-Path $env:IDF_PATH 'export.ps1'
    } else {
        $found = Get-ChildItem 'C:\Espressif\frameworks\esp-idf-v*\export.ps1' -ErrorAction SilentlyContinue |
                 Sort-Object FullName -Descending | Select-Object -First 1
        if ($found) { $export = $found.FullName }
    }
    if (-not $export) {
        Fail 'idf.py not found. Open the "ESP-IDF PowerShell" from the Start menu, or run  . <esp-idf folder>\export.ps1  first.'
    }
    # export.ps1 looks for a Python environment named after the "python" on PATH. If that is a
    # different version (for example 3.14) from the one ESP-IDF was installed with, point it at
    # the installed environment, as the ESP-IDF Start-menu shortcut does.
    if (-not $env:IDF_TOOLS_PATH -and (Test-Path 'C:\Espressif\python_env')) { $env:IDF_TOOLS_PATH = 'C:\Espressif' }
    if (-not $env:IDF_PYTHON_ENV_PATH -and $env:IDF_TOOLS_PATH) {
        $ver = Split-Path (Split-Path $export -Parent) -Leaf          # esp-idf-v5.5.6
        $mm = if ($ver -match 'v(\d+\.\d+)') { $Matches[1] } else { '' }   # 5.5
        $envDir = Get-ChildItem (Join-Path $env:IDF_TOOLS_PATH 'python_env') -Directory -Filter "idf${mm}_py*_env" -ErrorAction SilentlyContinue |
                  Where-Object { Test-Path (Join-Path $_.FullName 'Scripts\python.exe') } |
                  Sort-Object Name -Descending | Select-Object -First 1
        if ($envDir) { $env:IDF_PYTHON_ENV_PATH = $envDir.FullName }
    }
    Write-Host "Loading ESP-IDF from $export ..." -ForegroundColor Yellow
    if ($env:IDF_PYTHON_ENV_PATH) { Write-Host "  Python environment: $env:IDF_PYTHON_ENV_PATH" -ForegroundColor Yellow }
    . $export | Out-Null
    if (-not (Get-Command idf.py -ErrorAction SilentlyContinue)) {
        Fail "Loaded $export but idf.py is still not found. Open the ""ESP-IDF PowerShell"" from the Start menu instead."
    }
}

# Build only first, so the settings can be checked before anything is flashed
& idf.py @common build
if ($LASTEXITCODE -ne 0) { Fail "Build failed (idf.py exit $LASTEXITCODE)." }

# ---------------------------------------------------------------------------
# Check the build really has this board's settings
# ---------------------------------------------------------------------------
$hdr = Join-Path $buildDir 'config\sdkconfig.h'
if (-not (Test-Path $hdr)) { Fail "Build did not produce $hdr" }
$defs = @{}
foreach ($l in Get-Content $hdr) {
    if ($l -match '^#define (CONFIG_\w+) (.*)$') { $defs[$Matches[1]] = $Matches[2].Trim() }
}
$bad = @()
foreach ($k in $cfg.Keys) {
    $want = $cfg[$k]
    $have = $defs[$k]
    if ($want -eq 'n') { if ($null -ne $have) { $bad += "$k is on" }; continue }
    if ($want -eq 'y') { $want = '1' }
    if ($null -eq $have) {
        # A setting that depends on one that is off is left out of the build on purpose
        if ($k -eq 'CONFIG_CC_RADIO_AIRTIME_CALLS_OVER_LIMIT') { continue }
        $bad += "$k missing"; continue
    }
    if ($have.ToLower() -ne $want.ToLower()) {
        if ($k -eq 'CONFIG_CC_LORA_NETWORK_KEY') { $bad += "$k does not match the key file" }
        else { $bad += "$k is $have, wanted $want" }
    }
}
if ($bad.Count -gt 0) {
    Fail ("The build did not take these settings (nothing was flashed):`n  " + ($bad -join "`n  "))
}

function Mhz($hz) { if ($hz -eq $null -or $hz -eq '0') { return '-' }; return ('{0:N4} MHz' -f ([double]$hz / 1e6)) }
Write-Host ''
Write-Host 'Settings checked in the build:' -ForegroundColor Green
Write-Host ('  Role / floor        : {0} / {1}' -f $role, $floor)
switch ($role) {
    'hub'     { Write-Host ('  Hub link channel    : {0} at SF{1}' -f (Mhz $defs['CONFIG_CC_LORA_FREQ_HZ']), $defs['CONFIG_CC_LORA_HUB_SF']) }
    'relay'   {
        Write-Host ('  Relay ID            : {0}' -f $defs['CONFIG_CC_RELAY_ID'])
        Write-Host ('  Floor channel       : {0} at SF{1}' -f (Mhz $defs['CONFIG_CC_LORA_FREQ_HZ']), $defs['CONFIG_CC_LORA_SF'])
        $up = $defs['CONFIG_CC_RELAY_UPSTREAM_FREQ_HZ']; if ($up -eq '0') { $up = $defs['CONFIG_CC_LORA_FREQ_HZ'] }
        Write-Host ('  Hub link            : {0} at SF{1}' -f (Mhz $up), $defs['CONFIG_CC_LORA_HUB_SF'])
        Write-Host ('  Test calls (PRG)    : {0}' -f $(if ($defs.ContainsKey('CONFIG_CC_RELAY_TEST_CALLS')) { "on, ID $($defs['CONFIG_CC_RELAY_TEST_SRC_ID'])" } else { 'off' }))
    }
    'patient' {
        Write-Host ('  Button ID           : {0}' -f $defs['CONFIG_CC_PATIENT_ID'])
        Write-Host ('  Floor channel       : {0}' -f (Mhz $defs['CONFIG_CC_LORA_FREQ_HZ']))
        Write-Host ('  Backup channel      : {0}' -f (Mhz $defs['CONFIG_CC_PATIENT_BACKUP_FREQ_HZ']))
        $at = $defs['CONFIG_CC_PATIENT_AUTOTEST_S']
        if ($at -and $at -ne '0' -and $defs.ContainsKey('CONFIG_CC_PATIENT_AUTOTEST_RANDOM')) {
            Write-Host ('  AUTOMATIC TEST CALLS: RANDOM, single calls ~{0} s apart, bursts up to {1} calls ({2} % chance),' -f $at, $defs['CONFIG_CC_PATIENT_AUTOTEST_BURST_MAX'], $defs['CONFIG_CC_PATIENT_AUTOTEST_BURST_PCT']) -ForegroundColor Yellow
            Write-Host ('                        long silences ({0} %), max {1} calls in any 60 min (test only: reflash without -AutoTest for real use)' -f $defs['CONFIG_CC_PATIENT_AUTOTEST_LULL_PCT'], $defs['CONFIG_CC_PATIENT_AUTOTEST_MAX_PER_HOUR']) -ForegroundColor Yellow
        }
        elseif ($at -and $at -ne '0') { Write-Host ('  AUTOMATIC TEST CALLS: every {0} s (test only: reflash without -AutoTest for real use)' -f $at) -ForegroundColor Yellow }
        else { Write-Host  '  Automatic test calls: off' }
        Write-Host ('  Keys 1-6 on GPIO    : {0} {1} {2} {3} {4} {5}' -f $defs['CONFIG_CC_BTN_EMERGENCY'], $defs['CONFIG_CC_BTN_NURSE'], $defs['CONFIG_CC_BTN_FOOD'], $defs['CONFIG_CC_BTN_CLEANER'], $defs['CONFIG_CC_BTN_KEY5'], $defs['CONFIG_CC_BTN_KEY6'])
    }
}
$pm = [int]$defs['CONFIG_CC_RADIO_AIRTIME_PERMILLE']
Write-Host ('  Airtime limit       : {0}.{1} % an hour' -f [math]::Floor($pm / 10), ($pm % 10))
Write-Host ('  Network key         : {0}' -f $keySource)
Write-Host ''

if ($BuildOnly) { exit 0 }

& idf.py @common @action
if ($LASTEXITCODE -ne 0) { Fail "Flashing failed (idf.py exit $LASTEXITCODE). Check the port and the USB cable." }
Write-Host "Flashed $label on $Port." -ForegroundColor Green

if ($Monitor) {
    & idf.py @common -p $Port monitor
}
