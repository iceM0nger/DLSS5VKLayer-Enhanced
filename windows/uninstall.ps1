# Removes what install.ps1 put in place: the registry entries and %LOCALAPPDATA%\dlssnr\layer.
# The NVIDIA DLLs (dlssnr\binaries), the settings and the logs are left alone.
#
#   powershell -ExecutionPolicy Bypass -File uninstall.ps1
$key  = 'HKCU:\SOFTWARE\Khronos\Vulkan\ImplicitLayers'
$dest = Join-Path $env:LOCALAPPDATA 'dlssnr\layer'
foreach ($name in 'VkLayer_NV_dlssnr.json', 'VkLayer_NV_dlssnr_auto.json') {
    Remove-ItemProperty -Path $key -Name (Join-Path $dest $name) -ErrorAction SilentlyContinue
}
Remove-Item -Recurse -Force $dest -ErrorAction SilentlyContinue
if (Test-Path $dest) { Write-Warning "Some files are in use; close games and the helper, then run this again." }
else { Write-Host "Uninstalled." }
