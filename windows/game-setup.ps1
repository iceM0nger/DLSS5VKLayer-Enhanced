# Sets up a DX12 / DX11 game on native Windows so our Vulkan layer can reach it: vkd3d-proton (DX12) and
# DXVK (DXGI + DX11) are copied next to the game's .exe, and the game then draws through Vulkan.
#
#   powershell -ExecutionPolicy Bypass -File game-setup.ps1 -Game "D:\...\Binaries\Win64"
#   powershell -ExecutionPolicy Bypass -File game-setup.ps1 -Game "D:\...\Binaries\Win64" -Undo
#
# -Game        the folder with the game's .exe (or the .exe itself, or the game's install folder: an
#              Unreal game's ...\Binaries\Win64\*-Shipping.exe is then found by itself)
# -Undo        removes the four files, puts back what they replaced and takes out the Engine.ini line
# -HideDriverWarning  Unreal games: also turn off the driver warning box in Engine.ini (see below)
#
# Experimental: vkd3d-proton's own README calls native Windows use developer testing. Tested with Dune:
# Awakening (single player). Not for games with anti-cheat: changed DLLs in the game folder can get an
# account banned.
#
# Unreal games: DXVK shows the NVIDIA card to the game as an AMD one (that keeps the game off NVIDIA-only
# paths that would crash on a vkd3d device), so Unreal warns about an "AMD driver with known issues".
# -HideDriverWarning adds r.WarnOfBadDrivers=0 under [SystemSettings] in the game's Engine.ini to stop it.
# Off by default: in Dune: Awakening the box is what keeps the game alive. Without it (box off) the game
# loses the GPU on its first frame, with our layer or without; clicking OK on the box gives it the time
# it needs. A 2-4 s wait in the layer at the same point did not help.
param(
    [Parameter(Mandatory = $true)][string]$Game,
    [switch]$Undo,
    [switch]$HideDriverWarning
)
$ErrorActionPreference = 'Stop'

# ── the DLLs: beside this script in the package (vkd3d\), or in the repository's third_party ──────────
$files = [ordered]@{
    'dxgi.dll'      = @('vkd3d\dxgi.dll', '..\third_party\dxvk\3.2.1\x64\dxgi.dll')
    'd3d11.dll'     = @('vkd3d\d3d11.dll', '..\third_party\dxvk\3.2.1\x64\d3d11.dll')
    'd3d12.dll'     = @('vkd3d\d3d12.dll', '..\third_party\vkd3d-proton\3.2\x64\d3d12.dll')
    'd3d12core.dll' = @('vkd3d\d3d12core.dll', '..\third_party\vkd3d-proton\3.2\x64\d3d12core.dll')
}

function Find-Source([string[]]$candidates) {
    foreach ($c in $candidates) {
        $p = Join-Path $PSScriptRoot $c
        if (Test-Path $p) { return (Resolve-Path $p).Path }
    }
    return $null
}

# ── the game folder ───────────────────────────────────────────────────────────────────────────────
if (-not (Test-Path $Game)) { throw "Not found: $Game" }
$item = Get-Item $Game
$dir = if ($item.PSIsContainer) { $item.FullName } else { $item.DirectoryName }
if (-not (Get-ChildItem -Path $dir -Filter *.exe -File -ErrorAction SilentlyContinue)) {
    # An install folder: look for an Unreal game's shipping exe below it.
    $ship = Get-ChildItem -Path $dir -Recurse -Filter '*-Shipping.exe' -File -ErrorAction SilentlyContinue |
        Where-Object { $_.DirectoryName -like '*\Binaries\Win64' } | Select-Object -First 1
    if (-not $ship) { throw "No .exe in $dir (and no ...\Binaries\Win64\*-Shipping.exe below it). Give the folder with the game's .exe." }
    $dir = $ship.DirectoryName
}
$backup = Join-Path $dir 'dlssnr-backup'
$record = Join-Path $backup 'setup.txt'
Write-Host "Game folder: $dir"

# ── Unreal's Engine.ini ───────────────────────────────────────────────────────────────────────────
# <Project>\Binaries\Win64 -> %LOCALAPPDATA%\<Project>\Saved\Config\Windows*\Engine.ini
function Find-EngineIni([string]$win64) {
    if ($win64 -notlike '*\Binaries\Win64') { return $null }
    $project = Split-Path -Leaf (Split-Path -Parent (Split-Path -Parent $win64))
    $cfg = Join-Path $env:LOCALAPPDATA "$project\Saved\Config"
    foreach ($sub in 'Windows', 'WindowsClient', 'WindowsNoEditor') {
        $ini = Join-Path $cfg "$sub\Engine.ini"
        if (Test-Path $ini) { return $ini }
    }
    # The game has not written its config yet: make the first one Unreal reads.
    if (Test-Path (Join-Path $env:LOCALAPPDATA "$project\Saved")) { return (Join-Path $cfg 'Windows\Engine.ini') }
    return $null
}

$iniLine = 'r.WarnOfBadDrivers=0'

function Add-IniLine([string]$ini) {
    $text = if (Test-Path $ini) { [IO.File]::ReadAllText($ini) } else { '' }
    if ($text -match '(?m)^\s*r\.WarnOfBadDrivers\s*=') { return 'present' }
    $nl = if ($text -match "`r`n") { "`r`n" } else { "`n" }
    $header = '(?m)^\[SystemSettings\][ \t]*(\r?\n|\z)'
    if ($text -match $header) {
        $text = ([regex]$header).Replace($text, "[SystemSettings]$nl$iniLine$nl", 1)
        $how = 'line'
    } else {
        if ($text.Length -gt 0 -and -not $text.EndsWith("`n")) { $text += $nl }
        $text += "$nl[SystemSettings]$nl$iniLine$nl"
        $how = 'section'
    }
    New-Item -ItemType Directory -Force (Split-Path -Parent $ini) | Out-Null
    [IO.File]::WriteAllText($ini, $text, (New-Object Text.UTF8Encoding($false)))
    return $how
}

function Remove-IniLine([string]$ini, [string]$how) {
    if (-not (Test-Path $ini)) { return }
    $text = [IO.File]::ReadAllText($ini)
    $text = [regex]::Replace($text, '(?m)^[ \t]*r\.WarnOfBadDrivers[ \t]*=[ \t]*0[ \t]*(\r?\n|\z)', '')
    if ($how -eq 'section') {
        # The section the script added, if nothing else went into it since.
        $text = [regex]::Replace($text, '(?m)(\r?\n)?^\[SystemSettings\][ \t]*(\r?\n|\z)(?=\s*(\[|\z))', '')
    }
    [IO.File]::WriteAllText($ini, $text, (New-Object Text.UTF8Encoding($false)))
}

# ── undo ──────────────────────────────────────────────────────────────────────────────────────────
if ($Undo) {
    if (-not (Test-Path $record)) { throw "Nothing to undo: $record is missing (the script was not run on this folder)." }
    $lines = Get-Content $record
    foreach ($l in $lines) {
        if ($l -match '^installed=(.+)$') {
            $f = Join-Path $dir $Matches[1]
            if (Test-Path $f) { Remove-Item -Force $f; Write-Host "Removed $($Matches[1])" }
        }
    }
    foreach ($l in $lines) {
        if ($l -match '^replaced=(.+)$') {
            Move-Item -Force (Join-Path $backup $Matches[1]) (Join-Path $dir $Matches[1])
            Write-Host "Put back the game's own $($Matches[1])"
        }
        if ($l -match '^ini=(section|line)\|(.+)$') {
            Remove-IniLine $Matches[2] $Matches[1]
            Write-Host "Took $iniLine out of $($Matches[2])"
        }
    }
    Remove-Item -Recurse -Force $backup
    Write-Host 'Undone.'
    exit 0
}

# ── set up ────────────────────────────────────────────────────────────────────────────────────────
if (Test-Path $record) { throw "Already set up ($record). Run with -Undo first to set it up again." }
$sources = @{}
foreach ($name in $files.Keys) {
    $s = Find-Source $files[$name]
    if (-not $s) { throw "$name was not found beside this script (vkd3d\$name) or in third_party." }
    $sources[$name] = $s
}
if (Test-Path (Join-Path $dir 'dxgi.chain.dll')) {
    Write-Warning "dxgi.chain.dll is here: the dlssnr DX hook test (dx\dxgi.dll) is still set up. Undo that first (delete dxgi.dll, rename dxgi.chain.dll back to dxgi.dll)."
    throw 'Stopped.'
}

New-Item -ItemType Directory -Force $backup | Out-Null
$out = New-Object System.Collections.Generic.List[string]
$out.Add("# dlssnr game-setup.ps1, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'). game-setup.ps1 -Undo reads this file.")
try {
    foreach ($name in $files.Keys) {
        $target = Join-Path $dir $name
        if (Test-Path $target) {
            Move-Item -Force $target (Join-Path $backup $name)
            $out.Add("replaced=$name")
            Write-Host "Kept the game's own $name in dlssnr-backup"
        }
        Copy-Item -Force $sources[$name] $target
        Unblock-File -Path $target -ErrorAction SilentlyContinue
        $out.Add("installed=$name")
        Write-Host "Copied $name"
    }
    if ($HideDriverWarning) {
        $ini = Find-EngineIni $dir
        if ($ini) {
            $how = Add-IniLine $ini
            if ($how -eq 'present') { Write-Host "Engine.ini already sets r.WarnOfBadDrivers: left alone ($ini)" }
            else { $out.Add("ini=$how|$ini"); Write-Host "Added $iniLine to $ini" }
        } else {
            Write-Host 'Not an Unreal game (or its Engine.ini was not found): the AMD-driver warning, if any, is left as it is.'
        }
    } else {
        Write-Host "Unreal's driver warning box (if the game shows one) is left on: click OK on it. It is what keeps"
        Write-Host 'Dune: Awakening from crashing at start (see -HideDriverWarning in the script).'
    }
} finally {
    # Written even when a step failed, so -Undo can take back what was done.
    Set-Content -Path $record -Value $out -Encoding UTF8
}
Write-Host ''
Write-Host 'Done. Start the game; with Auto-inject on, Inject wakes the layer as in any Vulkan game.'
Write-Host "To undo: game-setup.ps1 -Game `"$dir`" -Undo"
