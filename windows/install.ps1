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
} catch {
    throw "Copy failed. Close every game and the helper (it may hold the DLL), then run this again. $_"
}

# The loader reads every value under the key: the name is the manifest's path, 0 means enabled.
New-Item -Force $key -ErrorAction SilentlyContinue | Out-Null
$manifest = Join-Path $dest 'VkLayer_NV_dlssnr.json'
$auto     = Join-Path $dest 'VkLayer_NV_dlssnr_auto.json'
New-ItemProperty -Path $key -Name $manifest -Value 0 -PropertyType DWord -Force | Out-Null
if ($AutoInject) {
    New-ItemProperty -Path $key -Name $auto -Value 0 -PropertyType DWord -Force | Out-Null
} else {
    Remove-ItemProperty -Path $key -Name $auto -ErrorAction SilentlyContinue
}

Write-Host "Installed to $dest"
Write-Host "Layer registered: $manifest"
if ($AutoInject) { Write-Host "Auto-inject registered: $auto" }
if (-not (Test-Path (Join-Path $env:LOCALAPPDATA 'dlssnr\binaries\nvngx_dlssnr.dll'))) {
    Write-Warning "nvngx_dlssnr.dll is not in $env:LOCALAPPDATA\dlssnr\binaries yet; the helper needs it."
}
