# DLSS5-NR-VKLayer Enhanced (folder: DLSS5VKLayer-Enhanced, was DLSS5VKLayer-Merged until 2026-11-24)

Name, icon and logo (2026-11-23): the project is shown as **DLSS5-NR-VKLayer Enhanced** in both windows, the
tray, the menu entries, the autostart entry and the in-game badge ("DLSS5-NR-VKLAYER / ENHANCED - NEURAL
RENDERING ACTIVE"). Art in `packaging/icons/` (app icon, green and grey) and `packaging/logo/`; the GTK
window embeds the same icon SVGs. The app id stays `io.github.dlss5vklayer.gui` (Better Blur rule, autostart),
and file, library and command names are unchanged.
The GTK window shows the logo across the top of Info (white lettering in dark style, dark lettering in light
style; `packaging/logo/*-light.svg`) and the app icon in the header, green or grey with the helper.


Base: `to-be-used/DLSS5VKLayer` (the stable original, SHM v20), copied unchanged.
Ported in: the pipelined path from `to-be-used/DLSS5VKLayer-Plus`.
Neither source folder is modified.

## Rule of this merge

With the pipelined path **off** (the default), the layer runs the original code path. The synchronous
`RecordCompose`, the idle repaint, the dma-buf transport and all of the original's stability fixes are
untouched. Everything new is opt-in.

## Step 1 — pipelined path (done, not yet built or tested)

| Area | Change |
|---|---|
| `common/shm_protocol.h` | v21. Ten `uint32` fields appended after `mvecPixelSize` (header 1968 → 2008 bytes; every older offset unchanged): `pipeline`, `settlePercent`, `ghostSlackPercent`, `editBlurMilli`, `publishStride`, `motionSmoothPercent`, `dbgDetectLo/Hi`, `dbgWrittenLo/Hi`. All 32-bit so GCC and MinGW agree on the layout. |
| `layer_linux/src/motion/`, `crossfade/` | Copied from Plus (pre-compiled shader headers included). Added to `layer_linux/meson.build`. |
| `dlssnr/dlssnr.hlsl`, `DlssNr_Common.h`, `DlssNr_Layout.h` | Plus's reprojection, staleness gate, edit split and neighbourhood bound. All gated on `gPipelined`/`gReprojectEdit`. New constants are **appended** at offsets 108–124. |
| `composition.{h,cpp}` | Leg 1 split into `RecordGrab`/`RecordEncode`/`RecordSend` (`RecordCapture` still runs all three). New `EnsurePipeline`, `RecordKeepSent`, `AdoptSentProxy`, `RecordComposePipelined`. `Prepare` takes an optional "before rebuild" hook. |
| `layer.cpp` | Non-blocking publish/collect transport, a 3-slot command-buffer ring, and `ProcessPresentPipelined`. The ring is drained before any rebuild, remap or dma-buf re-import, and when switching back to the sync path. |
| `helper/main.cpp` | Round-trip timestamps, and the adaptive scene-cut baseline **only while pipelined** (normal mode keeps the original fixed-threshold detector; using the new one everywhere caused artefacts on moving objects in test 1). |
| `gui/` | Cost group: *Run the model alongside the frame*, *Settle the edit*, *Steady the motion estimate*, *Gap between answers*. Saved in profiles. |

### Plus bugs fixed in the port (not copied)

- `RecordCompose`: an `if` with no body swallowed the white-point patch, then a second unreprojected
  resolve ran. Here there is one resolve, and it is reprojected.
- The release barrier for the imported answer named `SHADER_READ_ONLY` while the image was in
  `TRANSFER_SRC`. Fixed.
- `VK_SHARING_MODE_CONCURRENT` with no queue families, no cleanup after a failed allocation, and the
  removed `kMinW/kMinH` floor: not ported. The original's versions are kept.
- Settle ramp: the first fill is an exact copy, not a blend out of uninitialised memory. The ramp is
  8-bit proxy only, because its shader declares `rgba8`.
- Collect checks the answer's raster, byte count and transport against the current ones. A stale
  answer after a resize is dropped, not copied into a smaller buffer.
- The publish waits for every earlier ring submission, not only its own (a fence covers only its own
  submit).
- A pipelined request that never comes back times out like the sync path does (4× → helper treated as
  gone, retry after 5 s).
- Plus re-added `upgraded *= minLuma / sumLuma` (divides by a near-zero luminance). The original
  removed it, and it stays removed.

### Build

The main shader is embedded pre-compiled, so **regenerate it first** (needs `dxc` or `glslc`):

```bash
tools/gen_dlssnr_spv.sh
tools/meson-build.sh
./local_install.sh
```

If the shader is not regenerated, the sync path still works and the pipelined path refuses to start.
The log says `the embedded composition shader predates the pipelined path`.

### Test

1. Pipelined **off** (default): should behave exactly like the original. This is the regression
   check.
2. Turn it on in the GUI (Rendering → Cost), or launch with `DLSSNR_PIPELINE=1`. The log should show
   `pipelined path ready ... motion estimate on` and `pipelined compose: reprojection on`.
3. `DLSSNR_TIME=1` logs `[pipe]` answer age / round trip and `[gm]` motion readings.

### Fixes after the first pipelined test (2026-11-23)

- Menus and fades showed a shifted picture with an unshifted copy in a band along the edge. Two
  causes: the raw-answer path fell back to the unshifted sample off the edge (it now clamps to the
  edge), and low-confidence estimates still moved the picture. A new constant `MinConfidence`
  (offset 128) skips the warp below `DLSSNR_GM_MIN_CONF` (hundredths, default 20; 0 = the Plus
  behaviour). The shader must be regenerated.

### Settings protection (2026-11-23)

When two builds ran at once they re-initialised each other's header, and the GUI saved a half-reset
header (all zeros) into config.ini. That turned "Apply the model's edit" off and reset Style.
`ShmInitDefaults` now marks the header invalid first and valid last. The GUI only saves settings from
a header that passes `ShmHeaderValid` (right magic and version, fully initialised); otherwise it keeps
the settings already in config.ini.

### Pipelined shaking (2026-11-23)

Test in Atlas Fallen, Hellraiser: Revival and Onimusha: no ghosting with the box off; with it on, the
picture still shook. Cause: the pipelined path presented the model's *answer* (1-3 frames old) as the
whole picture, moved by one global translation. Parallax makes that impossible to line up, and it
snapped on every new answer. Plus did the same. Now the current frame is the picture and only the
model's edit is warped onto it (the shader's existing `gPipelined` edit path); `DLSSNR_PIPE_RAW=1`
brings back the old behaviour. Layer-only change; the shader does not need regenerating. Confirmed by the user: no shaking, NR normal.

### Helper stall after a swapchain rebuild (2026-11-23, diagnosis in progress)

Seen once: right after the game rebuilt its swapchain (format 64 -> 44), a synchronous request
(321288) never got an answer. The helper's heartbeat froze for more than 40 s, so it was stuck inside one
frame. The helper log said nothing, because a slow frame logs nothing until it ends. A new helper
process took over later.

- Helper: a stall watch thread. Any frame running longer than 3 s is logged as
  `[stall] frame N has run for X s and is still in: <step>` (repeated every 10 s), and
  `[stall] frame N finished after X s` when it ends. Diagnostic only.
- Layer: the pipelined publish also waits until the helper has finished *any* request
  (`seq_resp >= seq_req`), not just its own. It used to publish over a timed-out synchronous request
  that the helper was still reading.

### "Layer active" badge (2026-11-23)

The lower-left corner shows "DLSS5-VKLAYER / NEURAL RENDERING ACTIVE" for 10 s (1 s fade in, 1.5 s fade out)
whenever neural rendering starts composing frames, and again after any gap of 2 s or more (F12, a helper
restart, a stall that recovered). `DLSSNR_BADGE=0` turns it off. Not drawn on HDR swapchains.
Files: `layer_linux/src/badge/` (`badge.comp`, `badge_vk.{h,cpp}`), recorded at the end of both compose
paths in `layer.cpp`. The corner is blitted into an rgba16f image, a compute pass blends the badge over it,
and it is blitted back, all in the same command buffer. The shader header is generated:
`tools/gen_badge_spv.sh` writes `Badge_Shader_Vk.h` (needs glslc or glslangValidator) and must be run
before the first build.

Toggle key labels: pressing the toggle key (F12) shows "DLSS5-NR ON" or "DLSS5-NR OFF" in the same corner,
in deep green letters (0.33, 0.55, 0) with a darker silver border (0.76 → 0.50 top to bottom), for 3 s (0.25 s fade in, 0.7 s fade out). The big badge stands down
while a label shows, and is not repeated when the key turns NR back on. With NR off nothing else is
submitted, so the label has its own 3-slot command-buffer ring per swapchain and takes the present's wait
semaphores itself (`DrawToggleLabel` in `layer.cpp`). `DLSSNR_BADGE=0` turns the labels off too.

### Compare key (2026-11-23, written, not yet built)

A second in-game key, next to the toggle key: each press switches the compare view off, or back to the last
compare mode used (wipe until one has been), and shows "COMPARE OFF", "COMPARE WIPE" or
"COMPARE SIDE BY SIDE" in the same green-and-silver style for 3 s. Set it in either window
(Inspect → Compare key), with `dlssnr-shmctl <shm> set comparekey <code>`, or with `DLSSNR_COMPARE_KEY=F11` in
the launch options. The same key on both settings is ignored for compare.

- **Shared memory v22**: `compareKey` appended at offset 2008 (header 2008 → 2012 bytes). Layer, helper,
  both windows and the tools must all be rebuilt and installed together.
- Badge: `BadgeKind` gained `CompareOff/Wipe/Side`, and the font gained W and B. The labels live in one
  array per swapchain (`SwapchainState::labels`), indexed by kind.
- Config key `set_compare_key` (both windows).

## GTK4 / libadwaita interface (2026-11-23, written, not yet built)

`gui_gtk/main.cpp`, binary `dlssnr_gui_gtk`, installed as `dlssnr-gui-gtk` with its own menu entry. The Qt
window stays as it is. Both read and write the same shared header, `config.ini` and profiles. Styled like
the user's ENV_MOD (libadwaita): a centred page switcher in the header, coloured sections of card rows with a
coloured bar, a description under every setting, toasts, the system accent colour.

- Header bar: Start/Stop helper (one button), the page switcher, and a status dot visible on every page.
  Narrower than about 980 px, the page buttons move to a bar at the bottom.
- **Info** (the main page) shows status only: a large status card, then game, process, resolution, swapchain format, HDR,
  frame rate, layer time, transport (dma-buf or shared memory), the model's state, passes, model time,
  answers per second, VRAM, runner, binaries, paths, protocol version.
- Pages: Rendering (neural rendering, cost, motion, input), Composition (composition, color), Inspect (debug,
  compare, toggle key, capture), Passes (per-pass overrides, one pass at a time), Profiles (list with Load /
  Delete, save by name, defaults), Settings (runner, NGX binaries, rebuild spacing, appearance, maintenance).
- Appearance: light/dark/system and background opacity 20-100% (the acrylic look). Same CSS as ENV_MOD;
  the blur is the compositor's (KDE Blur, or Better Blur forced for `io.github.dlss5vklayer.gui`). Kept in
  `~/.config/dlssnr/gtk.ini` with the window size, because the Qt window drops unknown keys from config.ini.
- System tray and startup (Settings → System tray and startup), ported from ENV_MOD: a StatusNotifierItem
  plus a dbusmenu menu over D-Bus with GIO only. The icon is green while the helper runs and grey when it is stopped,
  and its tooltip shows the status and FPS. Left-click shows or hides the window. The menu has Open,
  Start/Stop helper, Turn neural rendering on/off and Quit. Closing the window hides it to the tray and the
  helper keeps running; Quit stops both. "Start at login" writes
  `~/.config/autostart/io.github.dlss5vklayer.gui.desktop` (`--minimized`); with no tray after 20 s the
  window shows anyway. Optional: start the helper when the app starts. The app writes its icon to
  `~/.local/share/icons/hicolor/scalable/apps/`, and the menu entry is installed as `io.github.dlss5vklayer.gui.desktop`.
- Also saves `set_colour_trust`, `set_ratio_smooth`, `set_motion_pixel_size`, which the Qt window never saved.
- English only for now.
- Optional in the build: needs GTK 4.12+ and libadwaita 1.4+; without them meson prints a message and skips it.

## Frame generation, stage 1: does NVIDIA's model generate here? (2026-11-23, written, not yet built)

Ported from DLSS5VKLayer-Plus: driving `nvngx_dlssg.dll` (feature 11) directly from the helper, through the
same loader as the denoiser (`NgxSnippet::snippetName/featureId`), with Plus's discovered DLSS-G contract
(`ApplyDlssgContract`, `NgxSetDlssgEval`, `NgxSetDlssgResources`, `NgxDlssgQuerySettings`) and the parameter
block's per-object miss log and `Persist()` (frame generation resets the block inside evaluate).

Test only, off unless the helper is started with `DLSSNR_MFG=1`: after each answer the helper runs frame
generation between it and the previous answer, logs `[mfg] frame N: generated X% non-black ... MustCallEval=M,
T ms` every 120 frames, and writes three samples next to the helper log: `mfg-1-real-before.ppm`,
`mfg-2-generated.ppm`, `mfg-3-real-after.ppm`. Nothing generated is presented yet. 8-bit transport only.
Options: `DLSSNR_MFG_TARGET_FPS` (default 120), `DLSSNR_MFG_FRAMES` (1-8), and Plus's `DLSSNR_MFG_CLAIM_ALL`,
`DLSSNR_MFG_FAKE_REFLEX`, `DLSSNR_MFG_SLMODE`.

Findings while bringing it up (2026-11-23):
- `nvngx_dlssg.dll` refused every direct create with InvalidParameter before reading a key. Frame generation is
  built through NGX's core, as Veyra-NRVideo does.
- The core had never started in this project: the helper called `Init_ProjectID` with 7 of its 9 arguments
  (PlatformError every time), and loaded `binaries\nvngx.dll`, a loader stub with no `_nvngx.dll` beside it.
  For frame generation it now loads the prefix's `system32\_nvngx.dll` (the driver's core, placed by Proton)
  and calls `Init_ProjectID_Ext(projectId, engine, engineVer, path, instance, pd, device, gipa, gdpa, version,
  info)`. The order was read from the DLL's entry code (the stack slots each export reads); the core's own log
  arrives through the feature info's callback as `[ngx-core]`. Result: `Init_ProjectID_Ext -> 0x1`.
- With the core up, create failed on "EndpointCore::Create: Reflex Warp not supported": Plus claimed Reflex by
  default. No longer claimed (`DLSSNR_MFG_FAKE_REFLEX=1` restores it).
- **Working (2026-11-23):** with the claim gone, `core CreateFeature1 -> 0x1`, `MustCallEval=1`, and the generated
  frame is a real picture (100% non-black, 1.2-1.6 ms per frame on an RTX 5080, 1920x1172, tested on chiaki-ng).
  The first sample was a still menu: clean, not a copy of either real frame, halfway between them. Motion not yet
  judged; samples are now taken as three sets (`mfg-a/b/c-*.ppm`, frames 60, 900, 1800; `DLSSNR_MFG_SAMPLE_AT`).
- Motion test (game intro, 3440x1440, ~2.1 ms per frame): two near-identical real frames gave a badly torn generated
  frame. Cause: **the NGX parameter vtable in `core/ngx_abi.h` was wrong**. MSVC puts overloaded virtuals in reverse
  order; the old layout matched only at slots 0, 4 and 8-14, so every `Set(float)` went to the D3D11-resource setter
  and was dropped (the motion-vector scale among them: half-pixel flow noise became half-screen motion), every
  `Set(ull)` to the D3D12 one, and a `Get(ull)` hit what was taken for `Reset` (Plus's "reset inside evaluate").
  Fixed to the real 17-slot order; `OwnParam` follows it. This also affects the denoiser's parameter block (the
  snippet's own float/ull sets now land correctly): **re-check neural rendering after this build.**
- The denoiser's path is unchanged throughout.

- Resizes: chiaki-ng goes from its start screen (1920x1172) to the stream (1920x1080). Building a second frame
  generation while the first existed hung in the core ("create"), and so did releasing the first ("release").
  So it is now built once, at `DLSSNR_MFG_MAX` (default 3840x2160, or larger if the frame is), never released, and
  each frame is described by the subrects (`NgxSnippet::fgSubW/H`, also the motion-vector scale); a size change
  is a new subrect and a history reset. Samples read back only the frame-sized corner.
- That was refused (2026-11-24): the core checks the subrect against the create size ("input color extent size
  doesn't match the dimensions used to create the feature (actual input: 1920x1172, create-time: 3840x2160)").
  Now the subrect is always the whole build surface; each frame and its motion field are copied into the
  top-left corner over black (cleared again on a size change, with a history reset), and the output is cropped.
  The default build size is 1920x1200 (both chiaki-ng sizes fit, a quarter of the 4K cost); `DLSSNR_MFG_MAX`
  raises it.

- **Stage 1 result (2026-11-24): works.** Built once at 1920x1200, chiaki-ng stream at 1920x1080 (KWin rule on):
  7400+ evaluates with no failures, about 1.3 ms each (2.4 ms worst). In a moving sample (Ghost of Tsushima menu)
  the generated frame differs from each real neighbour by half their difference (1.41 / 1.40 vs 2.40), and a
  falling leaf is drawn sharp at the midpoint of its two real positions: true motion interpolation, not a blend.

Stage 2, now that stage 1 shows real in-between frames: carry the generated frame back to the layer and present
it between the real ones with even pacing (lsfg-vk style), then GUI controls (off / 2x / 3x / 4x).

## Frame generation, stage 2: generated frames on screen (2026-11-24, written, not yet built)

SHM v23 appends `fgMode` (0 off, 1 = 2x since the GUI switch; was 2 at first; the helper sets it at start under
`DLSSNR_MFG=1`, `dlssnr-shmctl <shm> set fgmode 0|1` switches it live), the generated frame's dma-buf export
(`genExportSeq/genPid/genFd/genGen`, echo `layerGenSeq`), `genReq` (the request whose generated frame is in the
image, stored before `seq_resp`) and `layerGenFrames`.

- Helper: `MfgStep` now returns whether this frame left a usable generated frame (an evaluate that was not the
  history reset). When it did and the layer echoes the export, the top-left frame-sized corner of `fgInterp` is
  copied into an exportable image (`EnsureGenOut`, like `EnsureAnswerOut`) in the same submit as the answer and
  released to FOREIGN in GENERAL; `genReq` names the request.
- Layer: one more swapchain image is asked for at creation while frame generation is wanted (`FrameGenWanted`:
  `DLSSNR_MFG` in the program's env, else `fgMode`), falling back to the app's count if refused. The generated
  frame is imported (`Composition::ImportGeneratedFd`, sRGB view on sRGB swapchains so the blit is identity) and,
  on the synchronous path only, after the real frame is composed: acquire an image with timeout 0 (skip if none),
  blit the generated frame in (scaled if the model raster differs), wait its fence, present it; then the real
  present is held until half the measured gap between the app's presents (`DLSSNR_MFG_PACE` scales it, 0 = no
  hold), slept outside the device lock.
- Shown as is: it interpolates between model answers, while real frames are composed (frame + edit, compare
  views, badge/labels). If the two differ visibly, that is the next thing to fix (run the composition on it).
- Not on the pipelined path, HDR/float swapchains, or with more than one swapchain in a present.
- First test (2026-11-24): 0 generated frames shown. chiaki-ng runs inside the Steam Runtime container (Faugus ->
  umu-run -> pressure-vessel), where the layer cannot adopt the helper's dma-bufs (`layerProxySeq` and
  `layerAnswerSeq` stayed 0; the whole session ran on the shared-memory transport), and the generated frame had
  only the dma-buf route.
- So v24 adds a third region to the shared-memory file (`kGenOffset`, `kGenFrame` = 8-bit max frame) and
  `layerGenShm` / `genWhere` (1 dma-buf, 2 region) / `genW` / `genH`. Without the dma-buf the layer sets
  `layerGenShm`; the helper reads `fgInterp`'s corner back (`MfgReadback`) and copies it into the region; the layer
  maps it (`ShmMapGen`), copies it into a host staging buffer (`Composition::UploadGenerated`) and
  `RecordGenerated` uploads and blits it. About 8 MB each way per 1080p frame.
- Second test (2026-11-24): **works** -- 7993 generated frames shown on the chiaki-ng stream through shared memory,
  felt smoother by the user. The "active" badge shimmered: it was drawn on real frames only, so it blinked at the
  real frame rate. The generated frame now carries the badge and the in-game keys' labels too.

## Frame generation switch in the GUI (2026-11-24, confirmed working: 120 FPS, "FG 2x" tag)

Rendering -> "Frame generation" (Off / 2x), bound to `fgMode`, which is now 0 off / 1 2x (the helper turns any
older 2 into 1); saved as `set_frame_generation`, so the launcher's restore applies it and `DLSSNR_MFG=1` is no
longer needed. Info -> Neural rendering shows "Frame generation": off, the generated frames per second (from
`layerGenFrames`), or why none are shown (pipelined). Switching off resets the model's history for the next on.
The Performance card counts frames on screen -- the game's plus the generated ones (`layerGenFrames`) -- with a
"60 from the game + 60 generated" subtitle; it showed 60 with 2x running (measured 59.5 generated/s besides).

## Rearrange mode in the GTK window (2026-11-24, confirmed working: move, pair, resizable divider, jiggle)

A pencil toggle in the header puts the window in Rearrange mode: every row added through `Append` is registered
(`layout::Register`, id "page/section::row title") with a drag source and a drop target. Dropping on a row's top or
bottom half puts the dragged row above or below it; on its left or right quarter, beside it on the same line (at
most two per line; a pair is a holder `GtkListBoxRow` with the two rows in a horizontal box). Rows may move to other
sections. The layout is a list of lines per section, saved to `~/.config/dlssnr/layout.ini` on every drop and
applied at start (`layout::Load`); rows the file does not name stay in their own section, so new rows appear.
"Reset layout" (shown in Rearrange mode) deletes the file. Section order is not editable yet.
Tested by the user: moving and pairing work. Then: a pair is a `GtkPaned` (class `pairpane`) whose divider can be
dragged in Rearrange mode only (its handle's can-target follows the mode); the split is kept as the left row's
share (0.15-0.85, `layout::g_ratio`, keyed by the left row), re-applied when the width changes (`max-position`),
and saved as a third `@0.620` token on the pair's line.
Dividers are magnetic (confirmed): within 12 px of another divider's on-screen x (`gtk_widget_compute_point`) or
of a neat split (1/4, 1/3, 1/2, 2/3, 3/4) they snap there. Shares are of the pair's full width -- GTK's
max-position subtracts the right row's minimum width, which differs per row and left stacked dividers 2-3 px
apart.
Crash fixed (2026-11-24, from the core dump: `layout::OnPanedMoved`, `assertion 'GTK_IS_PANED' failed`): the
divider list was cleared once per `RebuildAll`, which rebuilds twice, so the second pass left the first pass's
destroyed dividers listed and the next drag or pencil click walked them. Now a divider leaves the list when its
holder is dismantled (handlers disconnected first) and on `destroy`. Each half of a pair is also a one-row
`GtkListBox` (class `pairlist`), as libadwaita requires ("AdwActionRow placed into GtkPaned, can only be placed
into GtkListBox"); this also keeps row activation working in pairs.
Aiming (user: "in some cases it is hard to put them where I want"): the drag image is a small blue chip with the
row's name (Cairo -> `GdkMemoryTexture`) instead of a picture of the whole row, which covered the target; the
window gets `layout-dragging` during a drag and the jiggle stops; the target lights up the half the row will take
(gradient tint plus edge); a section's title or description takes a drop for the end of that section.

## In-game OSD (2026-11-24, written, not yet built)

SHM v26 appends `osdShown` and `osdKey` (default F10, `DLSSNR_OSD_KEY` wins; saved as `set_osd` /
`set_osd_key`; shmctl `osd` / `osdkey`). `layer_linux/src/osd/osd_vk.*` is the badge's sibling: a top-left
panel painted on the CPU (full 5x7 font: capitals, digits, `.,:%/+-=()|`, `^` = degree) into one of three
staging buffers 4 times a second and blended with the badge's compute shader. `osd/sysstats.h` reads NVML
(dlopen) and /proc/stat, RAPL package-0 and k10temp/coretemp on a thread of its own every 500 ms (started when
the OSD first shows, joined in DestroyDevice). Lines: FPS (game + generated), frame time and 1% low, GPU % / W /
degC / MHz, VRAM, CPU % / W / degC, NR and model time, FG / sync mode / resolution. Drawn in the label submit
(`DrawToggleLabel`, so on composed and passed-through frames alike) and on generated frames. GTK: Inspect ->
"In-game OSD" (switch) and an "OSD key" row under In-game key. Needs the swapchain's resources, which are made
the first time neural rendering runs on it.
First run: works (user screenshot). Then: a title row across both columns, "THIS IS YOUR PC STATS"
(the numbers are this machine's, not the console's behind a stream); WORK (layer ms per frame and its share of the
game's frame time) and PACE (the pacing hold and skipped frames) lines from the pacing card; up to 11 rows.
"MODEL 0,0 MS" was the helper measuring the evaluate time only under DLSSNR_TIME=1 -- now always (the window's
"Model time" had the same zero).
Then (user's list): the OSD key row moved into Inspect -> In-game OSD under its switch; the "active" start badge
has a third line with the in-game keys as set ("F10 OSD STATS   F12 NR ON/OFF   F11 COMPARE"; the badge font
gained digits, J/Q/X/Z, '/' and ':'); and Composition, Passes and Profiles are one "Tuning" tab (five tabs; the
header's compact breakpoint moved from 1250 to 950 sp). Rearrange layouts saved for those three pages fall
back to the default, since their section keys are now "tuning/...".

## Live FPS graph (2026-11-24, confirmed working)

The FPS counter samples every 100 ms (was 250) over a half-second window (was one second) into 600 points (60 s);
the numbers, the FG tag and the cards below change every third sample so they stay readable. The graph redraws
on every display frame (`gtk_widget_add_tick_callback`) and slides by the time since the last sample, so it
scrolls smoothly instead of stepping; the line is a Catmull-Rom curve and the newest value reaches the right edge.

## Frame rate and pacing card (2026-11-24, confirmed working, with CPU gauge and power/temperature rows)

Modelled on Veyra-NRVideo's card. SHM v25 appends `layerFrameP99Bits` (the slowest 1% of the last 240 present
gaps, published every 30 frames; 1% low fps = 1000 / it), `layerHoldMsBits` (the pacing hold before a real frame
after a generated one, smoothed), `layerGenSkipped` and `layerPassedThrough`. Info -> "Frame rate and pacing":
game fps + 1% low, three Cairo gauges (processing = `layerMsBits`; GPU usage from NVML, `dlopen`ed so the window
runs without it; load budget = processing / game frame time, green < 75 % < orange < 95 % < red), waiting to
present, skipped frames, and the features in use.

## Logs and crash reports (2026-11-24, built)

- Layer: both sinks (`layer.cpp` Log, `log.h` for the composition) go through `dlssnr::OpenLayerLog` /
  `WriteLogLine`: `DLSSNR_LOG` if set, else `~/.local/state/dlssnr/layer.log` (readable from programs in the
  Steam Runtime container, which share the home folder but not a terminal), appended, each line with time, pid
  and program name, rolled to `layer.log.old` past 8 MB; still echoed to stderr.
- GTK window (`crashlog` in gui_gtk/main.cpp): `gui.log` with every GLib/GTK/libadwaita warning and critical
  (`g_log_set_writer_func`, still forwarded to the journal) and, on SIGSEGV/SIGBUS/SIGFPE/SIGILL/SIGABRT, the signal
  and a `backtrace_symbols_fd` backtrace (program+offset; resolve with addr2line). The previous run's log is
  `gui.log.old`. A crash leaves `gui.crashed`; the next start shows an AdwBanner with "Open log". `gui.starting`
  counts starts that never ran 5 s; at two, `layout.ini` is moved to `layout.ini.crashed` (safe start, banner says
  so). Settings -> Maintenance gains "Window log" and "Layer log" rows with Open.

## Saved settings without the window (2026-11-24, confirmed working)

Only the GTK window put `config.ini` back into the header, so a helper started on its own
(`dlssnr-helper start`) on a fresh header -- after a reboot or a protocol bump -- ran on defaults: no in-game
keys (`set_toggle_key`, `set_compare_key`), default style and so on. The settings table moved to
`common/settings_table.h` (namespace `dlssnr_cfg`, locale-independent float parsing), shared by the GTK window
and a new `dlssnr-shmctl <shm> restore <ini>`, which the launcher runs right after `resume` in `cmd_start`
(`DLSSNR_RESTORE=0` skips it). The Qt window keeps its own table.

## Streaming window rule (2026-11-24, written, not yet built)

Settings -> "Streaming window" in the GTK window adds a KWin rule (group `dlssnr-chiaki-ng-size` in
`~/.config/kwinrulesrc`, listed in `[General] rules`/`count`) that forces every window whose class contains
"chiaki" to a fixed size (default 1920x1080) without a title bar, so the swapchain is that size. Written with
`kwriteconfig6`/`kreadconfig6`, followed by `org.kde.KWin /KWin reconfigure` over D-Bus; switching it off
deletes the keys and the list entry. Disabled when not on KDE or the tools are missing.
Newer Plasma rewrites the file on load: `[General] rules=/count=` becomes `Order=`, and `noborder` becomes
`decorationpolicy=none`. The code reads and writes whichever list the file has, and writes both border keys.
Confirmed working on the user's Plasma: the stream and menu both came out at 1920x1080.

## ENV_MOD connection (2026-11-24, 0.5.0, confirmed on Faugus, Steam and the picture viewer)

Connected, not merged: ENV_MOD stays its own program and calls one command of ours.

- `dlssnr-helper apply` is the whole contract. It runs `cmd_start`, which returns at once when the helper
  runs and otherwise restores config.ini before starting it. Then it restores `profiles/NAME.ini` and sets
  `fgmode` with dlssnr-shmctl. The order matters: the game's settings must land after config.ini. Problems are warnings,
  and the exit status only says whether everything asked for was done.
- Settings are global (one header), and the GTK window saves every header change into config.ini. So a
  game's profile stays in effect after the game, and "Keep" means "whatever is set now". Give every game
  that needs particular settings its own profile.
- `env_mod-run` (~/.DEV/.scripts/ENV_MOD): when the final environment has VKLayer_DLSS5=1, it reads the
  profile's `"dlss5": {"start", "profile", "fg"}` (defaults true / "" / "keep") and starts
  `systemd-run --user --collect -p KillMode=process ... dlssnr-helper apply ...` before exec'ing the game.
  - Through systemd, the helper is a child of the user manager. As a child of the game, Steam's reaper would count it as part of the game,
    and it would inherit the game's Proton variables.
  - KillMode=process keeps the helper alive when `apply` exits.
  - Without systemd-run, it falls back to a new session.
  - `--dry-run` shows the command.
- ENV_MOD GUI: the game editor's "DLSS5-NR-VKLayer" group (switch, profile combo, FG combo). It saves into the same
  profile JSON. Backups of both ENV_MOD files are in `ENV_MOD/old/*.before-dlss5`.
- The picture viewer launcher runs `apply --fg off`. chiaki-ng's ENV_MOD profile was given `"fg": "2x"`,
  so streaming gets it back.

## ENV_MOD's in-game badge (2026-11-24, 0.5.1, confirmed working)

- `BadgeKind::EnvMod` (kBadgeKinds 7), painted by `PaintEnvMod`:
  - one line at the small font, 13 font pixels tall (39 px at 1440p);
  - an antialiased blue pill with a white knob, "ENV_MOD" in blue, then the hint in white;
  - placed lower right (`_x` from the right edge). The font gained `_`.
- `EnvModText()` builds the text from `ENVMOD_GAME`, upper-cased:
  - other signs become spaces, since the font has none; the name is cut at 28 characters;
  - `ENVMOD_ON` is appended as "N ON".
- `EnvModFade` latches the DLSS5 badge's first start (within 1 s of it) and then runs on its own clock, once
  per process. `RecordBadge` now calls `BadgeFade`, then `EnvModFade`, then draws both badges, so generated
  frames carry both, as before.
- It shares `badgeOff`, so there is no ENV_MOD badge on HDR swapchains either.
- In ENV_MOD, `env_mod-run` sets the two variables for recognised games, using the profile's saved name.
  `window.json` `game_badge: false` (the Preferences switch) leaves them out.

## OSD: more information and a frame-time graph (2026-11-26, 0.5.3, confirmed: TotK 165 fps with it open)

The user kept the current look over a MangoHud-style redesign, and asked for more information and a graph.
- `OsdLine` gained `dim` (a grey title line) and `graphBelow` (the graph goes under that line).
- `OsdVk` keeps the last lines and graph samples:
  - `SetLines` (4 Hz) repaints; `SetGraph` (20 Hz, from `RecordOsd`) repaints only when the last paint has been
    uploaded (`_pending < 0`), so the four staging buffers (was three) are never overrun.
  - kRows 16, plus kGraphLines 5 of height for the graph.
  - `Paint` draws the graph with an `over` blend: a blue-grey rounded box, a fill under the line, a dashed
    median, and the column colour from the worst of its two samples (amber > 1.5x median, red > 2x). The scale's
    top is the peak x1.15, at least 2x the median, rounded up to 5 ms.
- First test: TotK fell from ~120 to ~18 fps the moment the OSD opened (log: 30 composed frames per 1.7 s).
  `Paint` wrote straight into the mapped staging buffer, which is host-visible and write-combined. The
  graph's `over` blend reads every pixel back, and reads from that memory are very slow: tens of ms per paint, 20 paints
  a second. Now `Paint` draws into `_canvas` (ordinary memory) and `Repaint` copies it across with one memcpy.
- `SwapchainState::kGaps` 240 -> 1000. `p999Ms` is found next to `p99Ms` with a second `nth_element` on the upper part.
  `RecentGaps` returns the newest `kGraphGaps` (240) gaps, oldest first.
- `sysstats`:
  - RAM from /proc/meminfo (total less available);
  - the game's resident memory from /proc/self/statm;
  - the game's CPU share from utime+stime in /proc/self/stat, over the elapsed time, divided by online CPUs;
  - the GPU name from nvmlDeviceGetName and the CPU name from /proc/cpuinfo, written once before `namesReady`.

## Auto-inject and the frame generation key (2026-12-07, 0.5.4, confirmed on the GTA 6 recomp through umu: woken and put to sleep by key, FG on and off by key, 0 skipped frames)

The user wanted the layer in games started without `VKLayer_DLSS5=1` (testing without an ENV_MOD profile), and
switched on while the game runs.
- Real injection into a running process is not attempted: a layer has to see vkCreateInstance, vkCreateDevice
  and the swapchain, and getting in later would mean ptrace and patching the game's dispatch tables.
- Instead, a second manifest loads the layer everywhere, asleep:
  - It is `VK_LAYER_NV_dlssnr_auto` (`_32_auto` for 32-bit), written by the GTK window from the installed
    manifest. It has no `enable_environment`, so the loader always loads it.
  - Its `disable_environment` is `VKLayer_DLSS5`. The loader disables an implicit layer when that variable is set
    to any value, so a program that asks for the layer the ordinary way gets the ordinary manifest only, never
    both.
  - A relative `library_path` is made absolute, because the copy lives in another folder.
  - The window remakes it at every start, so a reinstall to another place does not leave it pointing at nothing.
    `packaging/uninstall.sh` removes it.
- In the layer:
  - `EnvRequested()` is the old check. `LayerEnabled()` is now true for an auto-loaded copy too, unless
    `DLSSNR_DISABLE=1`.
  - `Awake()` is `EnvRequested() || dlssnr::InjectedAwake()`. The flag lives in `log.h`, so every translation
    unit's `Log` stays silent while asleep.
- An asleep copy:
  - still adds the device extensions and the swapchain's transfer usage, so it can wake without the game
    recreating anything;
  - asks for no extra frame-generation image (`FrameGenWanted` is false), so frame generation after a wake skips
    frames until the swapchain is recreated;
  - presents straight through after `InjectPollAsleep`;
  - leaves the repaint thread idle.
- It never creates the shared memory file, and checks the file's magic and version with `pread` before `ShmOpen`.
  `ShmOpen` re-initialises a header it does not recognise, and an asleep copy in some random program must never
  reset the user's settings.
- **Protocol v27**, after `osdKey`:
  - `injectKey`, `fgKey`;
  - `injectSeq`, `injectWant` (1 wake, 2 sleep), `injectBid`, `injectQuietMs`;
  - `injectOwner`, `injectBeatMs`.
  - The status fields survive `ShmResetSettings`.
- **Wake rounds.** The window, the CLI, or an asleep copy that saw the key does this: `injectBid=0`,
  `injectWant=1`, `injectSeq++`.
  - Every asleep copy that is presenting a workable swapchain raises `injectBid` to its area. After 250 ms, a copy
    whose area is still the bid tries to wake: a compare-and-swap on `injectOwner`.
  - Without the bid, a launcher drawing in the background could win.
- **Owner.** It is a random token from `AT_RANDOM`, not the process id: programs in the Steam Runtime container
  have their own process ids.
  - The owner refreshes `injectBeatMs` (CLOCK_MONOTONIC ms) at each present, and from the repaint thread while
    paused.
  - The window and other copies treat a beat older than 2 s as nobody.
  - An awake copy that sees another fresh owner goes back to sleep.
- **Sleeping on the key** sets `injectQuietMs` 1 s ahead, before giving up ownership. Otherwise the same key press,
  read by a launcher in the background, could start a new round.
- **Labels** FgOn/FgOff/Injected/Asleep were added to `BadgeKind` (kBadgeKinds 11). The ASLEEP label is drawn through
  the NR-off pass-through until it fades (`g_asleepLabelUntilMs`).
- **The frame generation key** flips `fgMode` 0 <-> 1 and bumps `controlSeq`, exactly like the window's choice.

## Windows port, stage 1: a platform layer (2026-12-07, branch `windows-port`, not built for Windows yet)

`common/platform.h` (namespace `dlssnr::plat`) is the one place the layer asks the operating system for
something: folders and files (UTF-8 paths, UTF-16 at the Win32 API), the process id and short name, the
program name (`/proc/self/cmdline` or `GetModuleFileNameW`), the layer's own path (`dladdr` or
`GetModuleHandleExW`), an image id (AT_RANDOM, or pid plus creation time), and the shared file
(`ShmOpenFile` / `ShmMapView` / `ShmUnmapView` / `ShmReadHead`). On Windows views are 64 KiB aligned by the
system, so the hint addresses only matter on Linux. `EnsurePrivateParent` keeps the Linux ownership and mode
check; on Windows `%LOCALAPPDATA%` is already private to the user.

`layer.cpp`, `log.h` and `capture.cpp` now use it. `AdoptPeerFd` returns -1 and `DmaBufEnabled` is false on
Windows (stage 2 replaces dma-buf with Win32 handles). Checked: Linux syntax check of `layer.cpp`,
`capture.cpp` and `composition.cpp` shows the same 68 old warnings and no new ones.

## The Windows port brought into enhanced (2026-12-11)

`enhanced` was fast-forwarded to `windows-port` (14c91b4): no merge commit, the two branches are equal again.
All of the port's code is shared with Linux behind `_WIN32` guards or `host_machine.system() == 'windows'` in meson,
and the shared memory stays v27, so nothing has to be updated in step.

What Linux gains (from the shared code): key combinations (Ctrl/Alt/Shift/Super + key, the GTK key buttons); the
OSD, badge and key labels on HDR10 and scRGB swapchains; the HDR10 8-bit rebuild-every-frame fix; the frame
generation hang fixes (image acquires outside the layer lock, no idle repaint while a present is in progress); the
asleep-layer stale-Inject fix; FG.log; the watchdog; the "Hooked via" row and the NEW BUILD mark; the digit-key fix;
the Auto-inject switch in Settings. Kept Linux-only defaults: F10 for the OSD, the idle repaint on, FG pacing hold on.
Windows-only parts (DX hook, `game-setup.ps1`, the DXVK 3.2.1 / vkd3d-proton 3.2 files in `third_party`, acrylic,
`install.ps1`) are not built or packaged on Linux.

Checked here: Linux syntax check of `layer.cpp` (the same 68 old warnings), `composition.cpp`, `capture.cpp`,
`hotkey.cpp`, `osd_vk.cpp`, `badge_vk.cpp`, `shmctl.cpp` and `gui_gtk/main.cpp`, with no errors. The helper is not
checked here (mingw), and nothing was run on Linux yet.

## A movable compare line (2026-12-15, shm v28)

`compareLeftKey` / `compareRightKey` are appended after `injectBeatMs` (header 2124 bytes, `compareLeftKey` at 2116),
defaulting to KEY_LEFTBRACE / KEY_RIGHTBRACE. `PollHotkeys` moves `compareSplitBits` while one is held and the
compare mode is not off: 1% on the first poll, then after 200 ms at 0.5 of the width a second, scaled by the time
between polls (capped at 100 ms) so frame rate does not change the speed. The composition reads the split every
frame already, and the window reloads its rows every tick, so the Split slider follows.

Held keys needed a level query beside the edge one: `Hotkeys::Held`. On evdev and X11 `NoteKey` now keeps the set of
non-modifier keys down (1 and 2 add, 0 removes), and the event reading moved into `PumpEvdev` / `PumpX11` so
`Held` can drain events without taking a press from `Pressed`. On Windows it is `GetAsyncKeyState` with the same
modifier and focus rules. The key tables gained LEFT, RIGHT, UP, DOWN, `[`, `]`, `,` and `.`; the GTK window maps
GDK's bracketleft / bracketright / comma / period to them.

Not done: dragging the line with the mouse. Linux has no reliable pointer position for the game's window from inside
the layer (evdev mice are relative, Wayland hides positions), and a click would also reach the game.

Checked here: Linux syntax check of `layer.cpp` (the same 68 old warnings), `hotkey.cpp`, `shmctl.cpp` and
`gui_gtk/main.cpp`. Not built or run yet; `hotkey_win.cpp` is not checked here.

## The compare handle and dragging it with the mouse (2026-12-15)

The handle is drawn by the composition shader (`dlssnr.hlsl`, wipe mode only, after the hairline): a disc at
(split * width, height / 2), radius `clamp(height / 36, 14, 40)` px, darkened to 30%, with a white ring and two
chevrons built from |x| + |y| = 0.55 r strokes. White is the same paper white the hairline uses, PQ-encoded on HDR10.
**`DlssNr_Shader_Vk.h` has to be regenerated** with `tools/gen_dlssnr_spv.sh` (dxc, or glslc) after this change.

Dragging needs the game's window. The layer now also hooks `vkCreateXlibSurfaceKHR`, `vkCreateXcbSurfaceKHR`,
`vkCreateWin32SurfaceKHR` and `vkDestroySurfaceKHR` (offered only when the next layer or driver has them), keeps
surface -> window, and copies it onto the swapchain. The create-infos are read through local mirrors of their
layouts, so no X11/xcb headers are needed. `pointer.h` asks where the pointer is: on X11 through its own libxcb
connection (opened by name; xcb rather than Xlib because Xlib's default error handler ends the process when a
window vanishes mid-request), QueryPointer and GetGeometry sent together, one round trip; on Windows
GetCursorPos / ScreenToClient / GetClientRect and the physical left button, only while the game is in front.
`PollCompareMouse` runs after `PollHotkeys` in the present, only in wipe mode: a left press within the handle's
radius + 8 px of the line takes it, and the split follows the pointer until the button is released.

Not possible: native Wayland surfaces (the pointer belongs to the game's own seat). Not done: keeping the click from
the game.

## Compare tags and pass keys (2026-12-15, shm v29)

The tags are two more `BadgeKind`s (`CompareTagOff`, `CompareTagOn`) painted by `PaintLabel` at half the toggle
labels' font, the OFF one in grey. `BadgeVk::SetPosition` moves a badge (clamped to the image) between records,
which works because the position is only used for the copy region in `Record`. `RecordCompareTags` runs from
`RecordBadge`, so real, generated and repainted frames all carry them; wipe only, with the line at
split * width, a gap of height / 120 and 3% from the top.

`passUpKey` / `passDownKey` are appended after `compareRightKey` (v29, header 2132 bytes), defaulting to KEY_UP /
KEY_DOWN. They act only while the compare mode is not off, so arrow-key games keep them otherwise. The count is
clamped to `helperPassCeiling` when the helper has published one. `BadgeKind::Passes` takes its text from the hint,
and `DrawToggleLabel` rebuilds it when `g_labelText` changes.

Checked here: Linux syntax check of `layer.cpp` (the same 68 old warnings), `badge_vk.cpp`, `composition.cpp`,
`osd_vk.cpp`, `shmctl.cpp` and `gui_gtk/main.cpp`. Not built or run.

## Compare tags as pictures (2026-12-15)

The text tags became pictures: `badge/tags/tag_off.svg` and `tag_on.svg` (a slanted rounded panel, black at 88%,
a neon edge in red / green with a blurred glow and a thin white core, "DLSS" in white and "OFF" / "ON" in the edge
colour, Noto Sans Black Italic). `tools/gen_tag_images.sh` renders them with rsvg-convert and writes the PNG bytes
into `badge/Tag_Images.h`. `BadgeVk` decodes them with stb_image (`core/stb_image.h`, v2.30, public domain;
`STB_IMAGE_STATIC` + `STBI_ONLY_PNG` + `STBI_NO_STDIO`, so nothing is exported into the game) and area-averages
them down to height / 12 as premultiplied RGBA, which is what the badge shader already expects. Checked by
running the same decode and scale outside the layer: 360x120 and 324x120 at 1440p, clean edges.

## Stuck modifiers on X11 (2026-12-15)

Reported as "the pass keys do nothing": the shm held the right codes (`,` = 51, `.` = 52), compare was on, but
no `[hotkey]` line appeared after the user Alt+Tabbed to the GTK window to rebind them; the mouse drag (not keys)
still worked. XI2 raw events are delivered only while an X client has focus, so under XWayland the Alt press was
seen and its release was not; `_modsHeld` stayed Alt and every press was queued as Alt+key. `SyncX11` now, at
most every 250 ms and only while something is believed held, calls `XQueryKeymap` and clears keys the server
says are up. It acts only if no event arrived during the round trip (the server sends earlier events before its
reply), so a real release that is merely in flight is never mistaken for a lost one. evdev is unaffected: it
sees every key whatever has focus.

## ENV_MOD keeps every setting per game (2026-12-15)

The user's split: ENV_MOD catches the game and owns its profile (`~/.config/ENV_MOD/profiles/*.json`); the
VKLayer never writes those profiles and only shows, on Info, which one set up the game. The profile's `dlss5`
part gains `settings`, a map of every `set_*` key to its saved text, exactly as in a config.ini.

- **Description of the settings:** the window records each saved setting as its row is built (`SchemaAdd` in
  `AddBool` / `AddSpin` / `AddChoice` / `KeyRow`, keyed through `kSettings` by field pointer, the first place a
  setting appears wins; per-pass rows in `BuildPasses`) and writes `settings-schema.json` after building the
  pages. `flip` marks a switch whose saved value is its inverse (none today: the composition switch is inverted
  in both the table and the row). One description, built from the rows themselves, so it cannot drift from them.
- **Taking the settings:** `dlssnr-shmctl save` (`WriteSettingsText` in settings_table.h, the same text the window
  writes). **Defaults:** `dlssnr-shmctl - defaults`, from a header of its own after `ShmInitDefaults`.
- **Applying:** env_mod-run writes the game's map to a temporary ini and runs `dlssnr-helper apply --profile …
  --settings-file … --envmod-profile …`; apply restores the file through `dlssnr-shmctl restore` and writes
  `launcher-game.ini` beside the shared memory, which the Info page reads.

## Not yet ported (later steps)

- Refused-raster throttle in the helper (needs Plus's `createFailed` in `core/ngx_snippet`).
- MFG frame generation: stage 1 (helper test) ported, see above; stage 2 (presenting) to do.
- Plus's pacing statistics (`[pace]` percentiles).
- GTK4 GUI: written (see above), waiting for the first build.

## Windows port, stage 1 finished: the layer DLL (2026-12-08, branch `windows-port`, cross-built, not run yet)

Built in a cloud session (Ubuntu 24.04, mingw-w64 13 posix + clang 18, `meson/cross-clang-mingw64.ini`).

| Area | Change and why |
|---|---|
| `windows/meson.build` | `VkLayer_NV_dlssnr.dll` from the Linux layer's sources. Exports come from `VkLayer_NV_dlssnr.def` (the five loader entry points, like `dlssnr.map`), so no `__declspec(dllexport)` in `layer.cpp`. `-femulated-tls`: MinGW's libstdc++ keeps `std::call_once`'s callable in emulated TLS (`__emutls_v.std::__once_callable`); clang's default native TLS leaves it undefined. `-Wl,--allow-multiple-definition`: clang emits GCC 13's `basic_string::_M_replace_cold` into the objects and `libstdc++.a` has it too; same code. lld was tried and refuses meson's `--allow-shlib-undefined`. Option `windows_layer` (default on) so the Linux packages' helper build can skip it. |
| `layer_linux/src/hotkey_win.cpp` | Replaces `hotkey.cpp` on Windows. `GetAsyncKeyState` edges, a press counts only when the foreground window is the game's process (otherwise F10 in a browser would toggle the OSD of a game behind it). Key codes stay Linux `KEY_*` everywhere (config, shm, profiles) and are mapped to virtual keys here, so one profile serves both systems. `_pending` is reused as the held-keys list. |
| `layer_linux/src/osd/sysstats.h` | NVML through a shared `OpenNvml`/`SampleNvml` (dlsym or GetProcAddress). Windows: `nvml.dll` from System32, then NVSMI; `GetSystemTimes` (kernel time includes idle, as `/proc/stat`'s total does); `GlobalMemoryStatusEx`; `K32GetProcessMemoryInfo` working set (kernel32, no psapi link); `GetProcessTimes` over `GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)`; CPU name from `HKLM\HARDWARE\DESCRIPTION\System\CentralProcessor\0`. No CPU power or temperature: Windows needs a kernel driver for both, so they stay -1 and the OSD hides them. |
| `composition.cpp` | `fcntl(F_DUPFD_CLOEXEC)` behind `DupFdCloexec`, -1 on Windows (unreachable there: `AdoptPeerFd` returns -1). |
| `helper/main.cpp`, `core/logging.h`, `core/ngx_snippet.cpp` | `DLSSNR_SHM` translated to `Z:\` only when it starts with `/`. `IsWine()` (ntdll's `wine_get_version`); on native Windows the log defaults to `%LOCALAPPDATA%\dlssnr\helper.log` and the frame generation samples go beside it. NVIDIA DLLs also from `%LOCALAPPDATA%\dlssnr\binaries`. Frame generation's real core: System32's `_nvngx.dll` (Proton) or, natively, the DriverStore folder in `HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore` `FullPath` (unverified on a real install). The `Z:\proc` pid read is left alone: it only runs when the device has the dma-buf extensions, which Windows drivers do not. |
| `windows/*.json`, `install.ps1`, `uninstall.ps1` | Two manifests like Linux: the ordinary one (`VKLayer_DLSS5=1`) and `VK_LAYER_NV_dlssnr_auto` (always loaded, asleep, disabled by `VKLayer_DLSS5=1`). The script copies to `%LOCALAPPDATA%\dlssnr\layer` and writes `HKCU\SOFTWARE\Khronos\Vulkan\ImplicitLayers` (value name = manifest path, DWORD 0). Auto-inject only with `-AutoInject`: on Windows it would load into anti-cheat games. |

First run in `win_11-gpu` (2026-12-08): the layer loaded in vkcube, found the RTX 5080, attached
`%LOCALAPPDATA%\dlssnr\shm.bin` and composed at 500x500. The helper crashed at start (0xC0000005, empty
`helper.log`). Windows' crash record pointed into `GuardVeh` at its first read of a `thread_local`: the vectored
handler runs for the debug-print exception `OutputDebugStringA` raises in the first log line, and the compiler TLS
slot it read was null there, so the handler faulted, re-entered itself and overflowed the stack. Wine never showed
it. `core/guard.{h,cpp}` now keep the per-thread state in a Win32 TLS slot (`TlsAlloc`, `GuardState`, created on
first `Guarded` call) and drop debug-print exceptions before any lookup.


## Windows port, stage 2: GPU memory through Win32 handles (2026-12-08, cross-built, not run yet)

| Area | Change and why |
|---|---|
| `helper/main.cpp` | `Win32Exchange()` = not under Wine (the helper is the same binary on both). `CreateExportable` exports `OPAQUE_WIN32` there, with a dedicated allocation and `EXCLUSIVE` sharing so the image matches the layer's import side (opaque memory is only promised to import into an image made the same way); `vkGetMemoryWin32HandleKHR` gives an NT handle kept in the existing int and closed with `CloseHandle`. The exchange turns on with `VK_KHR_external_memory_win32` and publishes `GetCurrentProcessId()` in the pid fields. Barriers use `XferQueueFamily()` (EXTERNAL on Windows, FOREIGN_EXT for dma-buf). |
| `layer_linux/src/layer.cpp` | `AdoptPeerFd` on Windows: `OpenProcess(PROCESS_DUP_HANDLE)` + `DuplicateHandle` (same user). `DmaBufEnabled` honours `DLSSNR_DMABUF` on Windows too. The device gets `VK_KHR_external_memory_win32` instead of the fd/dma-buf pair. |
| `layer_linux/src/composition.cpp` | `kXferHandleType`, `kXferQueueFamily`, `DupFdCloexec` (DuplicateHandle in-process) and `CloseXferFd` per platform. `ImportFdMemory` on Windows: `VkImportMemoryWin32HandleInfoKHR` + `VkMemoryDedicatedAllocateInfo`; a Win32 import does not take ownership, so the duplicate is always closed. |

No shared-memory protocol change: a Win32 handle value has 32 significant bits and fits the `*Fd` fields.


## Windows port, stage 3: the GTK window on Windows (2026-12-08, cross-built, not run yet)

The user's rule: no new interface. `gui_gtk` is reused; what only Linux has stays in it, greyed out, marked LINUX ONLY
(`LinuxOnly(Section&)` greys the whole list and puts the mark in the section's title line; `LinuxOnlyRow` greys one
row and adds the mark as a suffix; both do nothing on Linux).

| Area | Change and why |
|---|---|
| Toolchain | GTK4 is only in MSYS2's `ucrt64` repo (the `mingw64` one dropped it), so the window builds against a UCRT sysroot, apart from the layer and helper (MSVCRT mingw-w64 13). MSYS2's libstdc++ is GCC 16: clang 18 fails in `stl_iterator.h`, clang 20 is fine. Static libstdc++ pulls in winpthread symbols, so the C++ runtime is linked dynamically and shipped (`libstdc++-6.dll`, `libgcc_s_seh-1.dll`, `libwinpthread-1.dll`); `-lpthread` for the inline `std::mutex` code. `win_subsystem: 'windows'`: no console. |
| Bundle | GTK finds `share\` and `lib\` beside `bin\`. `glib-compile-schemas` (the Linux one reads MSYS2's XML) for the file dialogs; Adwaita + hicolor icons; MSYS2 writes `loaders.cache` at install time on Windows, so `bundle_gui.sh` writes the SVG loader's entry by hand (relative path, which gdk-pixbuf resolves from its install folder). |
| Paths | `ConfigDir()`/`DataDir()`/`DefaultLogPath()`/`IconRoot()`: `%LOCALAPPDATA%\dlssnr` on Windows (the helper's and layer's logs are there already). |
| Shared memory | `dlssnr::plat::ShmOpenFile` + `ShmMapView`, the layer's own code; the view keeps the mapping alive after the handles close. |
| Helper | No launcher script on Windows: `dlssnr_helper.exe` beside the window, then `%LOCALAPPDATA%\dlssnr\layer`. Start: `CreateProcessW`, `CREATE_NO_WINDOW`, its own folder as working directory, `DLSSNR_SHM`/`DLSSNR_LOG` set. Stop: the quit flag only. Running: any `dlssnr_helper.exe` in a Toolhelp snapshot (it may have been started by hand). |
| Liveness | `PidAlive`: `OpenProcess` + `GetExitCodeProcess` where Linux uses `kill(pid, 0)`. |
| Auto-inject | Windows: register `VkLayer_NV_dlssnr_auto.json` (beside the window, then `dlssnr\layer`) in `HKCU\SOFTWARE\Khronos\Vulkan\ImplicitLayers`; off removes every value naming that file. Same switch and Inject button. |
| Autostart | `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`, value "DLSS5-NR-VKLayer Enhanced". The row says "Start at login" (no tray to minimise into). |
| Tray | `SyncTray` returns on Windows and `trayOn` is forced off: StatusNotifierItem is D-Bus, and GLib on Windows would try to autolaunch a session bus. A Windows tray icon (`Shell_NotifyIcon`) would be new code; left for later. |
| Crash log | `signal()` for SEGV/FPE/ILL/ABRT, no `backtrace()`; the log points at Event Viewer. |
| NVML | `nvml.dll` from System32, then NVSMI. |


## Key combinations (2026-12-08, confirmed working on Windows)

A binding is one `uint32_t`, as before: the Linux `KEY_` code in the low 16 bits, `kModCtrl/Alt/Shift/Super` in bits
16-19 (`hotkey.h`). Plain keys keep their old values, so `shm.bin`, config.ini and profiles are unchanged and no
protocol bump. `KeyCodeFromName`/`KeyNameFromCode` (inline in `hotkey.h`) parse and print "Ctrl+Alt+N" on top of
the per-platform `BaseKeyCodeFromName`/`BaseKeyNameFromCode` tables. Matching is exact.

- Linux: `NoteKey` sees every key event from evdev and XInput2 (raw releases now selected too) and keeps the eight
  modifier keys' state; a key going down is queued as `code | modifiers held then`, so the modifier may be released
  before the next present asks. `Pressed` finds the exact value in the queue.
- Windows: on the frame the key goes down, `GetAsyncKeyState` of Ctrl/Alt/Shift/LWin/RWin must equal the binding's.
- GTK window: the five key rows are a button plus a clear button. A capture-phase `GtkEventControllerKey` on the window
  takes the next key press while a button waits: modifier presses alone are skipped, Esc cancels, the key is
  translated without modifiers (`gdk_display_translate_key`, so Shift+1 is not "!") and named like the table.
- Fixed in passing: `BaseKeyCodeFromName` checked "all digits" before the table, so "1".."9" became raw codes 1-9.
- The Qt window still offers single keys; it shows a combination set elsewhere as no selection.


## Info tab: "Hooked via" (2026-12-08)

A new Info row says how the tool reached the game. Only one way exists today, the Vulkan layer, so the row needs no
shared-memory field and the protocol stays v27: when a layer is alive, it is the Vulkan layer. A DX12/DX11 game is
seen only through DXVK/vkd3d-proton (Proton on Linux). The planned DX12 hook (a `dxgi.dll` proxy, technique borrowed
from ReShade) will need a field so the row can tell the two apart. The same row block now says "Win32 handles"
instead of "dma-buf" for the fast frame path on native Windows.

## HDR10 on the 8-bit path rebuilt every frame (2026-12-08)

Doom Eternal on Windows (HDR10 PQ swapchain, helper proxy 8-bit) froze once woken: layer.log had
`[comp] building 3440x1440 ...` about 30 times a second. `Composition::Prepare` stores
`_hdrTransfer = hdrProxy ? hdrTransfer : 0` but compared the stored value with the raw `hdrTransfer` (1 for PQ),
so with no float16 proxy the two never matched and every frame dropped and reallocated all surfaces. Prepare now
zeroes `hdrTransfer` when there is no float16 proxy before comparing. Shared code, so Linux HDR10 games on the
8-bit path had it too.

## Idle repaint during a long present (2026-12-08)

Doom Eternal on Windows, frame generation 2x: `[present] this present took 730 ms`, then `[layer] idle repaint:
the acquired image never became ready; giving up on this swapchain`, and the game hung. `lastPresentMs` is stamped
when a present *enters*, so a present still running after 250 ms looked idle; the repaint thread acquired one of
the three swapchain images, its fence never signalled while the game's own present held the queue, and the image
could not be released. A new `presentsInFlight` counter (held for the whole of `Hook_QueuePresentKHR`) keeps the
repaint out while any present is running. Also seen in that log: on Windows the generated frames still cross
through shared memory (no Win32 handle path for them yet), and FG's backbuffer format is 8-bit on an HDR10 swapchain.

## Frame generation without the spare image deadlocks on Windows (2026-12-08)

The second Doom Eternal run hung the same way with the idle-repaint fix in: the layer woke with FG 2x already
set, showed one generated frame on a 3-image swapchain, and the game stopped. That swapchain was made while the
auto-injected layer was asleep, and `FrameGenWanted` returns false while asleep, so no extra image was asked for.
On Windows the driver frees a swapchain image only when a later frame is presented, so `PresentGenerated`'s
zero-timeout acquire took the image the game's next acquire needed and nothing could present again. Two changes:
`FrameGenWantedAtCreate` asks for the extra image whenever FG is set in shared memory, asleep or awake (one more
image on a sleeping game costs nothing visible); and on `_WIN32` a swapchain without the extra image never shows
generated frames, logging why. Linux keeps its old behaviour there, where it was not seen to hang.

## The asleep layer woke by itself (2026-12-08)

After the spare-image change, Doom Eternal hung on its title screen whenever the window or the helper was
running, and layer.log said `woken by the inject key or the window's Inject button` 3 s after every start with
nothing pressed. `FrameGenWantedAtCreate` opened the shared memory at swapchain creation; `InjectPollAsleep`
primed `g_injectSeqSeen` only on the path where *it* opened the header, so the first present saw the previous
session's `injectSeq`/`injectWant=1` as a new round and woke. Priming is now its own flag (`g_injectSeqPrimed`),
done the first time a sleeping copy looks whoever opened the header, and the swapchain-time read uses the same
magic/version check as the asleep poll so it can never re-initialise a header from another build.

## Overlays on HDR swapchains (2026-12-08)

The OSD, the badge and the key labels were skipped on any HDR swapchain, because their sRGB colours written
straight into PQ code would put white at 10000 nits. `badge.comp` (shared by all three) now takes a mode in the
constant block's spare word (`pad` → `mode`, same size, so no layout change): 0 SDR as before; 1 HDR10 -- the
overlay is un-premultiplied, linearised, taken from BT.709 to BT.2020, scaled to 203 nits (BT.2408 graphics white)
and PQ-encoded, then blended in PQ code; 2 scRGB -- linearised and scaled to 203/80. The region round trip
(swapchain → rgba16f blit → shader → blit back) is unchanged; a blit of a 10-bit UNORM PQ image carries the code
values through as 0..1. `OverlayHdrMode(sc)` sets the mode before every Record. Blending in PQ code is not exact
light arithmetic, which only shows on the anti-aliased edges of the text.

## Idle repaint off on native Windows (2026-12-08)

With the in-flight guard in place it hung Doom Eternal once more: Inject, the helper's first frame not yet usable,
then `[layer] idle repaint: the acquired image never became ready` within a second. The game was not inside a
present this time but paused elsewhere (its own fence or acquire), which no guard on our side can see. On
Windows the repaint's acquire hands out an image whose fence only signals once the game presents again, so the
two wait on each other. The repaint thread still runs (it carries the inject heartbeat the window reads) but
skips the repaint itself on `_WIN32` unless `DLSSNR_IDLE_REPAINT=1`. Lost on Windows: a paused game's still
picture is not re-composed when a setting changes.

## OSD/labels blit in transfer layouts (2026-12-08)

F9 in Doom Eternal (Windows, NVIDIA, SDR and HDR, NVML on or off) lost the device within a second of
"[osd] built", while the same OSD runs in vkcube on the same machine. In Doom the label/OSD submit had never
run before (labels were skipped on HDR, then turned off). The composition, which works in Doom, moves the
swapchain image through TRANSFER_SRC/DST_OPTIMAL; the overlays used GENERAL for both blits. They now use the
transfer layouts too. Not yet confirmed on the user's machine. `DLSSNR_OSD_STEP` (1 = panel upload only,
2 = + read the corner, 3 = + blend, no write back) narrows it down if it still crashes.

The transfer-layout change did not fix it: the device is still lost as soon as the OSD is drawn in Doom
(though once it stayed up about 7 s). Added VK_NV_device_diagnostic_checkpoints markers around the layer's
command buffers (sync legs, pipelined pass, overlay submit, each OSD step); NoteVk logs each queue's last
markers on DEVICE_LOST as `[gpu] ...`. Default on for `_WIN32` while this is chased; remove the default
once found.

Markers result: `osd: panel uploaded` reached BOTTOM_OF_PIPE, `osd: corner read` never started, so the device
died on vkCmdBlitImage out of Doom's swapchain image (vkcube's is fine). The composition only ever copies
to and from the swapchain (CopyWholeImage blits only when the working format differs). The OSD and BadgeVk
now copy the corner into `_corner` (swapchain format, transfer-only, no view), blit `_corner` <-> the
rgba16f region, and copy back. Not yet confirmed on the user's machine.

Second markers result: `osd: corner copied` finished, so the copy out of the swapchain is fine, and the
device died on the blit from `_corner` (swapchain format) into the rgba16f region, i.e. a blit between the
layer's own images. Any blit from Doom's swapchain format is unsafe there. The overlays now use no blits:
vkCmdCopyImageToBuffer into `_regionBuf` (storage buffer, w*h*4 or *8 bytes), badge.comp unpacks/packs per
`OverlayPack` (shader_vk.h: pack 0 RGBA8, 1 BGRA8, 2 A2B10G10R10, 3 A2R10G10B10, 4 RGBA16F; srgb flag),
skips pixels the overlay does not cover, and vkCmdCopyBufferToImage back. `_corner` and the rgba16f region
image are gone; the format check is now "a format OverlayPack knows". Constants grew `pack`, `srgb`.

## Shared-memory fallback after the crash-marker build (2026-12-08)

From the first build with VK_NV_device_diagnostic_checkpoints on by default (Windows), Doom's layer log has
no "proxy imported"/"answer imported" at all, while the helper still exports both; the helper reports
"layer echo 0" for the answer. So every frame went through shared memory, which is why the game ran at
58-65 fps and FG dropped it further. Nothing in that diff touches the import path except enabling the
extension, so it is opt-in again (`DLSSNR_CHECKPOINTS=1`) and import failures are now logged. Not yet
confirmed that this restores the imports.

Same log: FG was switched on in a game started with FG off, so the swapchain had no spare image and no
generated frame could be shown -- yet the helper still generated and read back a 3440x1440 frame into
shared memory each frame. On Windows the layer now asks for generated frames only when `sc.extraImage`.

Next log: "could not import the helper's proxy image (seq 1, handle NOT opened)" -- AdoptPeerFd failed, so
the extension was not the cause. AdoptPeerFd opens the helper with PROCESS_DUP_HANDLE, which a non-elevated
game cannot do to an elevated helper; most likely the GUI/helper was started from an Administrator shell.
AdoptPeerFd now logs the Win32 error, and the helper warns when its token is elevated. If elevation must be
supported, the helper would have to push handles into the game instead (DuplicateHandle into layerPid).

Error code in: 87 (ERROR_INVALID_PARAMETER) on OpenProcess, pid 11576, while the running helper was pid
12212. Not elevation: the header held the previous helper's pid and handle. Each helper run started its
export sequences at 1, and Ensure*Out only restates pid/fd when the header's sequence differs -- a new run
found "1" already there and skipped it. Sequences now start at NextExportSeq's per-run base (pid and clock
mixed), and the header is also restated when its pid is not this process. The layer then sees a new
sequence and imports afresh, including across a helper restart in the same game session.

After the sequence fix the proxy and answer import (fast proxy), but the helper still logs "layer echo 0"
for the answer. layer.cpp did `answerViaFd = AnswerViaFd(); SetAnswerViaFd(answerViaFd);`, and
AnswerViaFd() requires `_answerViaFd`, which starts false -- a latch that can never close. Present since
03366ae (zero-copy). Now the flag is set from DLSSNR_ANSWER_FD (default on) every frame and AnswerViaFd()
decides. This turns on a path that has never run (composition.cpp dmaAnswer branches, helper fdAnswer
branch with its FOREIGN acquire/release). The helper only puts generated frames on the GPU path inside the
fdAnswer branch, so FG depended on this too. FG also hung right after its first generated frame through
shared memory in this run (log ends there); not explained yet.

With the answer fix everything crosses GPU to GPU (proxy, answer, generated frame imported) and nothing
hangs, but FG gave no extra frames: the game started with FG off, so no spare image, so the
`canPresentGen` gate (added earlier today) kept layerGenSeq/layerGenShm at 0 and nothing was shown --
silently, since PresentGenerated's message is no longer reached. On Windows every swapchain now asks for
the spare image (DLSSNR_SPARE_IMAGE=0 to go back), and the gate logs once when it blocks.

## FG hang: the acquire hook held dc->lock (2026-12-08)

With the GPU path working, FG still hung right after "first generated frame on screen", NR on or off, with
nothing logged after it. Hook_AcquireNextImageKHR took dc->lock (since 4dc63ab, for the idle repaint) and
then called the driver with the application's timeout. Doom acquires on another thread; once the generated
frame takes the spare image, its acquire blocks inside the driver while holding dc->lock, and the present
that would free an image blocks on dc->lock. Acquires now use DeviceChain::acquireLock. The application's
acquire takes it normally; PresentGenerated and the idle repaint only try_lock it and skip on contention,
so the layer never waits for an image while the application does. The repaint drops it right after its
acquire, so it is never held with an image wait inside dc->lock.

The acquire-lock build still froze in the same place (FG already on at inject): first generated frame on
screen, the present after it returned in 508 ms, then nothing. So the lock was not it, or not all of it.
A watchdog thread now reports any present, acquire or submit call that has sat at one stage for two seconds
(Stage() marks in the hooks, ProcessPresent's waits and PresentGenerated), so the next freeze names its
place in the log.

Watchdog build: no freeze, all keys work, but FG on gave 53-55 FPS against 64 off. The log shows why it did
not freeze: "spare image 0", so no generated frame was asked for or shown at all. The swapchain was made
while the layer slept, and Log() is silent then, so the reason (refused count, or not asked) was lost.
SwapchainState::spareNote now keeps it and the "no spare image" line prints it. The lower FPS with nothing
shown is the helper's FG feature still being set up/evaluated; to be checked once the cause is known.

Build time mark (asked for by the user): install.ps1 prints the time of the install and the DLL's
LastWriteTimeUtc (zip extraction and Copy-Item keep the build's mtime); the layer's "loaded" log line prints
__DATE__ __TIME__ (the build machine is on UTC).

GUI build marker (asked for by the user): gui_gtk prints "NEW BUILD __DATE__ __TIME__ UTC" in the window
title, the Info tab's Version row and the Changelog row's subtitle. No new widgets. The last test ran an old
layer (its "loaded" line had no build time) after an install from the old unzipped folder.
The Info-tab row was too far down to be seen, so the marker is also a small dim label in the header bar,
next to the app icon (the user asked for it to be visible).

With DLSSNR_SPARE_IMAGE=0 and DLSSNR_ANSWER_FD=0 removed from the user's environment (both had been set by
hand for earlier tests), FG froze Doom again right after "first generated frame on screen" -- and the
watchdog logged nothing, so no hooked call was stuck. Doom froze in its own code: most likely waiting on a
fence or semaphore (Reflex/low latency, present wait), or polling acquire with a short timeout. The watchdog
now reports, once presents stop for 2 s, how many acquires (and the last result) and submits the game made
since its last present; the first generated frame logs the game's pacing-related device extensions and the
sTypes on its present's pNext chain.

Watchdog verdict: after the first generated frame Doom made 1 submit and 0 acquires, then waited forever, with
no layer call stuck. Doom uses no Reflex/present-id extensions and its present carries nothing extra. So
Doom is blocked on its own GPU work: the game's queue stalls after our extra present. To split the cause,
GenTestMode(): 1 = present the spare image with a vkCmdCopyImage of the real (composed) frame, never reading
the helper's imported image; 2 = no extra present, helper still generating. If 1 freezes, presenting a second
image per frame is the cause; if only 0 freezes, reading/ownership of the imported image is.

Test 1 (copy of the real frame in the extra present): no freeze for minutes, 1200 extra frames, 0 skipped.
So presenting a second image is fine and reading the helper's image is what stalls Doom's queue. The only
thing test 1 leaves out is the EXTERNAL queue-family acquire/release on the imported generated image;
test 3 reads it with IGNORED families (Composition::SetGenNoOwnership).
FPS in test 1: 22 + 22 against ~70 without FG, "application presents every 46 ms". Two causes in
PresentGenerated/CountPresent: (1) vkWaitForFences(genFence) right after the generated submit blocked the
game thread for its whole GPU frame; now the fence is waited only before genCb is re-recorded (the next
frame's leg 1, behind it on the queue, was already waited for). (2) intervalMs was measured present to
present with the pacing hold in it, and the hold is half of intervalMs: a feedback loop to twice the frame
time. The extra time (generated frame + hold) is now subtracted (dc->lastExtraMs).
The helper's dumps (mfg-a-*.ppm) check out: the generated frame differs from each real frame by half as
much as they differ from each other.

Results: test 1 (copy of the real frame) 69-73 FPS, no freeze, interval 21 ms (was 46 ms) -- the pacing and
fence fixes work. Test 3 (generated image read with IGNORED families) still froze: the ownership transfer
was not the cause. Cause found by comparing the imports: the helper creates every exported image with
TRANSFER_SRC|TRANSFER_DST|SAMPLED; the layer's proxy and answer imports match, but ImportGeneratedFd left out
SAMPLED. OPAQUE_WIN32 memory is only valid in an image created with identical parameters, and NVIDIA picks
the image's internal layout/compression from the usage, so the blit read it wrongly and Doom's queue
stalled. ImportGeneratedFd now uses the same usage. Helper dumps b/c: each generated frame differs from the
real frames by about half their difference, as expected.

The usage fix alone did not stop the freeze (same watchdog picture). Pattern over every run: whatever put an
image into Doom's swapchain with vkCmdBlitImage on Doom's queue broke it -- the overlays (DEVICE_LOST, fixed
by going blit-free), generated frames via shared memory (froze, Dec 8), generated frames imported (froze);
test 1, which used vkCmdCopyImage, ran for minutes. So on Windows the helper makes genOut B8G8R8A8_UNORM and
blits fgInterp into it on its own queue; the layer imports it as B8G8R8A8_UNORM and vkCmdCopyImage's it into a
same-size BGRA swapchain (blit kept only as the fallback for other formats or sizes). Linux/Wine unchanged.

Copy instead of blit: no freeze. Doom main menu: no NR 165 (vsync), NR 76, NR + FG reported 68-71, with
"the application presents every 14.1 ms" and 0 skipped over 5400 generated frames -- about 71 real + 71
generated. Pacing hold left on by default (it costs little at 14 ms); pace.txt / DLSSNR_MFG_PACE for A/B.

Main-menu FG run after the push: OSD total 69-74, jumping. The log's 600-frame blocks took ~18 s, so only
~32 generated (and ~32 real) frames per second, while the game's own part stayed at ~14 ms: about 16 ms per
frame is the layer's (hold ~7 ms, the rest probably the extra present blocking on vsync). A per-frame time
breakdown (compose+helper, previous copy, acquire, record+submit, generated present, hold, real present) is
now logged with every 600 generated frames.

pace.txt = 0 (no hold): Doom main menu FG 2x 98-101 FPS, short dips to 83, against 69-74 with the hold.
The hold sleeps on the game's thread, and at vsync the display spaces the presents anyway. Windows now
defaults to 0; Linux keeps 1 until measured there.

GUI acrylic on Windows: no compositor blur rule to turn on there, so below 100 % opacity the window asks
DWM for it itself: user32 SetWindowCompositionAttribute (WCA_ACCENT_POLICY, ACCENT_ENABLE_ACRYLICBLURBEHIND,
tint alpha 1), set on realize/map and on every opacity change, removed at 100 %. GTK's client-side shadow
margin would be blurred too, so while see-through the window drops its CSS shadow and rounded corners and
DWM rounds the corners (DWMWA_WINDOW_CORNER_PREFERENCE, Windows 11). DLSSNR_GUI_ACCENT=3 gives plain blur,
0 none, for tests. Links dwmapi.

First try (accent policy alone) made the window solid dark at 47 %: GTK 4.24 draws through DirectComposition
over the window's own black surface, and the accent made DWM show that surface opaque. Now: the client area
becomes DWM glass (DwmExtendFrameIntoClientArea -1) and Windows 11 22H2+ puts its acrylic backdrop under it
(DWMWA_SYSTEMBACKDROP_TYPE = 3), with DWMWA_USE_IMMERSIVE_DARK_MODE following the style; older builds use
the accent with the glass. DLSSNR_GUI_BLUR = acrylic (default) / mica / tabbed / accent / blur / glass for
tests; gui.log says which ("[gui] window backdrop: ..."), since gui.log now also keeps g_message lines.

NEW BUILD mark: two lines (bold "NEW BUILD", then the stamp). gtk.ini keeps build= and build_runs=; the header
mark and the title's stamp show for the first 3 starts of a build only. Info's Version/Changelog rows keep it.

Acrylic test results (Windows 11): the system backdrop works while the window is active; inactive, Windows
shows its flat fallback grey. "accent" on top of the glass is still solid black under GTK's DirectComposition
content, so it stays a test value only. To keep the acrylic when inactive, the window procedure is wrapped
(SetWindowLongPtr GWLP_WNDPROC; no comctl32 import) and WM_NCACTIVATE(FALSE) goes on as TRUE while the window
is see-through. GTK's focus follows WM_ACTIVATE, not touched. DLSSNR_GUI_KEEP_ACTIVE=0 turns it off.

WM_NCACTIVATE trick did not keep the acrylic on an inactive window: removed (inactive grey is Windows' rule).
The 15:30 build was grey even while active from the start; the 15:10 one blurred after the slider moved. The
backdrop is now set again 300 ms and 1.5 s after the window maps, and whenever it becomes active.

Info stats on Windows: cpu::Sample uses GetSystemTimes there (was /proc/stat only). helperVramMB was never
written by the helper on any platform: the helper now publishes DXGI's per-process CurrentUsage
(IDXGIAdapter3::QueryVideoMemoryInfo, largest hardware adapter; dxgi.dll loaded at run time, once a second).
layerMsBits is now always measured (two steady-clock reads per frame) instead of only with DLSSNR_TIME=1,
so Processing / Load budget / Layer time per frame and the OSD WORK line have values; with FG in sync it is
the whole round trip (~16.6 ms). The Info "29 generated / 28.7 answers" against the card's 49 was a dip
caught in the second screenshot (graph min 54), not a counting bug. NEW BUILD mark: yellow with a pulsing glow.

LinuxOnlyRow on a switch row: shown off on Windows, with its notify handlers blocked while it is set, so
gtk.ini keeps the stored value (close_to_tray defaults to on, which showed as an "on" greyed switch).

Auto-inject switch also in Settings (System tray and startup), same handler as Inspect's; UpdateInjectUi keeps
both in step.

DX hook stage 1a (dx_hook/): dxgi.dll proxy (user chose it over injecting into a running game: from the
start it sees swapchain creation, so FG can later ask for a spare buffer, and for D3D12 it gets the present
queue as CreateSwapChain*'s device argument). Exports CreateDXGIFactory/1/2, DXGIGetDebugInterface1,
DXGIDeclareAdapterRemovalSupport, DXGIDisableVBlankVirtualization (ReShade's set), each forwarded to
System32\dxgi.dll loaded on first use. Vtable patches (shared per class): factory CreateSwapChain (10),
ForHwnd (15), ForCoreWindow (16), ForComposition (24); swapchain Present (8), ResizeBuffers (13),
Present1 (22). Proof: a 48x48 green ClearRenderTargetView rect on the present queue (D3D12, 4 allocators
+ fence) or ClearView (D3D11), and dx.log with API, size, format, buffers, presents per second. Test game:
Dune: Awakening in its single-player mode (no anti-cheat there, per the user).
Chain-load: if dxgi.chain.dll sits next to the proxy (an existing game-folder dxgi.dll renamed), Real()
loads it instead of System32\dxgi.dll; Dune's Win64 folder already ships a dxgi.dll.
First Dune run: crashed right after "marker ready" (no presents logged). Added: dx.txt (marker=0/1),
a vectored handler logging fatal exceptions (AV, stack overrun, heap corruption; module+offset, max 8),
step logs for the first 3 presents, and DEVICE REMOVED + GetDeviceRemovedReason after Present. Log lock
is recursive so the handler cannot deadlock inside Log().
GUI status without touching shm (still v27): the proxy rewrites %LOCALAPPDATA%\dlssnr\dx_status.txt
(key=value: pid, exe, api, width, height, format, buffers, fps, chain, marker, time in unix seconds) about
once a second, via a .tmp file and MoveFileEx. The GUI (ReadDxStatus, Windows only) uses it when time is
within 5 s and the pid is alive. User saw the proxy hook Doom Eternal: NVIDIA's Vulkan present goes through
a DXGI swapchain, so in a Vulkan game both show (same pid as the layer).
Second Dune run: green square seen, 3 presents fine, then ~900 presents/s (loading screen, flags 0x200
ALLOW_TEARING) and an access violation reading 0 in nvwgf2umx.dll+0x226a93. Likely cause: Mark12 reset
an allocator after a 100 ms wait even when the GPU had not finished it. Now 8 allocators, a 2 s wait,
and the marker turns itself off instead of resetting early. Doom FPS was the same with and without the
proxy (54-98 vs 60-95), so the proxy is not the Doom slowdown.
FG.log (user asked): lines starting "[mfg]" are copied there. Layer: log.h WriteLogLine (one sink,
same lock, 8 MB rotation, DLSSNR_LOG's folder when set). Helper: core/logging.h Log (adds HH:MM:SS and pid,
since helper lines have no time). Both processes append to one file ("a" mode).
Dune on native Windows via vkd3d-proton 3.2 + DXVK 3.2.1: random GPU-lost crash on the first UI frame
(UE log: Breadcrumbs 'RHIThread', SlateUI) while our auto-inject layer was asleep. Auto-inject off: 3/3
starts fine. DLSSNR_SPARE_IMAGE=0: 3/3 fine. So the Windows always-on spare swapchain image is the cause
for translators. InstanceChain::translator is set when pEngineName starts with vkd3d/DXVK (case-insensitive);
such a swapchain gets the spare only if FrameGenWanted (awake + fgMode). Doom and other native Vulkan
games keep the always-on spare (Doom hung without it). DXVK's d3d11.dll also fixed the Alt+Tab/exit crash
in nvwgf2umx.dll; dxvk.conf hideNvidiaGpu=False removes the AMD warning but crashes Dune at start.
First fix (spare only) still crashed once with auto-inject on. Now an asleep translator swapchain gets no
TRANSFER_SRC/DST usage either, and a swapchain without both usages is passThrough (composition copies need
them) until the game recreates it. Two LogAlways lines (instance engine name, swapchain asleep/awake) show
the detection even while asleep. Device extensions are still added; next suspect if it crashes again.
Result: 3/3 starts fine, 3/3 injects fine; but FG.log showed "no spare image" for the asleep-made swapchain
(the user thought FG ran; the helper generated, the layer could not show). Hook_QueuePresentKHR is now a
wrapper over PresentInner: when awake and g_anyTranslator, a VK_SUCCESS present on a translator swapchain
that is madeAsleep, or lacks the spare while FG is wanted, returns VK_SUBOPTIMAL_KHR (max 240 per
swapchain, logged first/last) so DXVK/vkd3d recreate it. The "restart the game" text says so for
translators. Still open: Alt+Tab / exit crash came back once the layer is awake (logs needed), and the
UE AMD-driver warning. third_party gets DXVK 3.2.1 (dxgi, d3d11) and vkd3d-proton 3.2 (d3d12, d3d12core),
same file sizes as the user's files (hashes not compared); 2.7.1 vulkan-1.dll stays for the Linux Wine runtime.

## game-setup.ps1: vkd3d-proton/DXVK into a game, with Unreal's driver warning off (2026-12-10)

- What Dune: Awakening needed by hand, in one script: DXVK 3.2.1 `dxgi.dll` + `d3d11.dll` and vkd3d-proton 3.2
  `d3d12.dll` + `d3d12core.dll` next to the .exe. DXVK's `d3d11.dll` is required: without it Alt+Tab and exit
  crashed in `nvwgf2umx.dll` (vkd3d's DXGI and NVIDIA's D3D11 mixed).
- DXVK reports the NVIDIA GPU as AMD (VendorId 1002). `dxgi.hideNvidiaGpu = False` removed Unreal's driver
  warning but crashed Dune at start, so the spoof stays and the warning is turned off instead:
  `[SystemSettings] r.WarnOfBadDrivers=0` in `%LOCALAPPDATA%\<Project>\Saved\Config\Windows*\Engine.ini`,
  where `<Project>` is the folder above `Binaries\Win64`. If no Engine.ini exists yet but `Saved` does, the
  script creates `Saved\Config\Windows\Engine.ini`.
- Every change is listed in `<game>\dlssnr-backup\setup.txt` (`installed=`, `replaced=`, `ini=line|section`);
  `-Undo` reads it, removes our DLLs, moves the backups back and takes out only the line (and the section,
  if the script added it and it is still empty). The record is written even if a step fails half way.
- The script refuses to run over the stage-1a proxy test (`dxgi.chain.dll` present).
- Sources: `vkd3d\*.dll` beside the script (package layout), else `..\third_party\...` (repository layout).
- Not run here: the container has no PowerShell. Untested until the user runs it.

## vkd3d start-up pause (2026-12-10)

- User's runs, Dune: Awakening with DXVK 3.2.1 + vkd3d-proton 3.2 on native Windows:
  `;r.WarnOfBadDrivers=0` (box shown, OK clicked) ran; `r.WarnOfBadDrivers=0` crashed at start
  (`LogRHI: Error: Breadcrumbs 'RHIThread'`, about 2 s after the window); with Auto-inject off and the
  line active it crashed too. So the crash is vkd3d/DXVK with Dune, and the box only hid it.
- Unreal checks the driver (and shows the box) after its adapter-probe D3D12 device and before the real
  one (DuneSandbox.log: warning check at :026, breadcrumb setup for the real device at :394). The layer
  now sleeps in vkCreateDevice before the first two devices of a vkd3d instance (engine "vkd3d"), 2000 ms
  by default on Windows, 0 elsewhere; `DLSSNR_VKD3D_START_PAUSE_MS` overrides it (max 30000). Logged.
- Untested: if 2 s is not enough, a longer wait is the next try; if a wait does not help at all, the
  script goes back to leaving the warning on.
- Result: the 2 s wait did not help (box off still crashed). Reverted, so no start-up wait in the layer.
  game-setup.ps1 now leaves the box on by default; `-HideDriverWarning` writes the Engine.ini line.
  The user's call: keep the box, click OK. Cause of the crash without the box still unknown.

## Frame generation 3x-6x, part 1: does the model make several frames per pair? (2026-12-15, written, not built)

User, with a new 280 Hz monitor: 2x looked the same, because 3x/4x had never been built. Policy from the user:
for streamed pictures (chiaki-ng: 30 or 60 fps) limit the mode by what the monitor fits; in games leave
NVIDIA's full range up to 6x (Crimson Desert runs 45-62 fps at full settings, so 4x is 180-248 fps on 280 Hz).
The streaming limit comes with part 3.

- `fgMode` now means generated frames per real one: 1 = 2x ... 5 = 6x (`kMaxFgMode` in the helper, clamped at
  start). No layout change, so no SHM version bump.
- `NgxSnippet::fgFrameCount` (set by the helper from `fgMode` before the build, `DLSSNR_MFG_FRAMES` still
  overrides) feeds the create contract's `MultiFrameCount` and every evaluate's `MultiFrameCountMax`. The feature
  is built once and never released (release/re-create hang in NGX's core), so the count is fixed per helper run;
  a different choice later is logged with "restart the helper".
- `MfgStep` evaluates `MultiFrameIndex` 1..N for each real pair, one submit each, every index but the middle
  first and the middle last, so `fgInterp` holds the middle one for the existing 2x transport. The extra ones are
  read back and logged on the first frames and every 120th, with samples at frame 900. `BackbufferFrameID` stays
  the same for the evaluates of one pair (`fgSamePair`), so the model does not take them for new real frames.
- Open question this answers: does NVIDIA's model give N distinct frames by this route? A reference project had
  to patch the snippet's architecture clamp to raise the count. If the extra frames are refused (MustCallEval=0,
  failed evaluates) or come out identical, that clamp is reached here too.
- Part 2: carry N generated frames to the layer (more dma-buf exports / shared-memory slots, an SHM bump).
  Part 3: the layer presents them evenly spaced (every 1/(N+1) of the real gap), and the stream limit.
- Checked here: layer, GTK window and `ngx_snippet.cpp` syntax-check clean. The helper, against the host's MinGW
  headers, shows the same 8 errors before and after the change, all inside GCC 16's libstdc++ (this shell's clang
  is older); none in the project's code.

## Info -> ENV_MOD only while the game runs (2026-12-15)

User: the section still showed Crimson Desert with no game running. launcher-game.ini only said which game
was set up last. `dlssnr-helper apply --pid PID` now writes `pid=` (digits only); env_mod-run passes its own pid,
which becomes the game's (it execs the game), and only when the installed helper's script knows `--pid)`, so a
new ENV_MOD with an old helper still applies. The window shows the game while `/proc/PID` exists, else "no game
running through ENV_MOD (last: NAME)"; a file without a pid counts as ended. If a launcher chain forks and
exits, the pid ends early: ENV_MOD's exit watcher now logs that ("ended after N s").

## Update check (2026-12-15, step 2 of the user's three)

`tools/dlssnr-update` (bash, installed to ~/.local/bin): `check [--notify]`, `apply`, `terminal`,
`set interval off|6h|12h|daily|weekly`, `set follow releases|commits`, `timer`, `status`.
- Config `~/.config/dlssnr/update.ini` (interval, follow, optional vklayer_dir/envmod_dir); `installed.ini` from
  local_install.sh (version, commit, dir). State `~/.cache/dlssnr/update.ini` (per program: state
  update/current/blocked/error/absent, note, installed, latest, target commit) and `update-notes.md` (the
  CHANGELOG sections newer than the installed version, else commit titles). flock'd.
- Check: `git fetch --tags` of the branch's own upstream (the Enhanced clone follows `mine`, never origin);
  releases = newest version tag merged into the upstream branch, compared with `sort -V`; commits = HEAD..@{u}.
  No tags (ENV_MOD) falls back to commits. GIT_TERMINAL_PROMPT=0, 90 s timeout.
- Blocked: HEAD not an ancestor of the target (local commits), or local changes in files the target changes;
  other local changes (the deleted workflows here) do not block a fast-forward.
- Apply: re-check, warn when a process has the layer mapped (/proc/*/maps), `merge --ff-only` each, VKLayer
  `tools/meson-build.sh && ./local_install.sh`; on success restart the helper (if running), dlssnr-gui-gtk and
  ENV_MOD's window (if running), then re-check so the mark goes. A failed build restarts nothing.
- Timer: dlssnr-update.timer/service in ~/.config/systemd/user, OnBootSec=3min, OnUnitActiveSec, Persistent;
  `--notify` sends one desktop notification per offered build.
- Window: the header's NEW BUILD mark is now a menu button (`update::`): "NEW BUILD / 0.5.8 available" while
  offered, the build stamp for the first starts of a build otherwise; popover with the notes, Check now and
  Update now. Settings -> Updates (interval, offer, last check with blocked/error reasons). At start it checks
  when the last check is older than the interval.
- Tested here on throwaway clones: current (0.5.7), offered (0.5.6 -> 0.5.7 with its CHANGELOG section;
  ENV_MOD 2 commits behind), blocked by a local commit, blocked by a local change in a touched file, not
  blocked by an unrelated one. Not run: apply's build and restarts, the timer, the windows on screen.
- Later: release downloads for people without a build toolchain (needs public releases), package installs
  (pala -Syu in the terminal).

## NEW BUILD in the tray and the taskbar (2026-12-15)

User: a glowing, blinking icon in the taskbar and the tray when a new build appears.
- Icons: `tools/gen_update_icons.py SRC OUT` nests the app icon (212 px of 256) in a blurred yellow ring and
  adds a glowing yellow badge with an up arrow: `packaging/icons/io.github.dlss5vklayer.gui-new.svg`,
  `...gui-off-new.svg` (installed by local_install.sh), ENV_MOD's `org.envmod.gui-new.svg` (copied into its
  private icon folder by ensure_icon).
- Tray (StatusNotifierItem): while `update::g_offered`, Status `NeedsAttention`, AttentionIconName = IconName,
  and a 700 ms timer switches IconName between `-new` and plain (NewIcon + NewAttentionIcon each time).
- Taskbar: the app's own button cannot be redrawn by the app; `com.canonical.Unity.LauncherEntry.Update`
  (count 1, count-visible, urgent) gives Plasma's badge and attention highlight (Plasma animates it; an app
  cannot make it blink longer). Sent when the offer changes, and once at start (clears a stale one).
- Checked: the window syntax-checks; ENV_MOD's tray logic off-screen (icon names, status, blink, stop) and
  its icon copy. Not seen on a real Plasma panel yet.

## Frame generation 3x-6x, part 2: all generated frames on screen (2026-12-15)

The 4x test (Atomic Heart, 3440x1440, 44 fps) showed the helper side works: built for 3 per real frame,
all 3 pictures, about 10.6 ms for the set, the 2 extra about 2 ms. Only the middle one reached the screen.
- Helper: `fgStack` (fw x fh*count, RGBA8, transfer src/dst), made with the feature when count > 1. Each
  evaluate (index 1..count, in order now) is followed on the same command buffer by a copy of fgInterp's
  w x h corner into row (index-1)*h. `fgStacked` = count when all went in. Without the stack the old
  middle-last order is kept and one frame crosses.
- Protocol v30: `genCount` appended (offset 2132, size 2136); `kGenRegion` = 2 * kGenFrame (five 4K frames);
  `kMaxGenFrames` 5. The helper stores genCount before EnsureGenOut (the exported image is w x h*genCount,
  so a change re-exports) and again with genWhere per answer. Shared memory: the stack read back in one go
  when w*h*genCount*4 fits the region.
- Layer: ImportGeneratedFd(fd, w, h*rows, rows); GeneratedImported checks the row count; RecordGenerated
  copies/blits row `_genSlot`. ProcessPresent only records where the frames are (sc.genCount, genWhere,
  genPx/genW/genH); PresentGenerated(slot, parts) picks its frame after waiting for the previous copy (the
  staging buffer is reused) and returns shownAt + interval * pace / parts (2x: unchanged, half the gap).
  Slot 0 goes out in the swapchain loop; the rest from the pacing wait, each waited for outside the device
  lock and presented under it; a frame that finds no image ends the run and the real frame goes out.
  Linux swapchains ask for 2 spare images when fgMode >= 2 (3x+).
- Checked: the layer and the window compile (only old warnings), the helper's MinGW check shows the same
  libstdc++ diagnostics before and after and none in project code. Not run yet.
- Next: part 3, the limit for streaming apps (chiaki-ng: what the monitor fits).

## Frame generation's present thread, and the remembered FG mode (2026-12-15)

The first 4x test showed "24 + 24 FG" against 44 fps with FG off, and the helper had been built for 2x.
- Why the real rate halved: the hold before the real frame (half the interval at 2x) ran on the game's
  present, so the game could not start its next frame; GPU 63 % instead of 88 %. It never showed with
  chiaki-ng, whose stream sets the pace. At 4x the wait would be three quarters of the frame.
- Present thread (Linux, on unless DLSSNR_ASYNC_PRESENT=0): when a composed frame has generated frames, the
  only swapchain, the game's waits already consumed by our submit, and a pNext chain CopyPresentChain can
  carry (present id / id2, swapchain-maintenance1 fence and mode; incremental-present regions dropped),
  ProcessPresent's work stays on the game's thread and a PresentJob is queued. PresentThreadMain shows the
  generated frames via PresentGenerated (dc->lock per present, waits outside it) and then the real frame
  with the copied chain. The game's present returns the previous job's error, if any. The next present,
  DestroySwapchain and DestroyDevice wait for the job first (the time a present waits is left out of the
  measured interval). presentsInFlight stays raised while a job is queued so the repaint keeps out.
  Spare images: 2 while the thread is enabled (the game acquires its next image while the real one waits).
- Helper built for 2x: fgMode was 0 at its start (F8), and MfgWantedFrames fell back to 1. v31 adds
  fgLastOn (offset 2136, size 2140), saved as set_frame_generation_last; the helper, the window's tick and
  the F8 key all keep it current, the helper builds for it when fgMode is 0, and F8 turns FG on at it.
- Checked: layer, composition, shmctl and the window compile (only old warnings); the helper shows the same
  8 libstdc++ errors as before and none in project code. Not run yet.
- First run of the thread (4x, Atomic Heart, shared memory): 18 + 54 FG, 0-61 skipped per 6000, the game's
  own interval 31 ms plus 7.7 ms waiting for the set. Each step was counted from the previous frame's
  present, after its fence wait and a 20 MB memcpy, so the set ran longer than the game's frame. Now the
  steps are anchored on the first frame (first + k * step), and the staging buffer has a part per slot:
  slot k+1 is copied in right after slot k is presented (genPrepared), before the wait for its turn.

## Frame generation after the answer: the pipelined helper (2026-12-15)

Test before it (2x, Atomic Heart, shared memory): 30 + 30 = 61, against 42 with FG off. The layer's
"compose+helper" was 19-21 ms a frame: the game's present waited for the model and frame generation both.
- Protocol v32: genLater (layer -> helper, per request), genResp (helper -> layer), layerGenUsed (layer ->
  helper). Offsets 2140 / 2144 / 2148, header 2152.
- Helper: ProcessFrame skips MfgStep when MfgEnabled and genLater == 1 and keeps the frame (ns.lateFrame).
  The loop stores seq_resp, then FinishLateGen: MfgStep, a wait (40 ms at most) for layerGenUsed ==
  lastOffered, then the dma-buf export (RecordGenExport, the block that used to sit inside the answer's
  submit, now a function both use) or the shared-memory readback, genW/H/Count/Where, genReq, a release
  fence, genResp.
- Layer: PresentInner decides mayDefer up front (thread on, one swapchain, FG wanted, a copyable pNext
  chain) and waits for the thread only to take the queued job (all of it when not deferring, and before a
  deferred-but-not-queued real present). ProcessPresent stores genLater, lets go of the game's lock
  (dc->gameLock) around ShmProcessFrame, and records genLaterReq instead of picking up. The thread
  waits (100 ms at most) for genResp, picks the frames up (PickUpGenerated, the old pickup as a function),
  shows them, waits the last copy's fence on the dma-buf route, stores layerGenUsed, then presents the real
  frame. Two jobs may be in flight: jobQueued / jobRunning.
- Checked: layer, composition, shmctl, window and helper compile with only the old diagnostics. Not run.
- First run (Atomic Heart): 4x 26 + 79 = 106 (FG off 44), SKIP 0, GPU 93-97 %: the real rate is now GPU
  time (model ~12 ms + frame generation). Flicker remained and went almost away with the OSD off.
  RecordOsd repainted the OSD canvas (CPU Paint + memcpy, every 50 ms for the graph) on whatever present
  came next, now mostly PresentGenerated on the thread, under dc->lock. RecordOsd(repaint=false) for
  generated frames: they only draw; DrawToggleLabel (the real frame) paints.

## Helper restart on a frame generation mode change (2026-12-15)

- The flicker fix confirmed: no flicker with the OSD on (4x: 104-106, 26 + 78).
- v33: fgBuilt (offset 2152, header 2156). The helper stores NgxDlssgFrameCount when frame generation is
  built (0 when unavailable), and 0 at start and at exit.
- Window: FgModeCheck in the 1 s OnTick. want = fgMode, or fgLastOn when it is 0. With a helper running and
  fgBuilt != 0, a want != fgBuilt that lasts 1.5 s stops the helper (fgRestartPending) and the next ticks
  start it again once it is down. A toast says so.
- Not covered: the helper after an NGX re-initialisation (a resize) keeps fgBuilt but has frame generation
  off until restarted.
- Auto-restart confirmed (4x -> 2x: 36 + 36). Flicker with the OSD came back at 2x: DrawToggleLabel drew
  (and painted) the OSD on the real frame from the game's present, which with the pipelined helper runs
  while the thread still shows the previous set; the generated frames of set n used the panel painted for
  real frame n+1, newer than real frame n's. DrawToggleLabel(only): the game's present draws only the label
  for a deferred frame (1), and the thread draws the OSD on job.real (2) after the last generated frame,
  before the hold. The skips in that run (42 and 33 at once) came with the helper restart and three sets
  that missed the 100 ms wait.

## Frame generation 3x-6x, part 3: the streaming-app limit (2026-12-16)

User policy: streaming apps like chiaki-ng are held to what the monitor fits; real games get NVIDIA's
full range up to 6x. (Reflex 2 Frame Warp looked at the same day and set aside: the ReShade add-on it was
seen in is unstable.)
- v34: displayHz (window, mHz, highest monitor refresh via gdk_monitor_get_refresh_rate), displayHzSet
  (user, Hz, saved as set_display_hz, also in the Saved struct), fgCap (layer: largest fgMode usable, 0 no
  limit), layerStream. Offsets 2156-2168, header 2172.
- Layer: IsStreamApp (ProgramName against chiaki, moonlight, greenlight, steamlink, parsec, or
  DLSSNR_STREAM_APPS; "none"). StreamCap in CountPresent: base = 1000 / intervalMs, fits = hz * 1.02 /
  base, cap = clamp(fits - 1, 1, 5), published after it held 3 s. Cleared at DestroyDevice. The OSD's
  MODE says "FG nX FIT" when the cap is below the chosen mode.
- Helper: MfgWantedFrames takes min(chosen, fgCap). Window: FgModeCheck stores displayHz each tick and
  compares fgBuilt with the capped mode, so the existing auto-restart rebuilds for it; the FG label says
  "FG 6x · 4x fits the display".
- Never less than 2x: a stream faster than half the refresh rate still gets 2x.
- Checked: layer, shmctl, window, helper compile with only the old diagnostics. Not run.
- Fix (same day): chiaki-ng's AppImage starts as ./AppRun (a link to usr/bin/chiaki), so ProgramName alone
  missed it; IsStreamApp also matches the file name of readlink(/proc/self/exe).  The readlink is Linux-only (#ifndef _WIN32): layer.cpp is also built into the Windows layer DLL, whose
  ProgramName already is the real exe; without the guard the Windows build failed.
- Fix (same day): with chiaki-ng nothing toggled. It made a second 1920x1080 swapchain for the stream
  and kept the first alive; ClaimPrimary only gave the role to a larger area, so the stream's swapchain
  was "not primary" for good. PrimarySwap now has lastMs; a primary quiet for 500 ms is taken over by a
  presenting swapchain (logged "takes over as primary").
- chiaki-ng hung ("not responding") when a stream ended, after its own "Session has quit"; the
  watchdog saw no present, acquire or submit in the layer. The teardown waits (present thread and
  vkDeviceWaitIdle in DestroySwapchain, the thread joins in DestroyDevice, the driver's destroy) now set
  g_stPresent stages, so the next hang names its wait. Cause not yet known.
- NEW BUILD stamp: InstalledStamp() reads installed.ini (installed + short commit, written by
  local_install.sh) and is what build/build_runs in gtk.ini count; kBuildStamp only where there is no
  record. Before, layer-only updates left the window binary (and its __DATE__) unchanged, so no mark.
- After 0.5.9: chiaki-ng's picture froze after the primary handover. Its acquire (timeout 0) got
  VK_NOT_READY (watchdog: "1 acquires (last result 1)", then no presents) while generated frames held
  the images ("no free swapchain image for a generated frame"). Hook_AcquireNextImageKHR retries a
  NOT_READY/TIMEOUT with a timeout under 100 ms once, with 100 ms, when FG is wanted, the layer is awake
  and the swapchain is primary. No deadlock: PresentGenerated only try_locks acquireLock and skips.
- After 0.5.10: chiaki-ng froze again: helper restart for the cap change (4x -> 6x at 45 fps), the stream
  paused, the idle repaint started ("generated frames NOT asked for ... repaint 1", "frame held") and the
  present stayed stuck in "waiting for the helper's answer" for over a minute. The repaint loop now skips
  while FrameGenWanted(dc) or IsStreamApp() (forward-declared). The same repaint was spinning on an
  out-of-date swapchain in the exit hang, so that one may be gone too.
- 0.5.11 test: froze before the first stream frame: "no free swapchain image for a generated frame",
  then the program's acquire gave 1 (VK_NOT_READY) and no "[mfg] the program's acquire found no free
  image" line, so the retry never ran (IsPrimary was false: the stream swapchain takes over on its first
  present, after that acquire). The retry now drops IsPrimary, loops 10 x 100 ms, and logs the reason
  ("not waited: awake, frame generation") when it does not run.
- 0.5.12 test: same freeze, and neither acquire log line: chiaki-ng's timeout was >= 100 ms and still
  VK_NOT_READY, so the images stay held longer than a short wait (cause unknown; no leak found in
  PresentGenerated). The retry now ignores the program's timeout (10 x 100 ms, logging timeout and
  result); after that the swapchain's genOff is set (under dc->lock) and the program's acquire gets
  another second. Fail-open: the stream goes on without generated frames.


- 0.5.13 works in chiaki-ng (156 generated frames/s). The log answered the cause: chiaki-ng acquires with
  timeout UINT64_MAX and the NVIDIA driver still returns VK_NOT_READY while generated frames hold the
  images; the layer's retry got one, but each retry took the full 100 ms. Now 200 x 5 ms, logged at the
  first 5 and every 100th (count included). The Info row shows fgCap when it holds the mode.
- chiaki-ng a few seconds in: FG built for 6x, StreamCap published 4x after 3 s, FgModeCheck restarted
  the helper: 1 s answer waits, then "no answer x4 ... retrying in 5s". MfgStep now returns false (real
  frame alone, genResp still answered) while layerStream == 1 and fgCap == 0, for at most 6 s; and
  ShmNeuralEnabled re-enables at once when helperState goes back to kHelperRunning (lastHelperState).
- 0.5.14: the stream itself is stable (5x, no restart). chiaki-ng still hangs after "Session has quit":
  0 acquires, 0 submits, no layer stage (no vkDestroySwapchainKHR yet). New g_stWait mark for the
  app's vkQueueWaitIdle (now also staged), vkDeviceWaitIdle, vkWaitForFences and vkWaitSemaphores(KHR)
  -- the last two names hooked only when next_dpa has them. DumpThreads() logs /proc/self/task
  comm/state/wchan/syscall once per stop, 10 s in (Linux only). ptrace_scope is 1, so gdb/eu-stack
  need sudo from the user.
- 0.5.15 result: chiaki-ng's "render" thread sits in vkWaitForFences (poll) on its own fence forever after
  "Session has quit"; main thread in a futex (probably joining it). eu-stack under sudo gave no frames
  (AppImage libs). Theory: the queue is blocked behind the layer's generated-frame copy, which waits on
  genAcquire, and the hidden stream window never gets that image back. DumpLayerFences() (once per
  stuck program wait, 3 s in) logs genPending + vkGetFenceStatus(genFence) and the ring fences; if the
  copy is NOT DONE, the fix is to stop the GPU waiting on generated acquires (acquire with a fence and
  submit only when it has signalled).
- 0.5.16 result: generated copy done; the ring fences are pipelined-only (sync mode here), so no answer
  from them. User tests: helper stopped (frames pass through) -> chiaki-ng exits normally; NR on with FG
  off -> still hangs. So the compose path is involved. TrackSubmit/TrackAcquire/TrackPresent (only
  IsStreamApp() or DLSSNR_TRACK=1) keep the last signaller of each semaphore/fence and the last waiter;
  DumpWaitOrigin() logs the stuck wait's fence origin with its wait semaphores' state.
- 0.5.17 result: "fence 0x70caf0009120, from nothing the layer saw"; still hangs with the helper on. Not a
  submit or a successful acquire. chiaki-ng's device has VK_KHR/EXT_swapchain_maintenance1, so a present
  fence (VkSwapchainPresentFenceInfo, 1000275001) is the main suspect; every present path forwards pNext.
  Now tracked too: present fences (TrackPresent), vkResetFences (hooked, TrackReset), failed submits and
  acquires (TrackFailed / failed acquire with a fence), refused submits on unknown queues (logged).
- 0.5.18 result, the cause: "the program waits on fence ..., from present #7 ...: the present fence of
  image 0 of swapchain ...ed30". ed30 was the first stream swapchain; its present #7 was queued to the
  present thread, which waited 100 ms for generated frames that did not come; meanwhile chiaki-ng made
  f980 (retiring ed30), so the thread's present gave VK_ERROR_OUT_OF_DATE_KHR (reported as "the program's
  present gave -1000001004" through asyncResult) and NVIDIA left the VkSwapchainPresentFenceInfo fence
  unsignalled. PresentThreadMain now does vkQueueSubmit(queue, 0, nullptr, fence) when its present fails,
  the job had a fence, and vkGetFenceStatus says NOT_READY. (Closed: the user confirmed chiaki-ng now works and closes normally; the earlier "FG off still hangs" report)
  -- the game-thread paths pass the present on at once, so a hang there would be a different case.
- 0.5.19 confirmed by the user: chiaki-ng closes normally after a stream with FG on; the log shows "its
  present fence is signalled by the layer instead: 0". The hang was on closing the app (it waits for the
  first stream swapchain's present fences then), not on leaving the stream; the changelog says so now.
- All chiaki-ng issues of this round marked fixed (user-confirmed 2026-12-16): freeze at the first frame,
  freeze + layer off a few seconds in, hang on closing the app.

## Stage 3: DX12 frame path, increment 1 (2026-12-16, written, cross-checked only)

User's hook priority: Windows DX12 > DX11 > Vulkan (only if the game has it); Linux Vulkan > DX12 > DX11.
Translators on Windows (vkd3d-proton/DXVK) crashed Dune, so DX games keep native D3D. Design chosen: a thin
D3D proxy, all frame work in the helper (one Vulkan copy of the composition, no Vulkan in the game process).

- `common/dx_bridge.h`: mailbox `Local\dlssnr-dx-bridge` (4 KB file mapping, magic DXBR v1) and the
  auto-reset event `Local\dlssnr-dx-frame`. Separate from the main shm, so no protocol bump. Fence values
  per frame: proxy signals 2k+1 (frame in the texture), helper signals 2k+2 (result in it).
- Proxy (`Bridge12`): per swapchain a committed DEFAULT texture with D3D12_HEAP_FLAG_SHARED (the back
  buffer's size, typed UNORM format: R8G8B8A8, B8G8R8A8, R10G10B10A2, R16G16B16A16F; SRGB folded to UNORM,
  CopyResource allows it) and a D3D12_FENCE_FLAG_SHARED fence, both with CreateSharedHandle names
  `Local\dlssnr-dx-<pid>-<gen>-texture/fence`. gen = box gen + 1; waits up to 2 s for genAccepted/genFailed.
  Per Present: list in (bb PRESENT->COPY_SOURCE, tex COMMON->COPY_DEST, CopyResource), Signal(2k+1),
  SetEvent; then a CPU wait (bridge_wait_ms, default 100) for 2k+2 -- never a GPU Wait, so a dead helper
  costs a late frame, not a GPU hang. On time: list out (tex -> bb). Late: pendingOut, and frames go out
  untouched until the helper catches up. Own allocator ring + local fence. Bridge off when the helper's
  heartbeat is still for 1 s. Green square only on frames not bridged. dx_status.txt adds bridge,
  bridge_frames, bridge_late.
- Helper (`helper/dx_bridge.cpp`, thread from main after ShmOpen): own vulkan-1.dll instance (1.2) and
  device on the adapter LUID the proxy wrote (VkPhysicalDeviceIDProperties), with external_memory_win32,
  external_semaphore_win32, timelineSemaphore. Imports by name: image with D3D12_RESOURCE_BIT + dedicated
  allocation; timeline semaphore with D3D12_FENCE_BIT. Per frame: acquire from VK_QUEUE_FAMILY_EXTERNAL in
  GENERAL, copy to a scratch image, blit it at 1/4 size to (16,16), release to EXTERNAL in GENERAL; submit
  waits the semaphore at 2k+1 and signals 2k+2. Logs frames per 5 s.
- Not compiled to a binary here (syntax only; the helper keeps its old stl_iterator clang noise).
  Untested: names in the Local namespace for NVIDIA's Vulkan import, GENERAL as the cross-API layout, the
  queue-family ownership transfer. If the picture-in-picture shows, increment 2 replaces it with the
  composition and the model.

## Windows updates through release zips (2026-12-16, written, not run yet)

- `.github/workflows/windows-release.yml`: on a pushed tag `x.y.z-n` (or Run workflow with a tag), Ubuntu
  24.04 cross-builds the WINDOWS_PORT.md way (mingw-w64 posix, `*-win32` gcc dir hidden, clang 20 from
  apt.llvm.org linked as plain `clang`/`clang++`/`llvm-*`, MSYS2 GTK sysroot in /opt/msys2), packs
  `dlssnr-windows-<tag>/` (layer, manifests, helper, dxgi.dll, the four .ps1, gui\, CHANGELOG, README,
  build.ini) and uploads it to the tag's release, creating the release from the CHANGELOG section if needed.
  The old upstream workflows stay deleted locally (never staged); they are workflow_dispatch only anyway.
- `windows/update.ps1` (PowerShell 5.1, ASCII only): GitHub REST `releases?per_page=30`, newest non-draft
  release with a `dlssnr-windows-*.zip` asset vs `installed.ini` tag; writes the same `vklayer_*` keys as
  dlssnr-update to `%LOCALAPPDATA%\dlssnr\cache\update.ini`, notes of every newer release to
  `update-notes.md`. Download with curl.exe (`-H @file`, so the token is not on the command line; curl drops
  Authorization on the redirect to GitHub's storage), SHA-256 from the asset's `digest`. Closes our window
  (CloseMainWindow, 10 s, then kill) and helper (by path under %LOCALAPPDATA%\dlssnr), runs install.ps1,
  restarts what was running (also when the install failed). Scheduled task "DLSS5-NR-VKLayer update check"
  via `conhost --headless`. Token: `update.ps1 token`, DPAPI `github-token.dat`, or DLSSNR_GITHUB_TOKEN.
- Window: `update::Tool()` = `%LOCALAPPDATA%\dlssnr\layer\update.ps1`; `Run()` on Windows is CreateProcessW of
  powershell (hidden, or its own console for `terminal`/`token`); cache dir `%LOCALAPPDATA%\dlssnr\cache`;
  the mark is always built and CheckIfDue runs; Updates section no longer LINUX ONLY, the "Offer" row is;
  new GitHub token row. Only the Linux side of the window was compiled here.
- Bootstrapping: the first zip is the next release's; install it by hand once (unzip, run install.ps1),
  then updates come through the window.

## OSD HOOK line (2026-12-17)

`InstanceChain::api` set in vkCreateInstance next to `translator`: engine "vkd3d*" -> DX12, "DXVK*" ->
`DxvkApi()` (d3d11.dll > d3d10core/d3d10_1 > d3d9 in /proc/self/maps or GetModuleHandleA; DX11 when none
found), else VULKAN. OsdLines adds {"HOOK", dc->instance->api} before MODE. Native DX12 games on Windows
(the dxgi.dll proxy) have no layer OSD yet, so they never reach this line.

## Frame warp, experimental (2026-12-17, written, not built or run yet)

Reflex 2 Frame Warp needs NVIDIA's `nvngx_latewarp.dll` (D3D12 only, not redistributable) plus the game's
camera and depth, as the open-source references show (skuza-oss/vodka, GPL-3.0; chasmlol's ReShade add-on,
MIT). The layer has none of that, so this is VR timewarp's simple form; no code was taken from either.

- `warp/mouse.{h,cpp}`: a detached reader thread on its own X connection, XI_RawMotion on the root window
  (raw_values axes 0/1), else evdev mice (REL_X/REL_Y, rescanned every 5 s). Running totals with a 1 s
  history stamped with steady_clock ms; `Between(t0, t1)`. Pins the layer (RTLD_NODELETE) while it runs.
  `mouse_win.cpp` is a stub: Raw Input registration is per process and would take the game's mouse.
- `warp/framewarp.{h,cpp}`: copies only. Frame -> scratch image (same format), back with an offset; the
  uncovered columns/rows each copy the edge column/row (one region per pixel line, at most 1/16 of the size
  each way). PRESENT_SRC before and after.
- `layer.cpp`: CountPresent stamps warpCurMs/warpPrevMs (and runs the cursor check). A frame's picture is
  taken as of its present minus `DLSSNR_WARP_LEAD` (default 1) frame intervals; the shift is
  -(mouse counts since then) x gain x width/1920 (`DLSSNR_WARP_INVERT_Y=1` flips y). Generated frame `slot`
  of `parts` sits at (slot+1)/parts between the two real presents (`warpGen*`, carried in PresentJob for
  the present thread). The real frame is warped in DrawToggleLabel's overlay submit, before the labels and
  OSD; on the in-sync path that submit now runs just before the real present (after the generated frames
  and the hold), so a warp never goes back behind a generated frame's. Cursor check: QueryPointer on the
  game's window every 150 ms; pointer moved >= 40% of >= 20 raw counts -> paused 400 ms
  (`DLSSNR_WARP_CURSOR=0` off). Key `DLSSNR_WARP_KEY` / warpKey, label via the Passes badge text.
- SHM v35 appends warpOn, warpKey, warpGainBits (default 1.0), layerWarpState, layerWarpPxBits.
- Window: Rendering -> EXPERIMENTAL section (bold Frame Warp switch, gain, status), key row 9.
- Checked here: g++ -fsyntax-only on layer.cpp, warp/*.cpp, gui_gtk/main.cpp, tools/shmctl.cpp. The Windows
  layer could not be checked (no MinGW in this shell); the release workflow builds it.

Fix (same day, after the user's first test, FG off, NR on): the pointer-movement cursor check fired in
mouse look -- games reading raw input with a hidden, merely clipped pointer let it roam the window under
Wine. Replaced: the reader thread asks XFixesGetCursorImage ten times a second (poll timeout 100 ms; pixels
scanned only for a new cursor_serial) and stores shown/hidden; the warp pauses while the cursor has any
non-transparent pixel. libXfixes is dlopened and its struct declared locally (no header needed). The
SwapchainState pointer fields and WarpCursorCheck are gone.

Keep HUD still (after the user's Atomic Heart screenshots, 108 px shift at 39 fps with the HUD moving in
every corner): SHM v36 appends warpHudTopLeft/TopRight/BottomLeft/BottomRight and warpHudWidthPct/HeightPct
(defaults TR, BL, BR, 14 x 16). FrameWarpVk::Record takes up to 8 Keep rects and copies them from the
unmoved scratch image in a second vkCmdCopyImage after a TRANSFER write->write barrier (regions of one copy
may not overlap). RecordWarp builds the rects from the header. Window: four switches and two sizes in
EXPERIMENTAL.

NR-off swapchain setup (2026-12-17, user: FG switched on with NR off, OSD gone and would not come back):
the game's new swapchain (asked for the spare image, VK_SUBOPTIMAL_KHR) was never ClaimPrimary'd nor given
CreateResources, because only the NR-on branch of PresentInner did that; DrawToggleLabel skips a swapchain
that is not ready or not primary, so OSD, labels and warp were off on it. The NR-off branch now claims and
sets up the swapchain the same way (CreateResources: pool, command buffers, fences, Composition object)
before CountPresent. The same gap explains a game started with NR off having no OSD/badges until the first
NR toggle (the ENV_MOD session-key fix covered only the saved-profile half of that).

Warp cost (user: NR off, drops to 20 fps only with warp on): the strip fill was one VkImageCopy region per
uncovered column/row (up to ~215 + 90 at 3440x1440). Now: the frame goes to GENERAL after the copy out;
the shifted copy plus one seed column and one seed row from the scratch image, then doubling copies inside
the frame (image -> image, GENERAL, TRANSFER barrier between steps), log2(max shift) steps. HUD corners
after one more barrier. GPU timestamps (8-slot pool, TRANSFER after the first barrier to BOTTOM_OF_PIPE,
read without waiting) feed FrameWarpVk::GpuMs for the OSD and a 10 s log line with shift avg/max, GPU
avg/max, record CPU time and the mouse reader's events per second. Not measured yet whether the copies were
the whole cause.

Frame warp frozen (2026-12-17, user's call after 0.7.3): still costly and rough next to VODKA, which hands
the frame to NVIDIA's latewarp runtime with the game's camera and depth. Layer: WarpUnfrozen() (env
DLSSNR_WARP_TEST=1) gates WarpOn, the warp key and the OSD WARP line. GUI: FrozenRow greys every warp row
and the key row with a FROZEN tag; ReloadOne shows the warpOn switch off. The shm fields and settings
stay, so profiles keep their values and unfreezing needs no protocol change.

Latewarp stage 1 (2026-12-17): NgxSnippet already serves any snippet; latewarp is feature 15 (from the MIT
reflex2-framewarp-reshade add-on, which uses D3D12). ViaCore(s) (features 11 and 15) now picks the driver's
_nvngx.dll, the ProjectID core init, PopulateParameters and the core-first create tries that frame
generation uses. ApplyLatewarpContract writes Latewarp.Output.Width/Height at init and create. Helper:
LatewarpProbe runs once after CreateContext when DLSSNR_LATEWARP_PROBE=1, 1920x1080, logs a RESULT line,
releases the feature and keeps the module loaded. Core log lines still say [mfg]. Not compiled locally (no
MinGW). Stage 2 (evaluate with flat depth and mouse-rotated matrices) only if the probe says it works.

Latewarp stage 2 (2026-12-17, after the probe said WORKS on Vulkan): shm v37 appends latewarpWant,
mouseX16/Y16 (layer mouse thread, MouseInput::Publish, totals x16 wrapping), frameMouseX16/Y16 +
frameMouseValid (LatewarpStamp after CountPresent on the NR path: TotalsAt(present - lead x interval)),
mouseCursorShown, latewarpState/YawBits/MsBits. Helper: LatewarpStep after the format blit and before FG,
on *last: yaw/pitch = atan(counts x gain / focal), focal = 960/tan(fov/2); P = LH D3D perspective (row
vectors, row-major), drawn view = identity, target view = turned axes as columns, block = inv(P) inv(Vt) P
and its inverse (checked numerically: +2 deg yaw at 3440 wide maps the target centre 60 px right in the
drawn frame). Flat R32 depth cleared to 1.0, DepthInverted 0; R8 no-warp mask from warpHud* (host buffer,
rebuilt on change). Output image same format, copied back. Skips: no stamp, cursor, no turn, > 0.6 rad;
three refused evaluates turn it off. Not with FG. Not compiled locally (no MinGW).
Latewarp HUD mask off by default (user saw the kept corners as still patches in the test): DLSSNR_LATEWARP_HUD
now defaults to 0. The window shows the frozen HUD-corner switches off too (ReloadOne); stored values stay.

Pace log (user: NR and FG off, 44 fps with 130 ms spikes while the helper runs, 80+ with it stopped, i.e.
the layer asleep). Nothing in the logs: the helper idles with NR off. CountPresent now logs every 10 s fps,
worst gap, NR/OSD state, and DrawToggleLabel's time from the label-ring fence wait to vkQueueSubmit (RecordOsd
included) avg/max, and the fence wait alone. Next: compare OSD shown vs hidden with NR off.

Frame Warp unfrozen as NVIDIA latewarp (2026-12-17, user: "a way better" at gain 0.25 with the HUD
corners): shm v38 adds warpFovDeg (default 90); warpGainBits default 0.25 and saved as
set_frame_warp_turn_gain (old set_frame_warp_gain values meant the copy shift). latewarpWant: 0 no DLL,
1 available, 2 forced (DLSSNR_LATEWARP=1); the helper sets it at start from NgxBinaryPresent. Helper warps
when warpOn or forced (LatewarpWanted(hdr)); states 5 no DLL, 6 FG on. HUD mask on by default again (the
user preferred it at the lower gain). Layer: the warp key works again (WarpUnfrozen only gates the old
FrameWarpVk shift now, OSD line SHIFT), LatewarpStamp runs while want 2 or (want 1 and warpOn), OSD WARP
line from latewarpState with NEEDS NR ON. GUI: FrozenRow removed, rows LinuxOnlyRow, new texts, Field of
view row, status from latewarpState.


## Package installs stand aside from the updater (2026-12-23)

Asked for by the FrostLion OS work (a [frostlion] pacman repo is planned). `tools/dlssnr-update`:
`managed_layer` finds a system manifest under /usr/share whose library_path is under /usr/lib (not
/usr/local) and asks `pacman -Qqo` whether a package owns both; a manifest in ~/.local wins. Then
`check_managed` compares the package version (`pacman -Q`) with the newest release tag from
`git ls-remote` (update.ini `release_url`, default this repo) and writes `vklayer_state=system` and
`vklayer_package`. `apply` installs nothing for it; the headline (script and window) reads
"x.y.z available: it comes with the system update. Run pala -Syu", and the window shows no Update now
button unless something is installable. User-facing text says pala, never pacman.
`local_install.sh` gained `--prefix` and `DESTDIR`; with a prefix it skips the per-user steps
(installed.ini, timer, desktop caches). Tested in a scratch tree with a fake pacman: current, newer
release, apply, user install present, unreachable URL; and both install modes with dummy build files.
README has an install and update section for this repository.

README screenshots (2026-12-24): `docs/screenshots/`. The `window-*.png` pages are the real 0.8.1 window rendered
off-screen with default settings and a neutral home folder; the `game-*.webp` ones are from the user's own play.

## Animated banner and title bar (2026-12-27, art by Snippy)

`gui_gtk/main.cpp`: `DrawCores` (cairo, in a drawing area laid over the logo, no pointer input) and
`AdvanceCores`, a tick callback capped at about 30 redraws per second that advances only while the window is
active, at least 640 px wide and `gtk-enable-animations` is on. The title bar is the `frost-dlss` CSS animation,
paused in `:backdrop`. Checked off-screen in dark and light style: compiles, no CSS parser warnings.
Known: the tick callback itself still runs every display frame while the window is visible, also when paused.
