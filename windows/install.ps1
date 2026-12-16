# Installs the DLSS5-NR Vulkan layer and the helper for the current user (WINDOWS_PORT.md stage 1).
#
#   powershell -ExecutionPolicy Bypass -File install.ps1               the layer, on with VKLayer_DLSS5=1
#   powershell -ExecutionPolicy Bypass -File install.ps1 -AutoInject   also in every Vulkan game, asleep
#                                                                      until woken (not for anti-cheat games)
#
# Run it from the folder that holds the built files (build\windows\windows on Linux). No Administrator
# needed: everything goes under %LOCALAPPDATA%\dlssnr and HKCU. The NVIDIA DLLs are not touched; they
# belong in %LOCALAPPDATA%\dlssnr\binaries.
param([switch]$AutoInject)
$ErrorActionPreference = 'Stop'

$src  = $PSScriptRoot
$dest = Join-Path $env:LOCALAPPDATA 'dlssnr\layer'
$key  = 'HKCU:\SOFTWARE\Khronos\Vulkan\ImplicitLayers'
$files = 'VkLayer_NV_dlssnr.dll', 'VkLayer_NV_dlssnr.json', 'VkLayer_NV_dlssnr_auto.json', 'dlssnr_helper.exe'

foreach ($f in $files) {
    if (-not (Test-Path (Join-Path $src $f))) { throw "$f is missing from $src" }
}
New-Item -ItemType Directory -Force $dest | Out-Null
try {
    foreach ($f in $files) { Copy-Item -Force (Join-Path $src $f) $dest }
    # The updater and the DX12 hook come with release zips; a build folder may lack them.
    foreach ($f in 'update.ps1', 'dxgi.dll', 'game-setup.ps1') {
        if (Test-Path (Join-Path $src $f)) { Copy-Item -Force (Join-Path $src $f) $dest }
    }
} catch {
    throw "Copy failed. Close every game and the helper (it may hold the DLL), then run this again. $_"
}

# The loader reads every value under the key: the name is the manifest's path, 0 means enabled.
New-Item -Force $key -ErrorAction SilentlyContinue | Out-Null
$manifest = Join-Path $dest 'VkLayer_NV_dlssnr.json'
$auto     = Join-Path $dest 'VkLayer_NV_dlssnr_auto.json'
New-ItemProperty -Path $key -Name $manifest -Value 0 -PropertyType DWord -Force | Out-Null
# Without -AutoInject an existing auto-inject entry is left alone: a reinstall (an update) must not turn off
# what the window turned on. The window's Auto-inject switch, or uninstall.ps1, removes it.
if ($AutoInject) {
    New-ItemProperty -Path $key -Name $auto -Value 0 -PropertyType DWord -Force | Out-Null
}
$autoOn = $null -ne (Get-ItemProperty -Path $key -Name $auto -ErrorAction SilentlyContinue)

# The settings window (stage 3), when the package has it: gui\bin\dlssnr_gui.exe with GTK beside it.
$guiSrc  = Join-Path $src 'gui'
$guiDest = Join-Path $env:LOCALAPPDATA 'dlssnr\gui'
if (Test-Path (Join-Path $guiSrc 'bin\dlssnr_gui.exe')) {
    try {
        if (Test-Path $guiDest) { Remove-Item -Recurse -Force $guiDest }
        Copy-Item -Recurse -Force $guiSrc $guiDest
    } catch {
        throw "Copying the window failed. Close it (and its tray/startup copy), then run this again. $_"
    }
    $lnk = Join-Path ([Environment]::GetFolderPath('Programs')) 'DLSS5-NR-VKLayer Enhanced.lnk'
    $sh = New-Object -ComObject WScript.Shell
    $s = $sh.CreateShortcut($lnk)
    $s.TargetPath = Join-Path $guiDest 'bin\dlssnr_gui.exe'
    $s.WorkingDirectory = Join-Path $guiDest 'bin'
    $s.Save()
    Write-Host "Window installed to $guiDest (Start menu: DLSS5-NR-VKLayer Enhanced)"
}

# Files from a downloaded zip carry the "from the internet" mark (Zone.Identifier), and SmartScreen stops an
# unsigned exe that has it. These are the files the user chose to install, so the mark is removed from them.
foreach ($d in @($dest, $guiDest)) {
    if (Test-Path $d) { Get-ChildItem -Path $d -Recurse -File | Unblock-File -ErrorAction SilentlyContinue }
}

$stamp = Get-Date -Format 'yyyy-MM-dd HH:mm:ss'
# installed.ini: the window's NEW BUILD stamp and the updater's installed version. A release zip has
# build.ini (version, tag, commit); a build folder has none, and then only the time is known.
$info = [ordered]@{ installed = $stamp }
$buildIni = Join-Path $src 'build.ini'
if (Test-Path $buildIni) {
    foreach ($line in Get-Content -LiteralPath $buildIni) {
        if ($line -match '^\s*(version|tag|commit|built)\s*=\s*(.*?)\s*$') { $info[$Matches[1]] = $Matches[2] }
    }
}
$info['source'] = $src
[IO.File]::WriteAllLines((Join-Path $env:LOCALAPPDATA 'dlssnr\installed.ini'),
    [string[]]($info.Keys | ForEach-Object { "$_=$($info[$_])" }), (New-Object Text.UTF8Encoding $false))
$built = (Get-Item (Join-Path $dest 'VkLayer_NV_dlssnr.dll')).LastWriteTimeUtc.ToString('yyyy-MM-dd HH:mm:ss') + ' UTC'
Write-Host "[$stamp] Installed to $dest"
Write-Host "Layer build: $built (the layer log's 'loaded' line shows the same build time)"
Write-Host "Layer registered: $manifest"
if ($autoOn) { Write-Host "Auto-inject is on: $auto" } else { Write-Host "Auto-inject is off (turn it on in the window)" }
if (-not (Test-Path (Join-Path $env:LOCALAPPDATA 'dlssnr\binaries\nvngx_dlssnr.dll'))) {
    Write-Warning "nvngx_dlssnr.dll is not in $env:LOCALAPPDATA\dlssnr\binaries yet; the helper needs it."
}
