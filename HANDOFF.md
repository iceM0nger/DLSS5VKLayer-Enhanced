# HANDOFF: start here

Context for a fresh Claude session (local or claude.ai/code) continuing **DLSS5-NR-VKLayer Enhanced**. Read this, then
`WINDOWS_PORT.md` (the current task), then `CHANGELOG.md` and `MERGE_NOTES.md` as needed.

Last updated: 2026-12-08, on branch `windows-port`.

## Goal

DLSS5-NR-VKLayer Enhanced runs NVIDIA's DLSS5 neural-rendering model, and NVIDIA's frame generation (DLSS-G), on the
frames of any Vulkan game on Linux. Proton games are included: DXVK and VKD3D turn DirectX into Vulkan.

- **Current task:** port it to native Windows (`WINDOWS_PORT.md`).
- **Owner:** the user, who maintains a personal fork of `bmitch87/DLSS5VKLayer`.

## Architecture

| Piece | Where | What it does |
|---|---|---|
| Vulkan layer | `layer_linux/src/` (`layer.cpp`, `composition.cpp`, …) | An implicit layer inside the game, turned on with `VKLayer_DLSS5=1`, or loaded asleep by auto-inject and woken with a key (0.5.4). It hooks present, sends a proxy of each frame to the helper, composes the model's answer back, presents generated frames, and draws the in-game badges and the F10 OSD. |
| Helper | `helper/main.cpp`, `core/ngx_snippet.cpp` | A **Windows** program (NGX is a Windows DLL). On Linux it runs under Proton/Wine. It loads `nvngx_dlssnr.dll` (the model) and `nvngx_dlssg.dll` (frame generation, NGX feature 11). |
| Shared memory | `common/shm_protocol.h` (**protocol v27**) | A file, `/tmp/dlssnr-UID/shm.bin` (Windows: `%LOCALAPPDATA%\dlssnr\shm.bin`), mapped by the layer, the helper and the windows. It holds every setting, plus the pixel regions used when the fast path is unavailable. |
| Fast frame path | `composition.cpp`, helper | GPU memory shared as dma-buf. The helper exports it and the layer takes it with `pidfd_getfd`. |
| Settings windows | `gui_gtk/main.cpp` (GTK4/libadwaita, the main one), `gui/` (Qt, older, has the zh_CN translation) | Bound to the shared memory. They save `~/.config/dlssnr/config.ini` and named profiles in `~/.config/dlssnr/profiles/`. |
| Helper launcher | `dlssnr-helper` (bash) | Subcommands: `start`, `stop`, `restart`, `status`, `apply --profile NAME --fg off\|2x --game NAME`, `profiles`. |
| CLI | `tools/shmctl.cpp` → `dlssnr-shmctl` | Example: `dlssnr-shmctl set style 2`. |
| Platform layer | `common/platform.h` (`dlssnr::plat`) | Linux and Win32 versions of files, folders, the shared file, process id/name, module path. Used by `layer.cpp`, `log.h`, `capture.cpp`. |
| NVIDIA DLLs | `~/.local/share/dlssnr/binaries/` (Windows: `%LOCALAPPDATA%\dlssnr\binaries\`) | Not in git; copy them to the VM through the NAS. All at 310.9.16 since 2026-11-27; backups are named `*.310.7.129`. |

**ENV_MOD** is a separate repo (`iceM0nger/ENV_MOD`, local `~/.DEV/.scripts/ENV_MOD`). It's the user's per-game
environment launcher, and it starts the helper and applies DLSS5 profiles per game. **It is Linux only and will stay
Linux only. Do not port it.**

## What works (confirmed by the user on Linux)

- **0.5.4** is released (2026-12-07): **auto-inject**. The window writes a second implicit-layer manifest
  (`VK_LAYER_NV_dlssnr_auto`) that loads the layer asleep in every Vulkan program; the inject key (F7 by default)
  wakes it in the biggest-window program, and the frame generation key (F8) turns FG on and off. Confirmed on the
  GTA 6 recomp through umu.
- Earlier releases:
  - **0.5.3:** the F10 OSD with a frame-time graph, 1% / 0.1% lows, GPU/CPU/RAM stats and card names.
  - **0.5.2:** the OSD works with NR off.
  - **0.5.1:** ENV_MOD's in-game badge.
  - **0.5.0:** the ENV_MOD connection.
- Frame generation 2x (about 120 → 165 fps in TotK). The neural rendering styles Default, Natural and Cinematic are
  simply `DLSSNR.Style` 0/1/2; the model's internals are closed.

## Not working, or not tested

- **`DLSSNR_GPU`** (helper, on this branch only) runs the model on a second NVIDIA card.
  - It is written but **never tested with two cards**.
  - It turns dma-buf off unless `DLSSNR_DMABUF=1` is set.
- **Windows port:** stage 1 **works in the VM** (2026-12-08): vkcube with the layer, the helper running natively, the
  model answering through shared memory, badge NEURAL RENDERING ACTIVE. Not tried yet: F10 OSD, a real game, frame
  generation, the inject key. The OSD works, on **F9** by default on Windows (F10 is Windows' menu key). See the
  2026-12-08 entries in `WINDOWS_PORT.md`.
- Frame generation 3x/4x needs a faster monitor than the user's 165 Hz one to be useful (an AW3426DW may come).

## Test environment

- **Main PC:** CachyOS (use pacman, not apt), RTX 5080, Ryzen 9950X3D, KDE Plasma (Wayland).
  - Monitors: Lenovo 165 Hz and HP 60 Hz.
  - IOMMU is on; the 5080 is alone in IOMMU group 14.
  - PSU: RaidMax RX-1200AE-B (1200 W).
- **Windows test rig: the libvirt VM `win_11-gpu`** with **single-GPU passthrough of the RTX 5080** (PCI 01:00.0).
  The user set this up on purpose and it works (they play Diablo IV in it); do not warn about it.
  - 40 GiB RAM, 16 vCPUs pinned to the V-Cache CCD (host 0-7 and 16-23).
  - Its system disk is shared with the VM `win_11`: never run both. Game disk `BlizzarD.qcow2`.
  - Shared folder (virtiofs, tag `hostshare`): the NAS `DownLoads` folder.
  - **Sync is through GitHub:** the VM clones this private repo onto a local disk with Git for Windows ("checkout
    as-is, commit as-is"), pulls before work, commits and pushes after. The NAS is only for big non-git files.
  - The old RTX 4080 Super plan was dropped.
- A friend's RTX PC may come later, for real-hardware checks.

## Building

**Claude cannot compile on the user's PC:** the sandbox has no meson or compilers. **A cloud session can:** install
`mingw-w64` and `meson` (apt/pip), switch mingw to the posix thread model and hide
`/usr/lib/gcc/x86_64-w64-mingw32/13-win32` so clang uses `13-posix`, then cross-build with
`meson/cross-clang-mingw64.ini`. The settings window is a second build (MSYS2's GTK, clang 20+):
`windows/fetch_gtk_sysroot.sh`, `meson/cross-clang-ucrt64-gtk.ini -Dwindows_gui=true`, `windows/bundle_gui.sh`; a
cloud session needs `repo.msys2.org` allowed (the personal environment `DLSS5VKLayer-Enhanced` has it), `clang-20`
and `libglib2.0-bin` from apt. The user builds in **Konsole**, not
with `!` in the chat, and reports errors. After installing, the game must be restarted.

The Linux build uses meson. Windows pieces are cross-built on Linux with `meson/cross-clang-mingw64.ini` (clang
targeting mingw); the helper is built this way already (`windows/meson.build`). A cloud session may lack these
toolchains too, so check before promising a build.

## Back on Linux (the user asked not to forget)

Key combinations and the "Hooked via" Info row are in shared code on `windows-port`; the user confirmed the key
combos on Windows. When the user is back on Linux, build `windows-port` there and check both on Linux (evdev and
X11 key paths, the GTK key-capture button), then bring them to `enhanced`.

## Next steps (Windows port, from `WINDOWS_PORT.md`)

Stage 1's code is done and **the first VM test passed** (vkcube, OSD on F9). **Stage 2 (GPU memory through Win32
handles) works in vkcube** (proxy and answer imported); frame generation over it not tried yet, see `WINDOWS_PORT.md`. Remaining checks before stage 2: a real
Vulkan game, frame generation 2x, the inject key. A cloud session can build the Windows files and send them as a zip
(the user downloads it in the VM), or the user builds on Linux. The steps, for reference:

1. On Linux: build the Windows side (`build/windows`, as for the helper), copy `build/windows/windows/` to the NAS.
2. In the VM: copy the folder locally, `powershell -ExecutionPolicy Bypass -File install.ps1`.
3. Start `dlssnr_helper.exe` from `%LOCALAPPDATA%\dlssnr\layer`, then `vkcube` (Vulkan SDK) with
   `$env:VKLayer_DLSS5=1` in the same PowerShell.
4. Read `%LOCALAPPDATA%\dlssnr\layer.log` and `helper.log`, fix what they show.

**Later stages:**
- **Stage 2:** GPU sharing with `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT` and `DuplicateHandle`.
- **Stage 3:** the existing window on Windows. **No new interface:** Linux-only functions stay, greyed out and
  marked **LINUX ONLY** (the user's rule). The GTK window (`gui_gtk`) is the one; written and cross-built
  2026-12-08, **not run on Windows yet**. Build: see the stage 3 log entry in `WINDOWS_PORT.md`.
- **Stage 4:** a zip package.
- **DirectX games:** the user puts DXVK / vkd3d-proton beside the game.

## Working rules (the user's preferences)

- **Git.**
  - In the local clone, the user's private repo is the remote **`mine`**. **Never push to `origin`** there, which is
    the upstream `bmitch87`. In a cloud clone, `origin` is the private repo itself.
  - The deleted `.github/workflows/*` files are deliberately **left out of commits**. Don't stage them.
  - Ask before pushing, creating repos or making releases.
  - Releases are tagged `X.Y.Z-1`.
  - The commit author is `icem0nger`. Keep the user's email out of files and messages.
- **Versions:**
  - Features of the recent size get a **patch** bump (0.5.x). Ask anyway.
  - The version lives in `common/version.h`, `meson.build`, `packaging/PKGBUILD`, `make-deb.sh`, `make-dist.sh`,
    `dlssnr.spec` and `dlssnr-personal.spec`.
  - Update `CHANGELOG.md` with every change, and `MERGE_NOTES.md` for the technical why.
- **The shared-memory protocol** stays at **v27** unless a change really needs a bump. Every component must then be
  updated together.
- The user writes short, informal English (sometimes Russian-influenced). Answer plainly, explain what to run, and
  put each command in its own code block.
- Finish each session with "commit and push", wherever it runs. On Linux, `git pull` before continuing.
