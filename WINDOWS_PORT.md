# Windows port (branch `windows-port`)

DLSS5-NR-VKLayer Enhanced on native Windows: the Vulkan layer, the helper and the Qt window.
ENV_MOD stays Linux only.

## How it fits together on Windows

| Piece | Linux today | Windows |
|---|---|---|
| Layer | `libVkLayer_NV_dlssnr.so`, implicit layer manifest in `~/.local/share/vulkan/implicit_layer.d` | `VkLayer_NV_dlssnr.dll` + JSON manifest, registered under `HKCU\SOFTWARE\Khronos\Vulkan\ImplicitLayers` |
| Helper | Windows program run under Proton/Wine | the same program, run natively (no runner, no `Z:\` paths) |
| Settings | file `/tmp/dlssnr-UID/shm.bin`, mapped by every process | file `%LOCALAPPDATA%\dlssnr\shm.bin`, mapped with `CreateFileMapping` |
| Frames, fast path | dma-buf descriptors (`pidfd_getfd`) | stage 2: `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT` handles, `DuplicateHandle` |
| Frames, fallback | the shared-memory pixel regions | the same, unchanged |
| Hotkeys (F10 / F12) | evdev or XInput2 | `GetAsyncKeyState` |
| OSD stats | NVML + `/proc` | NVML (`nvml.dll`) + `GetSystemTimes`, `GlobalMemoryStatusEx`, `GetProcessMemoryInfo` |
| Window | GTK4 (`gui_gtk`) or Qt (`gui`) | Qt (`gui`) |
| DirectX games | DXVK / VKD3D-Proton inside Proton | the user puts DXVK / vkd3d-proton DLLs beside the game |

## Building

Everything Windows is cross-built on Linux with the existing `meson/cross-clang-mingw64.ini`, the way the
helper is already built. `build/windows/windows/` then holds the whole Windows install: `VkLayer_NV_dlssnr.dll`,
`dlssnr_helper.exe`, the two manifests, `install.ps1` and `uninstall.ps1`. Copy that folder to Windows and run

    powershell -ExecutionPolicy Bypass -File install.ps1

(`-AutoInject` also registers the always-loaded, asleep manifest). It installs to `%LOCALAPPDATA%\dlssnr\layer`
and registers under `HKCU\SOFTWARE\Khronos\Vulkan\ImplicitLayers`; no Administrator. The NVIDIA DLLs go in
`%LOCALAPPDATA%\dlssnr\binaries`. `-Dwindows_layer=false` builds the helper only, as before.

Toolchain notes (found building in a cloud session, Ubuntu 24.04 mingw-w64 13 + clang 18): the layer needs
`-femulated-tls` (MinGW's libstdc++ keeps `std::call_once` state in emulated TLS) and
`-Wl,--allow-multiple-definition` (GCC 13's `_M_replace_cold` is emitted twice); both are in
`windows/meson.build`. Ubuntu's default "win32" thread model lacks `std::call_once`; the posix one is needed.

## Stages

1. **Runs on Windows, slow path.** Shared memory, paths and logs behind a small platform layer
   (`common/platform.h`); the layer builds as a DLL; hotkeys and OSD stats for Windows; the manifest and an
   install script. Frames cross through the shared-memory fallback. Test in the VM: the layer loads, the
   helper starts, settings move between the window and the layer.
2. **Fast path.** GPU memory shared through Win32 handles instead of dma-buf. Test on a real RTX PC.
3. **Helper and window.** The helper's Wine-only parts (runner, `Z:\` paths, `/proc` through Wine) are
   skipped on Windows; the GTK window (`gui_gtk`, the full one: inject, OSD, frame generation, tray) builds for
   Windows and can start and stop the helper.
   **The user's rule: no new interface for Windows.** The existing window is reused as it is; every
   Linux-only function (ENV_MOD, Proton runner, evdev, dma-buf, the autostart entry, and the like) stays
   in place but is greyed out and marked **LINUX ONLY**.
4. **Package.** A zip with the DLLs, the helper, the window, the manifest and `install.ps1` /
   `uninstall.ps1`; a short Windows section in the README.

## Testing

- The VM (no RTX card): install, layer loading, helper start, the settings window, the OSD.
- A friend's RTX PC: the model, frame generation, speed.

## Log

- 2026-11-27: branch made, plan written. Linux-only code found in `layer.cpp` (shm, pidfd, `/proc`,
  `getauxval`), `composition.cpp` (dma-buf), `capture.cpp`, `log.h`, `hotkey.cpp`, `osd/sysstats.h`,
  `gui/mainwindow.cpp`, and the helper's Wine paths.
- 2026-12-07: `enhanced` 0.5.4 (auto-inject, shm v27) merged in. Stage 1 started: `common/platform.h`
  (namespace `dlssnr::plat`) wraps files, folders, the process id and name, the module path, the image id,
  and the shared file (`CreateFileMappingW` + `MapViewOfFile` on Windows, `mmap` on Linux). On Windows the
  shared file is `%LOCALAPPDATA%\dlssnr\shm.bin` and the log `%LOCALAPPDATA%\dlssnr\layer.log`.
  `layer.cpp`, `log.h` and `capture.cpp` use it; dma-buf is off on Windows. Linux behaviour is unchanged
  (syntax-checked here; Windows not compiled yet). Still Linux-only: `composition.cpp` (dma-buf fds),
  `hotkey.cpp`, `osd/sysstats.h`, the DLL build and the install script.
- 2026-12-08: stage 1's code is complete and **cross-builds** (cloud session: `VkLayer_NV_dlssnr.dll` exports only
  the five loader entry points and imports only system DLLs; the Linux layer still builds). Added: `hotkey_win.cpp`
  (`GetAsyncKeyState`, Linux key codes kept so profiles work on both, keys count only while the game has focus);
  Windows `osd/sysstats.h` (NVML from `nvml.dll`, `GetSystemTimes`, `GlobalMemoryStatusEx`,
  `K32GetProcessMemoryInfo`, `GetProcessTimes`, CPU name from the registry; no CPU power/temperature on Windows);
  `composition.cpp` dma-buf duplicate guarded; `windows/meson.build` builds the DLL (`.def` exports); manifests,
  `install.ps1`, `uninstall.ps1`. Helper: `DLSSNR_SHM` only translated to `Z:\` when it is a POSIX path, default
  log `%LOCALAPPDATA%\dlssnr\helper.log` on native Windows, NVIDIA DLLs also looked up in
  `%LOCALAPPDATA%\dlssnr\binaries`, frame generation's `_nvngx.dll` from the registry (`NGXCore\FullPath`).
  **Not run on Windows yet.** Next: the first test in `win_11-gpu` (vkcube with `VKLayer_DLSS5=1`).
- 2026-12-08, later: **first run on native Windows works** (`win_11-gpu`, RTX 5080, vkcube, zip built in the cloud
  session). The helper crashed at start until its exception guard stopped using `thread_local` (commit after
  `a479b89`); then: the model initialised, NVIDIA optical flow ran, frames round-tripped through the shared-memory
  path (seq 2347), the badge showed NEURAL RENDERING ACTIVE. Not yet tried: F10 OSD, a real game, frame
  generation, the inject key. Installing the Vulkan SDK through winget failed (exit code 1); the installer from
  vulkan.lunarg.com worked.
- 2026-12-08, later still: F10 toggled the OSD in vkcube but froze it on every other press. Not the layer (OSD built
  in 1.2 ms, NVML init 10 ms, no slow present; vkcube simply stopped presenting): F10 is Windows' menu key and
  vkcube's window entered menu mode. With `DLSSNR_OSD_KEY=F9` nothing froze. `ShmInitDefaults` now picks F9 on native
  Windows (`ShmNativeWindows()`: `_WIN32` and no Wine `wine_get_version`), F10 elsewhere. An existing `shm.bin`
  keeps its key until it is deleted with the helper stopped. **Confirmed in the VM: F9 toggles the OSD, no freeze.**
- 2026-12-08: **stage 2 written, cross-builds, not run yet.** The helper on native Windows (`!IsWine()`) exports the
  proxy, answer and generated images as `OPAQUE_WIN32` (dedicated allocations, `EXCLUSIVE` like the layer's images)
  and publishes its Windows pid and the handle value in the same header fields (`proxyPid`/`proxyFd`, ...); no
  protocol change. The layer's `AdoptPeerFd` duplicates the handle with `OpenProcess(PROCESS_DUP_HANDLE)` +
  `DuplicateHandle`, imports it with `VkImportMemoryWin32HandleInfoKHR` + a dedicated allocation (the import does not
  own the handle, so the duplicate is closed), and asks for `VK_KHR_external_memory_win32` on the game's device. The
  ownership barriers use `VK_QUEUE_FAMILY_EXTERNAL` where Linux uses `FOREIGN_EXT`; the other side stays `IGNORED`
  as on Linux. `DLSSNR_DMABUF=0` turns the exchange off on Windows too. Under Wine the helper does exactly what it did.
  Things to watch on the first run: `[fd] Win32 handle exchange ready` in helper.log, `[comp] proxy imported ...
  (Win32 handle)` in layer.log; a game whose instance is Vulkan 1.0 without `VK_KHR_dedicated_allocation` may refuse
  the dedicated import (then it falls back to shared memory).
- 2026-12-08, first stage 2 run in the VM (vkcube): `[fd] Win32 handle exchange ready`, proxy and answer exported
  (500x500) and `imported ... (Win32 handle)` in the layer, frames round-tripped. Frame generation's image not yet
  exercised (needs a game and FG 2x).
- 2026-12-08: **stage 3 written, cross-builds, not run yet.** The window is `gui_gtk` (the Qt one lacks inject, OSD,
  frame generation and the tray). GTK4 for Windows exists only in MSYS2's UCRT64 repo, so the window is a separate
  build: `windows/fetch_gtk_sysroot.sh` unpacks MSYS2's packages to `/opt/msys2/ucrt64`,
  `meson/cross-clang-ucrt64-gtk.ini` + `-Dwindows_gui=true` builds `dlssnr_gui.exe` against them (clang 20+: MSYS2
  ships GCC 16's C++ headers, which clang 18 cannot read), `windows/bundle_gui.sh` adds the DLLs, icons, compiled
  schemas and the SVG pixbuf loader (75 MB). `install.ps1` copies a `gui\` folder to `%LOCALAPPDATA%\dlssnr\gui`
  and adds a Start menu entry. In the window on Windows: config, profiles, layout and logs in `%LOCALAPPDATA%\dlssnr`;
  shared memory through `common/platform.h`; the helper started directly (`CreateProcessW`, no console), stopped
  with the quit flag, seen as running when any `dlssnr_helper.exe` is; auto-inject registers or removes
  `VkLayer_NV_dlssnr_auto.json` in `HKCU\...\Vulkan\ImplicitLayers`; "Start at login" is the `HKCU\...\Run` entry;
  NVML from `nvml.dll`. **Greyed out and marked LINUX ONLY:** Runner (section and Info row), the tray rows,
  Window Identity (Wayland app ID), the KDE streaming-window rule, the two `dlssnr-shmctl` desktop-shortcut rows.
  The crash log has no backtrace on Windows (Event Viewer, event 1000, has the module and offset).

