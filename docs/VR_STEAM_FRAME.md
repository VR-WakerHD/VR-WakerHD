# VR on Steam Frame: two targets

Steam Frame runs the game two ways, as two build targets with the same game, renderer and VR code:

- **Steam Frame - Lepton** (Android VR, arm64): the Android VR app in Lepton, Valve's Android container.
- **Steam Frame - Native** (Linux arm64, SteamOS arm64): the Linux build, run directly on SteamOS.

A log says which build it is and what it runs on (`[vr] target: ...`, `runtime/src/vr/vr_platform.h`).

**Status (2026-10-30):** neither target has been built or run since this split. The Lepton APK of an earlier build
was tried once: its launcher opened and was ended by AndroidX's profile installer (fixed, below). Everything under
"Verified" comes from that log and from Valve's and FramePort's published notes, not from tests of these builds.

## Verified requirements

**Lepton** (from the 2026-10-30 log, Valve's Steamworks pages, FramePort's runtime notes):
- Lepton v3.0.5 is a Waydroid fork running LineageOS 11 (`lepton_arm64_only:11/RQ3A`): Android 11, API 30,
  arm64 only. Valve asks custom engines to target Android 10 or Linux arm64. It reports a newer Android version to
  apps (the profile installer took its Android 13 path) yet lacks Android 12/13 methods.
- OpenXR: SteamVR's Android runtime (`/data/steamvr/runtime`), found by the Khronos Android loader the APK bundles;
  OpenXR 1.0. Offers `XR_KHR_android_create_instance`, `XR_KHR_vulkan_enable2`; drops
  `XR_KHR_composition_layer_cylinder` (the game's curved menus are optional: flat quads instead). Controllers bind
  as Touch by default; `XR_VALVE_frame_controller_interaction` gives the Frame controllers' own profile.
- Vulkan: Mesa Turnip on the Snapdragon 8 Gen 3 (Adreno 750). Eye swapchain formats `R8G8B8A8_SRGB` (43) and
  `B8G8R8A8_SRGB` (50) only; the game asks for 43. Display 72 to 144 Hz.
- Lifecycle: Lepton starts the APK's `MAIN` + `LAUNCHER` activity in a container, watches the app's process and
  ends the container when it exits; it clears the app's data after an early exit. Steam's Exit signals the process
  tree. No on-screen keyboard.

**SteamOS arm64** (Valve's Steamworks pages, FramePort's notes):
- SteamOS is Arch-based on the Snapdragon 8 Gen 3; its glibc is newer than the build's 2.35 baseline.
- OpenXR: SteamVR is the host runtime for Linux processes (`steamxr_linuxarm64.json`). **SteamVR on Linux takes
  OpenXR 1.0 only** (1.1 returns `XR_ERROR_API_VERSION_UNSUPPORTED`): the game asks for 1.0.
- Steam Linux Runtime: SLR 3.0 "sniper" arm64 and `steamrt4-arm64` exist. **Sniper's glibc is 2.31, older than the
  build's 2.35**: run the Native build directly (a non-Steam shortcut without a compatibility tool) or under
  steamrt4, not under sniper. The SLR container drops `XR_API_LAYER_PATH`.
- Deployment: the SteamOS Devkit Client deploys Linux binaries; a non-Steam shortcut works too.

## Architecture

```text
game code, GX2 -> Vulkan renderer, VR (runtime/src/vr: OpenXR session, tracking, game hooks)   shared
        |
platform layer (existing): SDL3 host, Vulkan device, OpenXR loader lookup                       shared, #ifdef'd
        |
        +-- Steam Frame - Lepton: Android activities (src/vr: VrLauncherActivity, WwhdActivity), the Khronos
        |   Android loader, XR_KHR_android_create_instance, API 30, Android 12/13 functions looked up
        |   (platform/android_late_api.h)
        +-- Steam Frame - Native: Linux SDL3 host, the OpenXR loader next to the game, glibc 2.35
```

No game, renderer or VR code is duplicated; the targets differ in build configuration, packaging and the few
platform files above. `vr_platform.h` only names the target for the log; no behaviour depends on it.

## Dependency matrix

| Component | Lepton (Android arm64) | Native (Linux arm64) |
|---|---|---|
| C++ runtime | NDK libc++ (`c++_shared`, in the APK) | zig's libc++ (static), glibc 2.35 |
| OpenXR loader | Khronos `openxr_loader_for_android` 1.1.63 (Gradle) | built from OpenXR-SDK release-1.1.63, next to the game |
| OpenXR runtime | SteamVR (Android), 1.0 | SteamVR (Linux), 1.0 |
| Graphics | Vulkan 1.3 (Turnip), `XR_KHR_vulkan_enable2`, multiview | the same |
| Windowing / input | SDL3 (Android), OpenXR actions | SDL3 (X11/Wayland), OpenXR actions |
| Audio | SDL3 (AAudio/OpenSL) | SDL3 (PipeWire/Pulse/ALSA) |
| Filesystem | app storage, All files access (`MANAGE_EXTERNAL_STORAGE`) | next to the game / XDG folders (installer) |
| Threading | pthreads | pthreads |
| Third-party | SDL3, glslang, zlib, LZ4, zstd (pinned, built per ABI) | the same, plus the loader |
| Packaging | APK, flavor `steamframeLepton` | release zip / AppImage `linux-aarch64-steamframe-native` |

The one piece of inline assembly (`gx2/thread_identity.h`, the thread pointer) has its arm64 Linux/Android path;
no x86 intrinsics are used in the runtime.

## Builds

**Steam Frame - Lepton** (NDK 30.0.16248370, Android SDK, JDK 17 or 21 for Gradle):

```bash
TARGET=steamframe-lepton android/build_native.sh   # API 30, build folder game-steamframe-lepton, app/libs-steamframe-lepton
cd android && ./gradlew -PwwhdVr assembleSteamframeLeptonRelease
```

- CMake `WWHD_STEAM_FRAME_LEPTON` (arm64-v8a Android with `WWHD_ANDROID_VR`, API 30 or lower; not together with
  `WWHD_STEAM_FRAME_NATIVE`); preset `steam-frame-lepton` (env `ANDROID_NDK`).
- Gradle flavor `steamframeLepton` (`android/app/build.gradle`, only with `-PwwhdVr`): the `vr` flavor's sources and
  manifest, `minSdk 30` (the `vr` flavor, for Quest and Android XR, stays at 33), its native libraries from
  `app/libs-steamframe-lepton`.
- Android 12/13 functions are looked up at run time (`platform/android_late_api.h`): `backtrace` (crash reports),
  `APerformanceHint_*`, `AThermal_getThermalHeadroom`. Linked directly, they kept `libmain.so` from loading on
  Android 11; on Lepton the crash report then has no host frames and the performance hint and heat guard are off.
- Install: Lepton Development, `adb connect`, `adb install` (Valve's "adb_lepton" page).

**Steam Frame - Native** (an arm64 Linux machine, or the release's arm64 runner):

```bash
cmake --preset steam-frame-native && cmake --build --preset steam-frame-native
```

- CMake `WWHD_STEAM_FRAME_NATIVE` (Linux arm64 with `WWHD_VR` only): builds the OpenXR loader from the pinned SDK
  and copies `libopenxr_loader.so.1` next to the game, which opens it before the system's.
- Release: `.github/workflows/release.yml`, Linux job `target: steamframe-native` (the `linux-aarch64` runner and
  zig toolchain, `aarch64-linux-gnu.2.35`), packaged by `tools/release/package.py --target steamframe-native`:
  `WindWakerHD-<version>-linux-aarch64-steamframe-native` (zip, AppImage). The installer treats it as
  `linux-aarch64` and installs `libopenxr_loader.so.1` and `wwhd-vr-launcher` next to the game with SDL3; the job
  checks that both are installed and the launcher's libraries are found.

**The other targets** are unchanged: presets `windows-vr` (docs/VR_BUILD_WINDOWS.md) and `linux-vr`
(docs/VR_BUILD_LINUX.md); Quest and Android XR stay `android/build_native.sh VR=1` + `assembleVrRelease`.

## Defaults and launch advice (2026-11-03)

Defaults of the Steam Frame builds (Native and Lepton; a saved `settings.ini` value still wins), from
diagnosis/STEAM_FRAME_VR_OPTIMIZATION_AUDIT.md:
- **Frame synthesis off** (`vr.frameSynthesis=off`) until it is tested on the Frame: a player's run with it on smeared
  and tore; QuakeVR's Frame port ships it off after artifacts. `on` or `auto` in F1 > VR or the launcher still try it.
- **Dynamic resolution profiles top out at the fixed 0.75x** (docs/VR_DYNAMIC_RESOLUTION.md); Custom can go higher.
- **SGSR1 sharpness 1.5** (2 may halo the game's dark outlines).

Launch advice:
- **Leave Steam's per-game "Foveated Rendering" switch off** (Properties > Performance). It enables Valve's
  `VK_LAYER_VALVE_fdm_injection`, which foveates only images the XR runtime creates (the eye swapchains). The game
  draws its scene into its own images and only upscales into the swapchain, so it would lower the sharpness of the
  view's edges and save almost nothing.
- **SteamOS adds `VK_LAYER_VALVE_rpo` and `VK_LAYER_VALVE_fdm_injection` to every game** through `VK_INSTANCE_LAYERS`
  (`steam-launch-wrapper`). The RPO layer crashed another game on the Frame with GPU faults
  ([SteamOS#2973](https://github.com/ValveSoftware/SteamOS/issues/2973)). If the game crashes or the kernel log shows
  Adreno faults, try the launch option `VK_LOADER_LAYERS_DISABLE=*rpo* %command%`.
- The log says which of them were set: `[vr] Vulkan layers from the environment: ...` (only when one is).

## CPU speed-ups from PC VR and the Quest (2026-11-04)

Steam Frame - Native builds as Linux on ARM, so it already had the PC defaults (multiview, the atlas thread, both
scene drawing threads, the record worker, the DrawDone skip) and the mobile GPU paths (`__aarch64__`: the multiview
no-mix guard, the wait before one eye's clear). Two were missing and are on now:
- **Uniform snapshot reuse** (`WWHD_VK_REUSE_UNIFORM_SNAPSHOTS`, draw.cpp): on for all desktop Linux, ARM included,
  as on Windows and x86-64 Linux. `=0` turns it off.
- **The busy threads on the fastest cores** (`platform/fast_cores.h`, shared with Android): the render thread, the
  game thread and the record worker (`perf_hint::add_current_thread`, which on Linux ARM now pins as on Android) and
  the scene's two drawing threads (`core_groups` Role::Scene) go on the cores with the highest maximum clock in
  sysfs; the other threads stay where the scheduler puts them. The log has `[perf] thread N on the K fastest cores`.
  `WWHD_FAST_CORES=0` or `WWHD_VK_PLACE_THREADS=0` leaves them unplaced. (Android's performance-hint session and heat
  guard are Android APIs and stay Android-only.)
Built for Windows only here (no ARM Linux toolchain on this PC); not run on a Frame.

## Diagnostics

At VR start: `[vr] target: <build target>, <arch>; running on <Steam Frame device>`, `[vr] OpenXR loader: ...`
(next to the game, the system's or the APK's), `[vr] OpenXR runtime: ...`, `[vr] OpenXR extensions offered / enabled`,
`[vr] headset: ...`, the swapchains, tracking space, refresh rates and controller profiles as before. The Vulkan
device and driver are logged by the renderer (`[vulkan] device: ...`).

## Not checked

Nothing here is built or run yet. To check, in order:

- Lepton: `build_native.sh TARGET=steamframe-lepton` and the Gradle flavor build (lint at `minSdk 30`: the shared Java
  has Android 12+ calls behind version checks, which Lepton's reported version may pass: SDL's haptics use
  `VibratorManager`); the launcher past 6 s; Play reaching the OpenXR session; whether Lepton keeps the container when
  the launcher's activity finishes (the launcher no longer exits the process unless it is `:launcher`; a launcher in
  the main process then keeps SDL's state, so opening it again in that process is untested); controllers, audio,
  storage (Lepton clears app data after an early exit).
- Native: the release job on the arm64 runner (the loader built with zig), the game and launcher on SteamOS arm64,
  SteamVR found by the shipped loader, the Frame controllers, Vulkan on Turnip, audio, performance.
- Performance on either target: no measurements yet.

## Sources

- Valve, Steamworks: [Steam Frame](https://partner.steamgames.com/doc/steamhardware/steamframe),
  [Custom engines](https://partner.steamgames.com/doc/steamhardware/steamframe/engines/custom)
- [FramePort: Steam Frame runtime reference](https://frameport.app/docs/frame-runtime/)
- [gHacks: Valve open-sources Lepton](https://www.ghacks.net/2026/09/20/valve-open-sources-lepton-its-android-compatibility-layer-for-the-steam-frame/)
- the Lepton log of 2026-10-30 (docs/VR_ANDROID.md, "Steam Frame - Lepton")

## Steam Frame - Native defaults from the Quest work (2026-11-11, settings format 23)

The user's choice, before a Frame log: the Quest 3's GPU savings that fit the Frame (docs/VR_PERFORMANCE.md,
docs/VR_FRAME_RATE.md, docs/VR_UPSCALING.md, docs/VR_FOVEATION.md).

- **90 Hz with Capped 30 FPS** (each frame exactly three refreshes) by default (`vr.frameRate` steady30); format 23
  moves a saved 90 Hz with Auto Mode to it once.
- **CAS** (contrast adaptive sharpening, once a game frame) is Auto's pick on every standalone headset, the Frame
  included, in place of SGSR1. SGSR1 stays a choice.
- **Draw distance 0.7** (`vr.drawDistance`), as a Quest.
- Already on the Frame: foveated rendering Medium (shading rate maps; Turnip, the log says whether it is offered), held
  clears, render targets without the mutable-format flag (bandwidth compression), anisotropic filtering 2x.
- Not the Frame's: the GPU level trade and Meta's dynamic resolution query (Meta's runtime), lens flare off and ambient
  occlusion off (Quest only for now).

## Audit against other Steam Frame ports and Mesa (2026-11-11)

Sources: Valve's Steam Frame partner pages (engines/unreal, engines/custom, input, vrpreferences, debugging,
compat/perf_criteria), Mesa's Turnip source (tu_device.cc, tu_cmd_buffer.cc, docs/features.txt, MR 30905), an on-device
vulkaninfo/OpenXR probe (github.com/simplysanatori/moonlight-xr-steam-frame, docs/probe), AstroQuest-Frame, OpenFrame,
VideoFrameVR, the Godot foveation issues (godotengine/godot #124141, PR #124811).

**Fixed:**
- **The shading rate map is two layers, one per view** (`foveation.cpp`). Turnip programs the rate buffer as layered
  whatever the view's layerCount (`tu7_emit_subpass_shading_rate`: `.layered = true`, `array_pitch` the layer's size), so
  the right eye of a multiview pass read past a one-layer map; Valve's Unreal page: VRS with multiview "will result in a
  black screen". Two identical layers and a 2D-array view are valid everywhere (a multiview pass's attachment may have
  as many layers as views).
- **Capped 30 FPS falls back to the half cap at an actual rate that is not a multiple of 30** (`interp_pacing.h
  vr_mode_resolved`). SteamVR on the Frame gives one refresh rate a session (its per-app setting, 72 Hz by default); an
  app cannot ask for 90 through XR_FB_display_refresh_rate. At 72 Hz the default is then 36 fps (two refreshes each) and
  the log says why.

**Checked, fine:** Turnip's shading rate texel is exactly 8x8 (min = max), max fragment 4x4, R8_UINT only: our texel
choice clamps 16 into the device's range (8 here). The runtime is SteamVR/OpenXR 2.18 (not Monado); it offers
XR_FB_display_refresh_rate, XR_META_recommended_layer_resolution, XR_EXT_frame_synthesis and the XR_FB/META foveation
set, not XR_EXT_performance_settings (our CPU/GPU level hints are then skipped, logged) nor
XR_KHR_composition_layer_cylinder. Controllers: `/interaction_profiles/valve/frame_controller_valve` (ours).

**Open, for a Frame log:**
- `VK_LAYER_VALVE_fdm_injection` (an implicit layer on the device, undocumented) may add a fragment density map, which
  must not meet our shading rate map in one pass. A/B with `VK_LOADER_LAYERS_DISABLE=*fdm_injection*` and with SteamVR's
  per-app Foveated Rendering off.
- The refresh rate: set per app in SteamVR (`steam.app.<id>.preferredRefreshRate`, or `vrpreferences.json`
  `steam_frame.preferMinRefreshRate` in a Steam package) to 90 for Capped 30 FPS's even three refreshes.
- Shading rate maps' cost on Turnip (whether it keeps tiled rendering): compare `WWHD_VK_FOVEATION_LEVEL=0` and 2.
- The map is centred on each eye picture, not on its lens (off-axis fields of view); same on a Quest.
- Dynamic resolution (off by default) caps the eyes at 0.75 of the Headset resolution and leaves foveation off below it.
- Steam Frame - Lepton (Android) gets the Quest's defaults only where `quest_headset()` covers it.

## More Quest changes on Steam Frame - Native (2026-11-14, settings format 29)

The user's choice, from a comparison of the Quest work since 2026-11-08 with Native (most of the Quest's crash and
black-square fixes already applied there):
- **Foveation Low** (Medium before), as a Quest since format 27: a Quest 3S player saw Medium's picture pixelated.
  A saved Medium takes Low; another level chosen stays.
- **Edge smoothing (FXAA) in the CAS pass** on (`vr.casFxaa`), as a Quest: CAS is Native's Auto upscaler. A saved off
  (the old default) takes on; it can be turned off again in F1 > VR or the launcher.
- **Anisotropic filtering 8x** (2x before), as a Quest since 2026-11-12 (`settings.cpp aniso_max_ratio`;
  `WWHD_ANISO_MAX=n` still sets it).
- **The desktop window not drawn while a VR session runs** (`vrvk::skip_window_tv`, Android-only before): it is not
  seen in the headset, and on the Quest its picture had more pixels than both eyes. The eyes are recorded in `swap()`,
  the path a PC takes when its window has no image ready. `WWHD_VR_DESKTOP_WINDOW=1` keeps presenting it.

Built for Windows only here (no ARM Linux toolchain on this PC; the window change and the defaults are compiled only
into the Native build); not run on a Frame.

## Characters smeared with multiview draws, the first real Frame report (2026-12-01)

A tester on a Steam Frame (v0.7.0; Turnip, Adreno 750, Mesa 27.0.0-devel; SteamVR/OpenXR 2.19.5): in VR, skinned
characters (Link, the NPCs) smeared sideways into bands, with black triangles and blocky shadow patches; buildings, the
pier and the sea fine; first and third person. Bisected on the headset: only the multiview draws matter
(`WWHD_VK_MULTIVIEW_DRAWS=0` draws them right, with Steam's layers, foveation and uniform-snapshot reuse on or off). Not
in the desktop side-by-side proxy on the same device, nor in flat play. Their log of the working run: 19 to 28 fps at up
to 6,400 draws a frame, the GPU busy 16 to 43% of the time, the render thread 30 to 40 ms a pass: the render thread is
the limit, which the multiview draws are for.

**Suspected, not shown:** a multiview shader picks each view's uniform block from a two-element array by
`gl_ViewIndex` (docs/VR_MULTIVIEW.md). A skinned character's vertex shader also reads its bone matrices at a computed
index in that block; static geometry reads fixed places. If the driver gives some of a draw's invocations the other
view's block, those vertices land where the other eye would put them, which in VR (each eye's own off-centre field of
view) is sideways: triangles stretched into horizontal bands. In the desktop proxy the eyes' blocks nearly match, so a
mix would hardly show.

**The fix, on by default on Turnip (2026-12-02):** a draw whose shader reads a per-view uniform array at a computed
index (`multiview_glsl.h` `reads_at_computed_index`: the skinned characters' bone palette; anything but a whole-number
index) is drawn per eye, the way the tester's bisect showed draws right; every other draw stays one for both eyes, so
the render thread keeps most of the saving. Decided once per pipeline's two-eye version, no cost a draw. The fallback
log (every 600 frames) counts them as "per eye (a per-view uniform array read at a computed index, on this driver)",
and the log says at start `[vulkan] multiview: draws reading a per-view uniform array at a computed index (skinned
characters): drawn per eye`. `WWHD_VK_MULTIVIEW_COMPUTED=per-eye` does the same on any driver (to check it on a PC),
`=multiview` turns it off. If the black triangles or shadow patches remain, they come from other draws: the fallback
log and `WWHD_VK_MULTIVIEW_DRAWS=0` tell them apart. Online: no Turnip report of this was found (Mesa's GitLab refuses
automated reads); an Intel report had the same mechanism, a uniform array indexed by gl_ViewIndex giving some objects
the other view's matrix, fixed there by not indexing by the view.

**Two ways to keep those draws multiview, to try later** (`WWHD_VK_MULTIVIEW_VIEW_INDEX`, multiview_glsl.h `ViewIndex`; the default unchanged):
- `nonuniform`: `[nonuniformEXT(gl_ViewIndex)]`, with the device's non-uniform indexing of uniform buffer and sampled
  image arrays enabled at device creation (the log says if the device can't, and it stays `array`);
- `select`: no uniform block array indexed by the view; each read chooses view 0's or view 1's element
  (`gl_ViewIndex == 0 ? ... : ...`). Eye textures keep `[gl_ViewIndex]` (a sampler can't be chosen that way).

The log names the way at start: `[vulkan] multiview: a view's half picked by ...`. Either one leaves the computed-index
draws multiview (so its effect shows); each is a test for the tester, not a default. multiview_glsl_test compiles a
skinning-style shader in all three ways with glslang and checks which shaders count as computed-index. **None of this
has run on a Frame.**

Also from the report: at SteamVR's default 72 Hz, "Capped 30 FPS" falls back to 36 fps with frames between; setting the
game's refresh rate to 90 Hz in SteamVR (`steam.app.<appid>.preferredRefreshRate`) gives the even 30 the defaults are
tuned for.

## Doubled hands and timing hitches, GitHub issue #5 (2026-12-20)

A Steam Frame player on 1.0.0 (log v1.0.0 951908b, SteamVR 2.19.7, Turnip, 65 % resolution, 90 Hz, Capped 45):
44-45 fps all session, logic 30 steps/s, GPU 41-56 % busy (9-12.5 ms a frame). Two reports: the landscape jitters when
the head moves, and Link's hands are doubled and smeared about a second after a save loads.

- **Timing hitches (d0a3b11f).** "moved half a refresh later" 12 times in about 3 minutes: the grid is anchored to the
  runtime's frames since b8270a6a, so each move was taken back at the next frame, a hitch. Skipped there now, as on a
  Quest 3 (14238523).
- **Launcher.** `wwhd-vr-launcher` used 40-68 % of a core for the whole session, drawing its window every frame behind
  the game; the game's own thread waited for a core 9-21 % of the time on cores 2-4 (62-78 % busy). The launcher now
  sleeps while a game it started runs. Not shown to cause the frames held a third refresh (1-6 % of frames, also in the
  windows with the game paused): the log has no per-frame data on them.
- **Doubled hands (not proven).** They began with the hands layer (one image both eyes share on the Frame since
  b8270a6a); the draws drawn for both eyes rose from about 20 to 126-189 a frame, and 80 two-eye pipelines were built at
  that moment. The suspected cause is issue #4's Turnip fault (skinned draws drawn for both eyes smear): his draws into
  that image could be drawn for both eyes where the per-eye rule for computed indexes did not catch them. On a driver
  with that rule (`multiviewComputedPerEye`) his hands now get an image an eye; `WWHD_VR_HANDS_TWO_EYE=1` brings the
  shared image back. The `[vr hands paths]` line (every 10 s) counts how each of his draws went and names the shaders of
  those drawn for both eyes: with the shared image a run shows whether the doubled hands came with such draws.
