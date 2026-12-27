# Changelog

All notable changes to **DLSS5-NR-VKLayer Enhanced**. Versions follow `MAJOR.MINOR.PATCH`: a new feature
release raises MINOR (0.6.0), fixes on top of a release raise PATCH (0.5.1). The version lives in
`common/version.h`, `meson.build` and `packaging/*.spec`; keep them equal. The technical detail behind each
entry (what was measured, why it was done that way) is in `MERGE_NOTES.md`.

## [Unreleased]

## [0.8.2] — 2026-12-27 — Animated banner and title bar

- Window: the Info page's banner has an animated energy core on each side of the logo, a turning sphere with
  light running along circuit tracks toward the logo. It is decoration only; the status card below still shows
  the live data. On a narrow window the cores are left out.
- Window: soft green light moves across the title bar. The NEW BUILD glow still shows on top of it.
- Both stop moving while the window is not the active one (in a game), and when animations are turned off in
  the desktop's settings. ENV_MOD gets the matching title bar and banner.
- README: screenshots of the in-game OSD, frame generation and the control window.

## [0.8.1] — 2026-12-24 — Package installs and an install guide

- Updates: when a package manager installed the layer (its manifest in /usr/share/vulkan/implicit_layer.d
  and its library in /usr/lib, both owned by a package), `dlssnr-update` never downloads or replaces
  files. It still looks for new releases, and the NEW BUILD notice says the update comes with the system
  update (`pala -Syu`); the window hides **Update now** for it. A user install in `~/.local` keeps
  updating itself, and wins when both are there.
- `local_install.sh --prefix /usr` with `DESTDIR` installs into a staging root for packages: the 64-bit
  and 32-bit layers, both manifests, the helper, the windows and `dlssnr-update`, and nothing per user.
  With no arguments it installs to `~/.local` as before.
- README: a new "Install and update Enhanced" section: installing from this repository on Linux and
  Windows, how updating works, and package installs.

## [0.8.0] — 2026-12-17 — Frame Warp with NVIDIA Reflex 2 latewarp

### Changed
- **Frame Warp is now NVIDIA Reflex 2 Frame Warp (latewarp).** Just before a frame is shown, NVIDIA's
  latewarp turns it by the mouse movement since the game read the mouse for it and fills the edges the
  turn uncovers, in about 0.4 ms. It replaces the layer's own shift, which cost frames and looked rough.
  - Needs `nvngx_latewarp.dll`, which is not included: copy it from a Reflex 2 game you own (The Finals,
    for one) into the binaries folder (`~/.local/share/dlssnr/binaries`). The helper loads it on Vulkan.
  - Works while neural rendering is on; pauses while frame generation runs and while the cursor shows.
  - Turns only: the game's camera and depth are not known, so the warp assumes the game's field of view
    and a far scene. Moving sideways is not corrected.
  - Settings (Rendering, EXPERIMENTAL), saved per game: Frame Warp, Pixels per mouse count (now 0.25 by
    default; saved under a new key, so old profiles' 1.0 is not used), a new **Field of view** row (default
    90), and the four HUD corners, now kept still through NVIDIA's no-warp mask. The Frame warp key works.
  - The OSD's WARP line shows the turn and the time, or why it is not warping (needs NR, no DLL, FG on,
    cursor). The helper log has a `[latewarp] last 5 s` line.
  - For testing: `DLSSNR_LATEWARP=1` at the helper's start forces it on; `DLSSNR_LATEWARP_GAIN`,
    `DLSSNR_LATEWARP_FOV`, `DLSSNR_LATEWARP_HUD=0` and `DLSSNR_WARP_INVERT_Y=1` override the settings;
    `DLSSNR_LATEWARP_PROBE=1` only checks that the DLL builds. The old shift runs only with
    `DLSSNR_WARP_TEST=1` in a game's environment.
  - Shared memory protocol 38.

### Added
- **A `[pace]` line in the layer log every 10 s:** the game's fps as the layer sees it, the worst frame,
  whether NR and the OSD are on, and what the layer's overlay submit (OSD, labels) cost each frame, with its
  wait for an old overlay.

## [0.7.3] — 2026-12-17 — OSD with NR off, faster Frame Warp

### Fixed
- **Frame Warp could drop the frame rate to 20 during fast turns.** The strip a shift uncovers was filled
  with one copy per pixel column or row, up to about 300 small copies a frame on a fast turn. It is now
  filled by doubling (1, 2, 4 ... lines at a time), about eight copies whatever the shift.
- **No OSD, labels or Frame Warp on a swapchain made while neural rendering was off.** The layer set a
  new swapchain up only on the neural rendering path, so when the game made one with NR off (switching
  frame generation on does that, so does a resolution change, and a game started with NR off) the OSD
  could not be switched back on until NR was. Swapchains are now set up with NR off too. This is also the
  likely cause of games starting without the OSD and logos until NR was toggled.

### Added
- Frame Warp's cost on screen and in the log: the OSD's WARP line shows the warp's GPU time, and the layer
  log gets a `[warp] last 10 s: ...` line with the shifts, GPU and CPU time and mouse events per second.

## [0.7.2] — 2026-12-17 — Frame Warp keeps the HUD still

### Added
- **Frame Warp: Keep HUD still.** The warp shifts the finished frame, so the game's HUD moved with it.
  Chosen corners of the frame are now put back unmoved after the shift: one switch per corner (top right,
  bottom left and bottom right on by default) and the corners' width and height in percent (14% x 16%).
  The scene inside a kept corner does not move either, so a turn shows a seam at its edge. The gun and hands
  still move with the picture: the game draws them as part of the scene. Saved as
  `set_frame_warp_hud_top_left` / `_top_right` / `_bottom_left` / `_bottom_right` / `_width` / `_height`.
  The shared memory is now v36: restart the helper, window and games after updating.

## [0.7.1] — 2026-12-17 — Frame Warp works during play

### Fixed
- **Frame Warp paused during play** ("PAUSED CURSOR" on the OSD whenever the mouse moved, "ON 0 PX" only
  while it stood still). It took a moving pointer for a menu, but many games read raw mouse input while the
  hidden pointer still moves inside the window. It now pauses only while the cursor is actually shown
  (XFixes), which is what tells a menu from mouse look.

## [0.7.0] — 2026-12-17 — Frame Warp (experimental)

### Added
- **Frame Warp (EXPERIMENTAL)**, the idea of NVIDIA Reflex 2 Frame Warp done by the layer alone. Just before
  each frame is shown, real or generated, the layer shifts it by the mouse movement that came after the
  game read the mouse for it, so a camera turn shows up sooner (about a frame, more with frame generation).
  The strip the shift uncovers takes the edge pixels; the HUD moves with the picture; near objects, roll and
  walking are not corrected. Mouse only (XInput2 raw motion, or evdev with the 'input' group); it pauses
  while the mouse moves a cursor (menus). Linux and Proton games; not native Windows games.
  Rendering page → new **EXPERIMENTAL** section: the bold **Frame Warp** switch (off by default),
  **Pixels per mouse count** (tune it per game so a turn neither lags nor overshoots) and a status line.
  In-game: an optional **Frame warp key** (In-game key section) with a FRAME WARP ON / OFF label, and an
  OSD **WARP** line while it is on. Saved as `set_frame_warp`, `set_frame_warp_gain`, `set_frame_warp_key`.
  The shared memory is now v35: restart the helper, window and games after updating.

## [0.6.2] — 2026-12-17 — OSD shows the hook

### Added
- **OSD: a HOOK line** says what the game draws with: `VULKAN`, `DX12 (VKD3D-PROTON)`, or for DXVK
  games `DX11 (DXVK)`, `DX10 (DXVK)` or `DX9 (DXVK)`. vkd3d-proton and DXVK are told apart by the engine
  name of their Vulkan instance, and DXVK's DirectX version by the d3d DLL the game loaded
  (`/proc/self/maps` under Wine, the loaded modules on Windows).

## [0.6.1] — 2026-12-16 — Updates on Windows

### Added
- **Updates on Windows.** Every release tag now gets a ready-built Windows zip on its GitHub release
  (`dlssnr-windows-<version>.zip`, made by the new `windows-release` workflow), and Windows has an updater,
  `update.ps1`, installed beside the layer. The window's NEW BUILD mark, **Check now**, **Update now** and
  Settings → Updates (no longer LINUX ONLY) work as on Linux: Update now downloads the zip, checks its SHA-256,
  closes the window and helper, runs the zip's `install.ps1` and starts both again. The background check is a
  Windows scheduled task (off / 6 h / 12 h / daily / weekly). Windows follows released versions only.
  While the repository is private, the updater needs a GitHub token: Settings → Updates → **GitHub token**
  (a fine-grained token with read-only Contents access; stored encrypted with Windows DPAPI).
- `install.ps1` writes `%LOCALAPPDATA%\dlssnr\installed.ini` (installed time, version, tag, commit), so the
  window's NEW BUILD stamp shows the installed version on Windows too, and copies `update.ps1`, `dxgi.dll`
  and `game-setup.ps1` into the layer folder.

## [0.6.0] — 2026-12-16 — DX12 frames through the helper (Stage 3, increment 1)

### Added
- **Stage 3, DX12 on Windows, increment 1: frames from DX12 games reach the helper and come back.** The
  `dxgi.dll` proxy (put next to a game's .exe) copies each DX12 frame into a texture it shares with the helper,
  signals a shared fence, and waits up to 100 ms for the helper's result, which it copies back before the
  game's Present. The game stays pure D3D12; the helper's new DX bridge does its part with its own Vulkan
  device on the same GPU. This increment only proves the exchange: the picture gets a **quarter-size copy of
  itself in the top-left corner** (picture-in-picture). Neural rendering through it is increment 2. Without a
  running helper the game's frames go out untouched (and the stage-1a green square shows as before).
  `%LOCALAPPDATA%\dlssnr\dx.txt`: `bridge=0` turns it off, `bridge_wait_ms=` sets the wait (5-2000).
  `DLSSNR_DX_BRIDGE=0` turns the helper's side off. Logs: `dx.log` (proxy), `helper.log` (`[dx]` lines).

## [0.5.20] — 2026-12-16 — chiaki-ng: all fixed

### Fixed (confirmed)
- **chiaki-ng with neural rendering and frame generation works from start to close**, tested by the user:
  the picture no longer freezes at the first stream frame (0.5.13), the stream starts at the mode that fits
  the display without a freeze or the layer switching off (0.5.14), and closing chiaki-ng no longer hangs
  (0.5.19). The 0.5.9 known issue is closed.

## [0.5.19] — 2026-12-16 — chiaki-ng closes without hanging

### Fixed
- **chiaki-ng no longer hangs when it is closed** (after a stream with frame generation; confirmed). With frame generation on, the game's present goes out
  later, from the layer's present thread. chiaki-ng replaces its swapchain right at the start of a stream,
  so one of those late presents was refused as out of date, and the driver never signalled the present
  fence it carried (swapchain maintenance1). chiaki-ng waits for every such fence before it closes the
  swapchain: on closing the app, forever. The layer now signals a refused late present's fence itself.

## [0.5.18] — 2026-12-16 — Present fences in the hang tracking

### Added
- The fence tracking also covers present fences (swapchain maintenance1, which chiaki-ng enables),
  fences the program resets without submitting again, failed submits and image requests, and submits on
  a queue the layer does not know. In 0.5.17 chiaki-ng's stuck fence came from none of the operations
  tracked then.

## [0.5.17] — 2026-12-16 — Where a stuck fence comes from

### Added
- **Where a stuck program's fence comes from.** In streaming apps (or with `DLSSNR_TRACK=1`) the layer
  remembers, for each fence and semaphore, the submit or acquire that signals it and what that submit
  waited on. When the program waits on a fence for three seconds, the log names its submit and the
  semaphores that are still missing. Next step on chiaki-ng's hang on leaving a stream, which happens with
  neural rendering on (frame generation off or on) and not with the helper stopped.

## [0.5.16] — 2026-12-16 — Is the GPU queue stuck behind the layer?

### Added
- When a program waits on its own fence for more than three seconds, the watchdog logs whether the
  layer's own GPU work is done (generated-frame copy and frame ring per swapchain): the next step on
  chiaki-ng's hang on leaving a stream, where its render thread waits on a fence that never signals.

## [0.5.15] — 2026-12-16 — Hang diagnostics

### Added
- **Hang diagnostics for programs that freeze outside the layer** (chiaki-ng on leaving a stream). The
  program's own waits -- for the GPU to go idle, for a fence, for a timeline semaphore -- are passed
  straight on but marked, so the watchdog names the one it hangs in; and after ten seconds without a
  present it logs once what each of the program's threads is waiting on.

## [0.5.14] — 2026-12-16 — Streaming apps start smoothly

### Fixed
- **A streaming app no longer freezes and loses neural rendering a few seconds in.** Frame generation was
  built for the chosen mode at once, and when the layer had measured the stream (60 fps: 4x fits) the
  window restarted the helper for it: 3-5 s of frozen picture, then 5 s with the layer off. The helper
  now waits for that measure (up to 6 s) and builds the right mode first; and after any helper restart
  the layer switches back on as soon as the helper runs, not 5 s later.
- Info: the Frame generation row says the mode a streaming app really runs: "5x (6x chosen, 5x fits the
  display)" instead of the chosen 6x.
- chiaki-ng's picture no longer stops for 100 ms when frame generation holds the images: the layer asks for
  one in 5 ms steps (the driver sat out the whole 100 ms), and the log counts how often it happens. (The
  driver answers "not ready" even to chiaki-ng's wait-forever request, so the wait stays.)

## [0.5.13] — 2026-12-16 — Frame generation never freezes the program

### Fixed
- **chiaki-ng still froze before the first stream frame (sound kept playing).** Its own image request
  timed out while frame generation held the swapchain's images, so the short wait added before never ran.
  The layer now waits up to a second whatever timeout the program gave, and if there is still no image,
  turns frame generation off for that swapchain so the stream goes on; the log says
  "frame generation OFF for swapchain ...".

## [0.5.12] — 2026-12-16 — chiaki-ng: no freeze before the first frame

### Fixed
- **chiaki-ng froze before the first stream frame with frame generation on.** The wait for a free image
  (0.5.10) only covered the swapchain the layer works on, and chiaki-ng's first acquire on its new stream
  swapchain comes before that one takes the role. It now covers every swapchain, retries for up to 1 s,
  and logs why when it does not wait.

## [0.5.11] — 2026-12-16 — chiaki-ng: no freeze on a mode change

### Fixed
- The NEW BUILD popover keeps one size (640 px wide, the notes scrolling past 260 px): with notes in it,
  it used to shrink to a narrow, tall strip. ENV_MOD's the same.
- **chiaki-ng froze for good after the frame generation limit changed** (the stream dropped to 45 fps,
  4x became 6x and the helper restarted). A stream presents only when a video frame comes, so the layer's
  idle repaint (meant for paused games) started in the gap and held the layer's lock through a helper
  that was not there. The idle repaint is now off in streaming apps and while frame generation is on.

## [0.5.10] — 2026-12-16 — chiaki-ng stream fix

### Fixed
- **chiaki-ng: the stream's picture froze with frame generation on** (the keys and labels still worked).
  Frame generation's presents hold swapchain images, and chiaki-ng asks for its next image without
  waiting; it got "not ready" and never presented again. With frame generation on, the layer now waits
  for a free image (up to 100 ms) instead of passing that answer on.

## [0.5.9] — 2026-12-16 — Frame generation 3x-6x, streaming apps

### Added
- **Frame generation 3x-6x, part 3: streaming apps get what the monitor shows.** In chiaki-ng, Moonlight,
  Steam Link or Parsec the frames come at the stream's rate, and more generated frames than the monitor
  can show only queue up. There the mode is held to the largest multiple that fits (a 60 fps stream on a
  280 Hz monitor: 4x; at 30 fps: 6x); games keep the full range. The refresh rate comes from your
  monitors (the highest), or from the new **Display refresh (Hz)** setting. The OSD says "FG 4X FIT" and
  the window "FG 6x · 4x fits the display" while the limit is on; the window restarts the helper for it.
  `DLSSNR_STREAM_APPS` replaces the list of streaming apps (`none`: no limit). Shared memory v34.
- **Changing the frame generation mode restarts the helper by itself.** The helper builds frame generation
  for one mode and keeps it; until now a new mode needed a helper restart by hand, or the old one stayed
  (the OSD said 4x while 2x ran). With the window open, a mode that stays different from the one built for
  1.5 s restarts the helper, from the window, ENV_MOD or dlssnr-shmctl alike; F8 off and on restarts
  nothing. Shared memory v33 (`fgBuilt`).
- **Frame generation runs beside the game, not in its frame.** The helper now hands the real frame back
  as soon as the model is done and makes the generated frames afterwards, while the game already works on
  its next frame; the layer's present thread waits for them and shows them. Before, every frame waited for
  the model and frame generation together (about 20 ms in Atomic Heart, 42 fps off, 30 + 30 at 2x).
  The game's present also no longer waits for the previous set to finish, only for the thread to take it,
  and lets go of the layer's lock while it waits for the helper, so the generated frames keep their steps.
  Shared memory v32 (`genLater`, `genResp`, `layerGenUsed`): rebuild everything together.
- **Frame generation no longer slows the game down.** The generated frames and the real frame now go
  out from a present thread of the layer's own, each at its step of the game's frame time, and the game's
  present returns at once. Before, the game waited out the spacing on its own thread, which cost it about
  half its real frame rate at 2x (Atomic Heart: 44 fps off, 24 + 24 with FG). The game's present id, present
  fence and present mode go along with the real frame; a present carrying anything else stays on the old
  path. `DLSSNR_ASYNC_PRESENT=0` turns it off. Linux swapchains get two spare images while it is on.
  The steps are counted from the first generated frame of each set, so a late frame no longer pushes the
  rest back, and through shared memory the next frame is copied in while the one before waits its turn
  (first 4x test: 18 + 54, the game waiting 7.7 ms a frame for the set to finish).
- **Frame generation 3x-6x, part 2: every generated frame is shown.** The helper copies each one into a
  stack (one image, frame k at row k) and the stack crosses to the layer the same way the single frame did
  (GPU to GPU, or shared memory for a game in the Steam Runtime container). The layer shows the first at
  once and the others at even steps between it and the real frame: at 4x a quarter of the game's frame
  time apart. 3x and up ask the swapchain for two spare images. Shared memory protocol v30 (`genCount`,
  a larger region for the frames): rebuild everything together, and restart the helper and the game.
- A new build shows outside the window too: the **tray icon blinks** between its normal look and a glowing one
  with a yellow badge (and asks for attention, so Plasma does not hide it), and the **taskbar** button gets a
  badge and Plasma's attention highlight (`com.canonical.Unity.LauncherEntry`). ENV_MOD does the same with its
  icons. Both stop when the update is installed.
- A small theme icon before each section's coloured dot (only for the look).
- Info: the logo banner sits on a rounded card: a green glow behind the 5 tile, a faint circuit grid and a
  thin glowing green edge (dark and light versions follow the theme).
- The title bar gets a background: a green glow behind the app icon, a faint green sheen across and a thin
  glowing green line under it; a warm glow joins behind NEW BUILD while one is offered.

### Fixed
- **NEW BUILD after every update.** The mark went by the window's own compile time, so an update that
  only changed the layer or the helper never showed it. It now goes by the install (time and commit,
  from installed.ini), as ENV_MOD's goes by its commit.
- **chiaki-ng: neural rendering, compare and frame generation stopped reaching the stream.** chiaki-ng
  makes a new swapchain of the same size for the stream and keeps the old one alive; the old one kept the
  layer's primary role, so the stream was passed through untouched and the keys changed nothing that
  could be seen. A primary that has not presented for half a second now hands the role on.
- Flicker with frame generation and the OSD on: the OSD's text and graph were painted (on the CPU, every
  50 ms) inside whichever present came next, mostly a generated frame on the present thread, which then
  went out a few ms late, a regular judder. Only the real frame's present paints now; generated frames
  draw the picture painted last.
  With the helper pipelined the real frame's OSD was still drawn on the game's thread, while the present
  thread was showing the frames before it, so the real frame got an older OSD than the generated frames
  before it and the OSD swapped between two states every frame (worst at 2x). The present thread now
  draws the real frame's OSD itself, right before it goes out.
- Frame generation started with the helper while it was off (the in-game key) was built for 2x whatever
  mode was chosen, and the key turned it back on at 2x. The last mode that was on is now remembered
  (`set_frame_generation_last`, shared memory v31): the helper builds for it and the key goes back to it.
- After **Update now** the NEW BUILD mark stayed, and every check after it waited two minutes and gave up:
  the check's lock was passed on to the restarted helper, window and ENV_MOD, which kept it. The lock now
  ends with each check, and no program started during a check (git, or what git leaves running) gets it.
  (Restart those three once to free a lock held from before.)
- The taskbar badge never showed: the one signal sent at start came before Plasma had the window's button.
  It is now sent again every 15 s while a build is offered (ENV_MOD too); ENV_MOD's tray glow showed only
  as its normal icon and now goes to the tray as a picture.
- Updates, "Every new commit": a clone that already had the new commits while an older build was installed
  said "nothing to install" (it compared the clone with GitHub, not with what is installed). A clone ahead of
  the last release (pushed commits) no longer counts as local work.
- Info -> ENV_MOD kept showing a game after it was closed while Wine's own processes (explorer.exe,
  wineserver, steam.exe ...) stayed behind. It now counts only a real game process in the launch, and says
  "Wine is still closing: ..." while those are left.

### Known issues (all fixed)
- ~~chiaki-ng can stop responding when a stream ends (after its own "Session has quit"). The layer's watchdog
  now also watches the waits in swapchain and device teardown, so `grep "stuck for"` in chiaki-ng's log names
  the one it is in. Until it is fixed: frame generation off before leaving the stream.~~
  *(Fixed in 0.5.19: the hang was on closing chiaki-ng, waiting for a late present's fence.)*

## [0.5.8] — 2026-12-15 — NEW BUILD: updates from the window

### Added
- **Updates.** `dlssnr-update` looks for new builds of this project and of ENV_MOD on a systemd user timer
  (Settings -> Updates: off, every 6 or 12 hours, daily (default), weekly; released versions or every commit).
  While one is out, the **NEW BUILD** mark at the top of the window, and the same one in ENV_MOD's header,
  says "0.5.8 available"; click it to see what changed and **Update now**: a terminal fast-forwards both clones,
  builds, installs and restarts the helper and both windows. A clone with local commits, or local changes in
  files the update touches, is never updated (the Updates section says why). A game that is running keeps the
  old layer until it is restarted; the update asks first. After the update the mark goes.
- `local_install.sh` installs `dlssnr-update`, records what it installed (`~/.config/dlssnr/installed.ini`) and
  turns the daily check on the first time.

## [0.5.7] — 2026-12-15 — Every setting per game with ENV_MOD

### Added
- Per-game settings from ENV_MOD: ENV_MOD keeps **every** VKLayer setting (in-game keys and per-pass overrides
  included) in each game's own profile, and applies them as the game starts. For that:
  - `dlssnr-helper apply --settings-file FILE` applies every `set_*` key in FILE after `--profile`, and
    `--envmod-profile PATH` names the game profile they came from;
  - `dlssnr-shmctl <shm> save FILE` writes the settings in effect now, and `dlssnr-shmctl - defaults FILE` the
    defaults (no shared memory needed);
  - the window writes `~/.config/dlssnr/settings-schema.json` as it starts: every setting it shows, with its
    page and section, title, help, kind, range or choices, the per-pass overrides, the defaults and the key names.
    ENV_MOD builds its editor from it, so a new setting shows up there without changing ENV_MOD.
- Info page: an **ENV_MOD** section (read only) with the game ENV_MOD started, its game profile, DLSS5
  profile, how many of its own settings were applied, and when; shown only while that game runs
  (`dlssnr-helper apply --pid PID`, which ENV_MOD passes), otherwise "no game running (last: ...)".

### Changed (frame generation 3x-6x, first part: a test)
- Frame generation offers **3x, 4x, 5x and 6x** (RTX 50; NVIDIA's own ceiling is 6x). The helper builds NVIDIA's
  model for that many in-between frames and makes every one of them, logging each (`[mfg] ... generated frame
  2 of 3 ...`) and saving samples at frame 900 (`mfg-b-2-generated-K-of-N.ppm` beside the helper log). The screen
  still shows one of them (the middle), so 3x-6x look like 2x until the layer part is done.
- The mode is fixed when the helper first builds frame generation: changing it needs a helper restart (logged).
- The frame generation key turns it back on at the mode it had, not always 2x; the OSD, the Performance card and
  Info show the mode (FG 3X ...). `dlssnr-helper apply --fg` takes `2x` to `6x`.

## [0.5.6] — 2026-12-15 — In-game keys after Alt+Tab

### Fixed
- In-game keys stopped working after Alt+Tab to the settings window (X11 / XWayland games): the game saw Alt go
  down but never come up, so every later key read as Alt+key and matched nothing. The key watcher now checks the
  keyboard's real state every quarter second while it thinks a key is held and drops what was let go elsewhere.

### Changed
- The window: the four compare keys (move line left / right, one pass more / fewer) moved from the Compare section
  to **In-game key**, next to the other keys, named "Compare: …". A long key binding no longer pushes its row past
  the edge of a narrow window; it shortens with an ellipsis instead.

## [0.5.5] — 2026-12-15 — A movable compare line, and the Windows port's shared fixes

The Windows port branch was brought into `enhanced` whole (2026-12-11), so Linux gets every shared fix and
feature below. Entries marked Windows or native Windows change nothing on Linux.

Shared-memory protocol: **v29** (compareLeftKey / compareRightKey, then passUpKey / passDownKey appended). Update the layer, the helper, the windows
and `dlssnr-shmctl` together.

### Added
- The compare line can be moved in game: hold **[** to move it left and **]** to move it right (a tap moves it
  1%, held it glides at half the screen a second). The keys work only while the compare view is on, so the game
  keeps them otherwise. Both are set on the Inspect tab under Compare ("Move line left key", "Move line right
  key"), as `compareleftkey` / `comparerightkey` in `dlssnr-shmctl`, or with `DLSSNR_COMPARE_LEFT_KEY` /
  `DLSSNR_COMPARE_RIGHT_KEY`. The window's Split value follows the line. Key bindings can now also be the arrow
  keys, `[`, `]`, `,` and `.`.
- The compare wipe line has a round handle with `< >` arrows halfway down, and can be dragged with the mouse:
  press the left button on or near the line and move. Works for X11/XWayland games (Proton included) and on
  Windows; not for games presenting through native Wayland. The click also reaches the game, so it is for
  menus, pauses and photo modes; while a game holds the mouse for its camera, use the keys.
  `DLSSNR_COMPARE_MOUSE=0` turns the mouse off.
- Compare wipe: **DLSS OFF** and **DLSS ON** tags at the top of the line (black slanted panels with a red / green neon
  edge), OFF over the untouched side and ON over the edited one. They follow the line, and Swap sides swaps them.
  They are pictures drawn for this project (`layer_linux/src/badge/tags/*.svg`, rebuilt with
  `tools/gen_tag_images.sh`), scaled to a twelfth of the screen height.
- While the compare view is on, **Up** and **Down** add or remove one model pass (Passes on the Rendering page,
  1 up to what the VRAM budget allows), with a PASSES n label. Set on the Inspect tab under Compare ("One pass
  more key", "One pass fewer key"), `passupkey` / `passdownkey` in `dlssnr-shmctl`, or `DLSSNR_PASS_UP_KEY` /
  `DLSSNR_PASS_DOWN_KEY`.
- DX12 / DX11 hook, stage 1a (test only): `dx/dxgi.dll`, a proxy copied next to a game's .exe, the way ReShade
  gets in. It hooks the game's swapchain and Present, draws a small green square in the top-left corner and logs
  to `%LOCALAPPDATA%\dlssnr\dx.log`. No neural rendering yet. Remove the file to undo.
  If the game folder already has a `dxgi.dll` (ReShade, OptiScaler, a mod), rename that one to
  `dxgi.chain.dll` and put ours beside it: ours loads it instead of the system one, so both work.
  A file `%LOCALAPPDATA%\dlssnr\dx.txt` with the line `marker=0` turns the green square off. If the game
  crashes, dx.log now says where (module and offset), and the first three frames are logged step by step.
- Info tab, "Hooked via" now says when the dxgi.dll proxy is in a game (DX12 or DX11, chained or not). For a
  game only the proxy sees, it also fills Game, Process, Resolution and Swapchain format. In a Vulkan game it
  shows both the layer and the proxy, since NVIDIA presents Vulkan through a DXGI swapchain.
- Windows: a DX12/DX11 game run through vkd3d-proton or DXVK (e.g. Dune: Awakening) no longer crashes at start
  while the auto-injected layer is asleep. The layer gave its swapchain one extra image for frame generation;
  such a game's swapchain is now left exactly as the game asked while the layer sleeps (no spare image, no
  extra image usage). Woken later, neural rendering and frame generation start after the game's next
  swapchain (change the resolution or window mode once). layer.log says when it sees such a game.
- Windows, vkd3d-proton/DXVK games: after Inject the layer asks the game for a new swapchain by itself (it
  answers the present with VK_SUBOPTIMAL_KHR; vkd3d/DXVK remake their Vulkan swapchain without the game
  noticing), so neural rendering and frame generation start without a resolution change or restart.
- Windows: `game-setup.ps1` sets up a DX12/DX11 game for the layer in one step. It copies DXVK 3.2.1
  (`dxgi.dll`, `d3d11.dll`) and vkd3d-proton 3.2 (`d3d12.dll`, `d3d12core.dll`) next to the game's .exe, keeps
  any file it replaces in `dlssnr-backup`, and `-Undo` puts everything back. Experimental; not for games
  with anti-cheat. Unreal's "known issues with graphics driver" box is left on: in Dune: Awakening it is what
  keeps the game from crashing at start, so click OK on it. `-HideDriverWarning` turns it off in Engine.ini
  for games that do not need it.
- `third_party/dxvk/3.2.1` (dxgi.dll, d3d11.dll) and `third_party/vkd3d-proton/3.2` (d3d12.dll,
  d3d12core.dll): the unmodified release files that run Dune: Awakening's DX12 through our Vulkan layer on
  native Windows. Upstream calls native Windows use developer testing.
- `FG.log` beside `layer.log` and `helper.log` (`%LOCALAPPDATA%\dlssnr\FG.log` on Windows,
  `~/.local/state/dlssnr/FG.log` on Linux): every frame generation line from the layer and the helper, with
  the time and which one wrote it. The lines also stay in the other logs.
- DX hook: fixed a crash in Dune: Awakening a few seconds after start. The green square could reuse GPU
  memory the card had not finished with.
- Windows: lowering the window's opacity (Settings, Appearance) now blurs what is behind it (Windows 11's
  acrylic), as KDE's Blur effect does on Linux. Before, the window only turned see-through. Like every app's
  acrylic on Windows 11, it turns flat grey while another window is active.
- Frame generation pacing can be set with a file `%LOCALAPPDATA%\dlssnr\pace.txt` (1 = real frame held half a
  frame after the generated one; 0 = both at once), and the log says which is used. On Windows 0 is now the
  default: in Doom Eternal FG went from 69-74 to 98-101 FPS without the hold.
- Frame generation test switch (for the Doom Eternal freeze): `DLSSNR_GEN_TEST` or a file
  `%LOCALAPPDATA%\dlssnr\gentest.txt` holding 1 (show a copy of the real frame in the extra present) or 2 (no
  extra present), or 3 (the generated frame, read without the ownership handover). 0 or no file is normal.
- Settings, System tray and startup: an Auto-inject switch next to "Start the helper when the app starts". It is the
  same setting as the one on the Inspect tab; both follow each other.
- Windows: LINUX ONLY switches (like "Closing the window keeps it in the tray") now show off instead of the
  Linux setting.
- Info tab stats on Windows: CPU usage, the helper's VRAM, and the layer's time per frame (Processing, Load
  budget, Layer time per frame, and the OSD's WORK line) now show values; before they stayed empty or 0 unless the
  game was started with DLSSNR_TIME=1. Upload / readback says "none (GPU to GPU)" instead of 0.00 / 0.00, and
  Measured white says it is HDR only.
- The window shows the build time: at the top left next to the icon (yellow, glowing; "NEW BUILD" over the date and time), in its
  title, on the Info tab's Version row and under Changelog, so a test build can be told from the previous one.
  The mark at the top left and in the title goes after the build's first 3 starts.
- Build time mark: install.ps1 prints the install time and the layer's build time (UTC), and the layer log's
  "loaded" line shows the same build time, so a log can be matched to the installed build.
- When frame generation has no spare swapchain image, the log now says why (what happened when the game made
  its swapchain, which was often while the layer was asleep and not logging).
- A watchdog: when the game stops presenting, the log says what it still does (acquires and their result,
  submits) and, with the first generated frame, which pacing extensions (Reflex, present ids) the game uses.
  When the game freezes inside the layer, the layer log says every few seconds where
  (`[watchdog] present stuck for ... ms: ...`). `DLSSNR_WATCHDOG=0` turns it off.
- The OSD, the DLSS5 badge and the in-game key labels are drawn on HDR games too (HDR10 and scRGB swapchains),
  at the standard HDR "paper white" of 203 nits. They used to be skipped on HDR.
- In-game keys can be combinations (confirmed working on Windows): Ctrl, Alt, Shift and Super with any key (Ctrl+Alt+N, Shift+F5). In the GTK
  window each key row is now a button: click it and press the keys; the clear button unbinds. Modifiers must match
  exactly (F9 does not fire on Ctrl+F9). Stored in the same setting, so old single keys and profiles still work.
  `DLSSNR_*_KEY` variables take the same names.
- Info tab: a "Hooked via" row says how the tool is in the game (today the Vulkan layer; DX12/DX11 games only
  through DXVK/vkd3d-proton). On Windows "Frame transport" says Win32 handles instead of dma-buf.
- layer.log gets one line when the auto-injected layer loads asleep, so "not loaded" and "asleep" can be told apart.
- Experimental: `DLSSNR_GPU` runs the model on a second NVIDIA card (frames cross through shared memory). Not yet
  tested with two cards.

### Changed
- Fixed: on an HDR10 swapchain with the 8-bit model input, the layer rebuilt all its surfaces on every frame and
  the game froze (Doom Eternal on Windows, 3440x1440 HDR). Linux had the same bug.
- Fixed: turning frame generation on could hang the game. Its first frame made one present take 730 ms; the idle
  repaint thread took that for a paused game, acquired a swapchain image the game needed and could not give it
  back. The repaint now never runs while a present is still in progress. Shared code, Linux too.
- Fixed (Windows): waking the layer with frame generation on froze the game. Frame generation needs a spare
  swapchain image, asked for only when the game creates its swapchain, and an asleep auto-injected layer did not
  ask. The spare image is now asked for whenever frame generation is set, asleep or not; a swapchain made without
  it no longer shows generated frames on Windows (layer.log says to restart the game or switch window mode).
- Fixed: a game started while the window or the helper ran woke by itself about 3 s later, answering the Inject
  click from the previous session (Doom Eternal then hung on its title screen). Came from the frame generation
  fix above, which opened the shared memory before the asleep layer had noted which requests were old.
- Native Windows: the idle repaint (redraws a still picture when a game stops presenting) is off by default
  (`DLSSNR_IDLE_REPAINT=1` turns it on). It hung Doom Eternal right after Inject: a game that only paused was taken
  for idle, and the swapchain image the repaint took never came back. Linux keeps it.
- `install.ps1` removes the "downloaded from the internet" mark from the files it installs, so SmartScreen no longer
  stops `dlssnr_gui.exe` ("Unknown publisher": the programs are not code-signed).
- `install.ps1` no longer turns auto-inject off when run again without `-AutoInject` (an update kept the files but
  silently removed the auto-inject entry, so Inject then found nothing to wake).
- The digit keys 0-9 now bind by name; "1" used to be read as raw key code 1 (Esc).
- Windows port, stage 1 (not usable yet): the layer's files, shared memory, log and process lookups go through
  `common/platform.h`, which has Linux and Windows versions. Linux behaviour is unchanged.
- Windows port, stage 1 complete, not yet tested on Windows: the Windows cross build also makes the layer
  (`VkLayer_NV_dlssnr.dll`), its manifests and `install.ps1` / `uninstall.ps1` (`-Dwindows_layer=false` turns this
  off). In-game keys through `GetAsyncKeyState`, only while the game has focus; OSD stats from Windows (no CPU power
  or temperature there). The helper runs natively: its shared file, log and NVIDIA DLLs default to
  `%LOCALAPPDATA%\dlssnr`.
- Windows port, stage 2 (not yet tested): frames cross between the game and the helper in GPU memory through Win32
  handles, as dma-buf does on Linux. `DLSSNR_DMABUF=0` turns it off. Linux and Proton are unchanged.
- Native Windows: the OSD key defaults to **F9**. F10 is Windows' menu key; a window that hands it to Windows stops
  drawing until the next key (vkcube froze on every other press). Linux, Proton included, keeps F10.
- The helper on native Windows no longer crashes at start (its exception guard read thread-local storage that was
  not set up for the thread it ran on).
- Windows port, stage 3 (not yet tested): the GTK settings window runs on Windows (`dlssnr_gui.exe`, installed by
  `install.ps1` with a Start menu entry). It starts and stops the helper, turns auto-inject on and off through the
  registry, and can start at login. Parts that only exist on Linux (Proton runner, tray icon, Wayland app ID, KDE
  window rule, `dlssnr-shmctl` shortcuts) stay in the window, greyed out and marked LINUX ONLY.

## [0.5.4] — 2026-12-07 — Auto-inject

Shared-memory protocol: **v27** (auto-inject fields appended). Update the layer, the helper, the windows and
`dlssnr-shmctl` together.

### Added
- **Auto-inject**: the layer in every Vulkan game without `VKLayer_DLSS5=1` or an ENV_MOD profile, asleep until you
  wake it in the running game.
  - GTK window, Inspect: an **Auto-inject** switch. It writes a second layer manifest (`VK_LAYER_NV_dlssnr_auto`)
    into `~/.local/share/vulkan/implicit_layer.d`, made from the installed one. It reaches games started after it
    is turned on.
  - Asleep, the layer passes every frame through untouched and writes nothing to the log.
  - An **Inject** button next to Start helper wakes it in the game that is running, and **Stop inject** puts it back
    to sleep. Labels in game: DLSS5-NR INJECTED / ASLEEP.
  - An **Inject key** (Inspect -> Auto-inject), and `dlssnr-shmctl <shm> inject [wake|sleep]` for a desktop
    shortcut.
  - Only one program is awake at a time. When several are drawing, the one with the largest window wins, so a
    launcher stays asleep.
  - Programs started with `VKLayer_DLSS5=1` (ENV_MOD, launch options) work as before. `DLSSNR_DISABLE=1` keeps a
    program out completely, for games with anti-cheat.
- A **Frame generation key** (Inspect -> In-game key) switches frame generation between off and 2x, with a
  FRAME GEN 2X / OFF label. `DLSSNR_FG_KEY` sets it from the environment.
- GTK window, Settings: a **Window Identity** section under Appearance. It shows the window class
  (Wayland app ID, `io.github.dlss5vklayer.gui`) for KDE Window Rules and blur effects, with a button that copies it.

### Fixed
- Frame generation froze Doom Eternal (Windows) right after the first generated frame. The generated frame
  was blitted into the game's swapchain on the game's queue, as the overlays once were when they crashed it.
  On Windows the helper now delivers the frame in the swapchain's BGRA order and the layer copies it in.
  The import also uses the helper's exact image flags now.
- Frame generation halved the game's own frame rate (Doom Eternal: 70 -> 22 real + 22 generated). The layer
  waited for the GPU to finish every frame after the generated one, and the pacing delay was counted into the
  frame time it is computed from, so it kept growing. Neither happens now.
- Turning frame generation on hung the game (Doom Eternal, Windows) right after the first generated frame.
  The game's wait for a free image held the layer's lock, and the present that frees an image needed that
  lock. Image acquires now use their own lock, and the layer skips a generated frame instead of waiting.

- GPU crash markers (VK_NV_device_diagnostic_checkpoints): after a DEVICE_LOST the log lists the last layer step the GPU reached. Opt-in with `DLSSNR_CHECKPOINTS=1` (on by default they seemed to stop Doom Eternal importing the helper's images).
- Windows: frame generation no longer asks the helper for generated frames when the swapchain has no spare image to show them (it cost a 20 MB read-back per frame for nothing).
- Windows: generated frames never fall back to shared memory while the GPU exchange works; the layer waits for the generated image to be imported. The shared-memory route hung Doom Eternal on the first generated frame.
- Windows: every swapchain gets the spare image frame generation needs, so FG can be switched on in game without a restart (`DLSSNR_SPARE_IMAGE=0` asks only when FG is on at start). A log line says when FG is on but cannot be shown.
- The answer now really comes back through the imported image. `SetAnswerViaFd(AnswerViaFd())` read its own flag, which starts false, so since zero-copy was added every answer (and with it every generated frame) went through shared memory, on Linux too. `DLSSNR_ANSWER_FD=0` restores the old behaviour. Needs testing on Linux.
- Helper: export sequences start from a number unique to each run, and the header is restated whenever it names another pid. A helper restarted while the shared-memory file held "seq 1" from the last run never published its own pid and handles, so the layer kept trying the old helper's (Windows error 87) and every frame fell back to shared memory -- the cause of the slow NR and FG on Windows.
- Windows: the layer logs why it cannot take the helper's image handles (error code; access denied means the helper runs as Administrator and the game does not), and the helper warns at start when it is elevated.
- A failed import of the helper's proxy/answer image is now logged instead of silently falling back to shared memory.
- OSD, badge and toggle labels use no blits at all: the corner is copied as raw bits into a buffer, `badge.comp` unpacks it (RGBA8/BGRA8, both 10-bit layouts, RGBA16F, sRGB or not), blends and packs it, and it is copied back. GPU markers showed Doom Eternal (Windows, NVIDIA) losing the device on any blit from its swapchain format.
- OSD and toggle labels: the swapchain image is now blitted in the transfer layouts (as the composition does) instead of GENERAL. Attempt at the Doom Eternal DEVICE_LOST on F9 (Windows, NVIDIA). `DLSSNR_OSD_STEP=1/2/3` stops the OSD after a given step, for testing.
- Rearrange mode: a row dropped on a text box no longer types its internal name into the box. This happened to
  the chiaki-ng size and the runner path.
- Streaming window: the size has a button that puts it back to 1920x1080. A size that cannot be read is replaced
  by the one in use.

## [0.5.3] — 2026-11-26 — OSD graph

Shared-memory protocol: still **v26**; only the layer changed.

### Added
- The F10 OSD has more information and a live frame-time graph. It keeps its look (pixel font, green labels, dark panel).
  - A graph of the last 240 real frames' times sits under the frame-rate lines and moves 20 times a second.
    A dashed line marks the median, and frames 1.5x / 2x slower than it turn amber / red. The scale is in the corner.
  - New: max frame time, 0.1% low (the frame history is now 1000 frames), system RAM, the game's own CPU share
    and RAM, and the GPU's and CPU's names in grey at the bottom.

## [0.5.2] — 2026-11-26 — OSD fix

Shared-memory protocol: still **v26**; only the layer changed.

### Fixed
- The F10 OSD with neural rendering off (F12): FPS read 0 and FRAME "-", because frames were only counted on
  the path that composes. Every real present counts now. WORK shows "- NR OFF" instead of the last value from before F12.

## [0.5.1] — 2026-11-24 — ENV_MOD badge

Shared-memory protocol: still **v26**; only the layer changed.

### Added
- ENV_MOD's badge: a small one-line badge in the lower-right corner (a blue switch, "ENV_MOD", the game's
  name and how many switches are ON). It shows once, with the first DLSS5 badge and on the same timing, in games
  started through `env_mod-run`. That launcher sets `ENVMOD_GAME` and `ENVMOD_ON`; ENV_MOD → Preferences →
  "Badge in the game" turns it off, as does `DLSSNR_BADGE=0`. No protocol change.

## [0.5.0] — 2026-11-24 — ENV_MOD connection

Shared-memory protocol: still **v26**; no other part needs updating with it.

### Added
- `dlssnr-helper apply [--profile NAME] [--fg off|2x] [--no-start] [--game NAME]`, for launchers: starts
  the helper if it is not running, then loads one program's saved profile and frame generation setting
  (after the saved settings, so they win). It writes an `[apply]` line to the helper log. `dlssnr-helper profiles`
  lists the saved profile names.
- ENV_MOD connection (in ENV_MOD itself, not in this project): `env_mod-run` calls `apply` beside each
  game whose profile has VKLayer_DLSS5 on. It runs outside the game's process tree, through `systemd-run --user`, so the
  helper is not counted as part of the game. ENV_MOD's game editor has a DLSS5-NR-VKLayer section: start the
  helper, which profile, frame generation.

### Fixed
- In-game keys (F10 / F11 / F12) on still pictures, such as a photo in mpv: the keys were read only when
  the program presented a frame, so presses piled up and all landed on the next picture. The idle repaint
  now reads them too, redraws the picture at once, and shows the key's label fading on it.
- The helper hung for good ("frame generation: evaluate") when a window changed size with frame
  generation on (a picture viewer going full screen): rebuilding the model for the new size initialises
  NGX again, under frame generation. Frame generation now switches itself off for the rest of that helper
  run instead, and the model keeps working; it is back when the helper restarts.

## [0.4.0] — 2026-11-24 — "DLSS5-NR-VKLayer Enhanced"

The first release of the Enhanced edition: the stable DLSS5VKLayer 0.3.2 as the base, the Plus edition's
pipelined path ported onto it, frame generation, an in-game OSD and a new GTK4 window.
Shared-memory protocol: **v26** (layer, helper and both windows must be updated together).

### Frame generation (new)
- NVIDIA's frame generation model (DLSS-G, through the NGX core) makes one frame between every two real
  ones; the layer shows it half a frame before the real one, evenly paced: 60 fps becomes 120.
- Works on streamed games (chiaki-ng / PS5 Remote Play) and through the Steam Runtime container: when the
  game's process cannot open the helper's dma-buf, generated frames travel through shared memory.
- One extra swapchain image is requested while frame generation is on; skipped frames are counted, never waited for.
- Window: **Rendering → Frame generation** (Off / 2x), saved with the settings, and a **What fits** row that
  reads your GPU and monitor and says which modes your display can show.
- Fixed while bringing it up: the NGX parameter vtable order (it dropped every float and 64-bit value), the
  core's init argument order, Reflex no longer claimed by default, subrects that the core refused, and the
  hang when the stream changed size.

### In-game OSD (new)
- **F10** (configurable) shows a panel in the top-left corner: FPS (game + generated), frame time and 1% low,
  the layer's work time and load budget, pacing wait and skipped frames, GPU load / power / temperature /
  clock, VRAM, CPU load / power / temperature, neural rendering and model time, and the current mode.
- Headed **THIS IS YOUR PC STATS**, so a streamed game's numbers are never mistaken for the console's.
- Drawn on every frame, generated ones included; sensors are read on a separate thread.
- Window: **Inspect → In-game OSD** (switch and key).

### Neural rendering
- Pipelined path from DLSS5VKLayer-Plus ("Run the model alongside the frame"), opt-in, with Plus's bugs
  fixed rather than copied, and the model's edit composed onto the current frame (no shaking).
- Compare key (**F11** by default): compare view off / last mode, with an in-game label.
- In-game labels for the toggle key (DLSS5-NR ON / OFF) and the compare key; the start badge now lists the
  in-game keys as set.
- Model time is always measured (it read 0.0 ms unless debug timing was on).

### GTK4 / libadwaita window (new)
- A new window in the style of ENV_MOD: Info, Rendering, Tuning (Composition, Passes, Profiles), Inspect
  and Settings; light / dark / system style and adjustable background opacity for desktop blur.
- Info: status, **Performance** (FPS on screen with game + generated split, frame time, last minute, a live
  graph that scrolls smoothly), **Frame rate and pacing** (game fps and 1% low, processing / GPU / CPU /
  load-budget gauges, power, temperatures, VRAM, waiting, skipped frames, what is on), game, neural
  rendering and setup.
- **Rearrange mode** (pencil in the header): drag rows into another order or another section, put two side
  by side with a resizable, magnetic divider, drop on a section title to append; rows jiggle while editing;
  emptied sections hide; saved to `~/.config/dlssnr/layout.ini`, with **Reset layout**.
- System tray icon (green / grey with the helper), close to tray, start at login minimized, start the
  helper with the window.
- **Settings → Streaming window**: a KDE window rule that keeps chiaki-ng at a fixed size without a title
  bar (move it with Super + drag) and remembers its position.
- Logs: **Window log** (GTK warnings, and a backtrace if it crashes) and **Layer log**, opened from
  **Settings → Maintenance**; a banner after a crash, and a safe start that sets the layout aside after two
  failed starts.
- **Changelog** and **Version** rows.

### Name, art and installation
- Renamed to **DLSS5-NR-VKLayer Enhanced**: app icon, logo (shown at the top of Info), menu entries,
  autostart entry and in-game badge.
- Menu entries use full paths (Plasma could not find `dlssnr-gui` outside `~/.local/bin`); the Qt window
  has its proper icon.
- The layer writes its log to `~/.local/state/dlssnr/layer.log` (readable from games inside the Steam
  Runtime container), one line per event with time, pid and program.

### Helper and tools
- `dlssnr-helper start` restores the saved settings (in-game keys included) before the helper starts, so
  they apply without the window open (`DLSSNR_RESTORE=0` skips it).
- `dlssnr-shmctl restore <ini>`, and the settings `fgmode`, `osd`, `osdkey`.
- One settings table shared by the GTK window and `dlssnr-shmctl` (`common/settings_table.h`), with
  locale-independent number parsing.

## [0.3.2] — upstream

The DLSS5VKLayer release this edition is based on. See the original project's history
(`packaging/dlssnr.spec` `%changelog`) for everything up to here.
