# Removes what install.ps1 put in place: the registry entries, %LOCALAPPDATA%\dlssnr\layer, the window
# (%LOCALAPPDATA%\dlssnr\gui), its Start menu entry and its startup entry.
# The NVIDIA DLLs (dlssnr\binaries), the settings and the logs are left alone.
#
#   powershell -ExecutionPolicy Bypass -File uninstall.ps1
$key  = 'HKCU:\SOFTWARE\Khronos\Vulkan\ImplicitLayers'
$dest = Join-Path $env:LOCALAPPDATA 'dlssnr\layer'
foreach ($name in 'VkLayer_NV_dlssnr.json', 'VkLayer_NV_dlssnr_auto.json') {
    Remove-ItemProperty -Path $key -Name (Join-Path $dest $name) -ErrorAction SilentlyContinue
}
Remove-Item -Recurse -Force $dest -ErrorAction SilentlyContinue
$gui = Join-Path $env:LOCALAPPDATA 'dlssnr\gui'
Remove-Item -Recurse -Force $gui -ErrorAction SilentlyContinue
Remove-Item -Force (Join-Path ([Environment]::GetFolderPath('Programs')) 'DLSS5-NR-VKLayer Enhanced.lnk') -ErrorAction SilentlyContinue
Remove-ItemProperty -Path 'HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run' -Name 'DLSS5-NR-VKLayer Enhanced' -ErrorAction SilentlyContinue
if ((Test-Path $dest) -or (Test-Path $gui)) { Write-Warning "Some files are in use; close games and the helper, then run this again." }
else { Write-Host "Uninstalled." }
