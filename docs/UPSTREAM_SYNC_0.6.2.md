# Upstream sync: ZeldaWWHDRecomp v0.6.2 + devel into the VR fork (2026-12-10)

Branch `upstream-0.6.2` (private repo). `main` is unchanged until the branch is played and merged.

## Baseline

| | |
|---|---|
| Fork before the sync | `main` 69b1512c (kept as branch `baseline-pre-upstream-0.6.2`) |
| Last upstream state in the fork | v0.5.1 (8f356a67), brought in by hand on 2026-11-07 (squashed commits 59472359..576dca42), plus ~22 later upstream PRs copied one by one (#400 to #627) |
| Upstream merged | main 0ba6a4bc (release v0.6.2) and devel 26c995ca |
| Upstream commits new to the fork | 2,320 commits, 470 pull request merges |
| Baseline build (Linux, clang, Release, VR) | builds; 300 warnings |
| Baseline tests (ctest, 782) | 768 passed, 14 failed (`vr`, `gamepad_backdrop`, `gamepad_ui_state` (did not link), `build_coverage`, `mod_textures_startup`, `interp_pacing`, `core_groups`, `renderer_smoke`, `guest_hooks`, `skinned_actor_model`, `serial_pipelines`, `controller_setup`, `gamepad_backdrop_options`, `vulkan_gamepad_backdrop_policy`) |
| Baseline VR-off build | did not compile or link (since 2026-11-13) |

How the history was joined: the hand import of v0.5.1 had no merge link, so git's common ancestor was v0.5.0
(264f53ee) and every v0.5.1 change looked new on both sides. A `-s ours` merge of 8f356a67 first records v0.5.1 as
merged (ac81e9e0), then the real merge of upstream main (aea17964) and devel (2b015c6a). The PRs copied after
v0.5.1 come back in through the merge with their content already present.

## What came in (selection; everything upstream has is in the tree)

- Phones / Quest: the WWHD_VK_SMOOTH package (on by default): command and descriptor pool resets on a thread
  (pool_reset), multi-threaded recording groundwork (record_mt: pool resets on the record thread, pass-cut
  publishing, recycled buffers, descriptor tokens, pipeline futures), frame breakdown, smooth defaults per device.
- Rendering: fewer render passes, pass reuse (subset / prefetch, on Mali and PowerVR), present trim, the hidden TV
  scan skip, cheaper toon clouds and cloud shadows, bounded relative uniform reads, a crashing shader left out at
  the next start.
- Picture: lighting and blur taps at high and fractional resolutions, shadow blur (depth-aware / hybrid, option),
  sharper text, no NaN pixels, FXAA, sharpening and colour before the HUD.
- Sound: the DSP's 4-tap voice SRC and a filtered 32 -> 48 kHz step (#995).
- Game: Rito Aerie cutscene crash, Beedle's Shop Ship halt, moon jump lava softlock, Tingle Bottle, missing message
  stand-ins, the Japanese game, portable state fixes; camera options (invert left/right, look up/down, aiming
  stick, mouse wheel), Menu confirm / back bindings, slow walk; the Steam Deck's Steam menus.
- Setup and updates: updates recompile only the game code that changed (#1030), non-ASCII paths, compile retries,
  missing-file messages; the decomp version and true logic at 60/90/120 fps (decomp builds only).
- Mods, the editor, the randomizer, macOS / iPhone, CI.

## Conflict resolutions (87 files, ~370 places)

The rule: understand both sides, keep the VR behaviour, take upstream's fixes and optimizations under it.

- Upstream had ported parts of the fork's own work under new names (draw-thread state `DRAW_THREAD_VAR`,
  `draw_locks`, `R.counters`; batched runs `batch_draw.h`, "based on VR-WakerHD's draw batching"). One copy is kept,
  the fork's, because it is the superset: it also serves the atlas, eye 1 and scene threads (upstream has none of
  these) and multiview. Upstream's new code was adapted to it (pass_state(), draw_counters(), PER_THREAD, our locks).
- Headset pacing (interp.cpp, interp_pacing.h): the fork's VR tick maths and caps; upstream's 90 fps display rule
  and sticky frame counts for the desktop.
- Logs: upstream's log queue replaces the fork's writer (same behaviour; log_flush returns bool).
- Restored from v0.5.1 (skipped in the hand import): panvk depth clipping in shaders (clip_emulation.h).
- Slots both sides took: the POD host call is opcode 32; OP_SWAP's test dump word is 7 (VR head views keep 6);
  touch_menu is bit 8; the change log keys 13 register groups; OP_FRAMEGEN_LAYOUT is upstream's OP_HUD_LAYOUT.
- Build: the fork's optimized builds (WWHD_LTO, WWHD_ARCH, whole-build PGO) and upstream's runtime PGO share
  variable names; upstream's steps aside while the fork's runs.

## Audit findings and fixes (each its own commit)

| Area | Finding | Fix |
|---|---|---|
| draw.cpp | duplicated bind-cache reset: every pass re-recorded all state on its second draw, both eyes, all threads | deb391d4 |
| Vulkan | upstream code read `stereoEye` / `eye_deferred_commands` (functions in the fork) as variables: always true. Hidden TV saving, #587 FXAA flag, GamePad backdrop scan (since 11-07) and pipeline futures never ran | 5e0ea78a, 3d1b1175 |
| record_mt (Quest default) | pass-cut publishing and descriptor tokens ran on the fork's drawing threads: a data race on the record worker's stream | 86c58a4e |
| Quest defaults | phone defaults took 8 submission slots (fork: 6) and ignored WWHD_VK_SUBMISSION_SLOTS | 3bcbb29b |
| Quest defaults | hot vsync waits spun up to 8 ms per frame in VR (interpolation on), on a CPU-bound headset | 5a58e183 |
| VR pacing | a 90 fps choice on a 120/144 Hz headset drew 90 (1, 1, 2 refreshes) | 8a9c1387 |
| Shadow blur | its state is the render thread's; in stereo the fork's threads draw the sun chain; multiview drew eye 1 from eye 0's twins | 7f54ed84 (off in stereo, logged) |
| panvk | the fork kept #310's clamp-all that upstream reverted | b6366fb5 |
| VR input | Automatic prompts showed keyboard pictures while playing with VR controllers; the VR menu ignored Menu confirm / back; desktop invert left/right flipped half of VR's turning | d1678fd3, 05a374ac |
| Japanese game | VR read play-block fields at USA offsets | 84829cdf (GI) |
| Steam Frame | SteamDeck=1 would make it a Deck (Deck defaults in VR) | e5308fa1 |
| VR-off build | did not compile or link (pre-existing) | c0e45af0 |
| Tests | gamepad_ui_state did not link (pre-existing); two source checks expected upstream's layout | 7fff61ca, 6f9c0212 |

## Upstream optimizations and VR

| Upstream improvement | Quest VR | PCVR | Notes |
|---|---|---|---|
| Pool resets off the render thread | partly | no | phone default; the record worker submits most slots, so most resets stay inline or move to the record thread. Extending it to worker slots and the fork's extra pools needs `cleanupPoolTiming` from a Quest log first |
| record_mt groundwork | yes (render thread only, after 86c58a4e) | no (desktop default off) | not parallel recording: it moves work to the one record thread; it complements the fork's drawing threads |
| Pipeline futures | yes after 3d1b1175 | no | never ran in the fork before |
| Pass subset / prefetch | no | no | upstream turns it on only on Mali / PowerVR (no gain, +0.67 ms on Adreno); off in stereo by upstream's own check |
| Toon clouds 2x cheaper | no | no | toon clouds are mono only by design; VR keeps the game's cloud cards |
| Present trim | no window in Quest XR | yes (desktop mirror) | |
| Hidden TV skip | no | no | in XR the TV scan copy is the left eye: needed |
| Same-state batching | yes | yes | the fork's (upstream's is the same design, ported from it) |
| Hot vsync waits | off in VR (5a58e183) | n/a | the headset paces |
| Audio SRC (#995) | yes | yes | small CPU on the AX thread |

## Testing

Executed here (Linux, Ryzen + RTX 5080 build machine, no headset run):

- Linux VR build (clang, Release): builds. Linux VR-off build: builds and links (it did not before).
- ctest, 895 tests (upstream added 113): 882 passed, 13 failed. Against the baseline: 2 fixed (`gamepad_ui_state`,
  `guest_hooks`), 1 new (`controls_options_ui`: upstream's own unmodified code fails it the same way on this machine,
  built from upstream/main and run here: a font-width layout check), 12 failing before and after (listed above).
- Not built: Android / Quest APK (only Linux x86_64 builds are allowed right now; a Quest build was started and
  stopped on the owner's word, no result), Windows (built on the owner's PC), Steam Frame Native.

Not tested (needs the headset or the platform): every VR runtime behaviour (SteamVR, Monado, PS VR2, Quest 3,
Quest 3S), desktop play, the Japanese game, Windows, panvk/Mali. No performance numbers were measured: the
before/after comparison needs the same scene (Outset Island) on the headset with the old and new build. Log lines to
compare: `[vr] timing`, `[vr] frame times`, `[vr] GPU busy`, `[perf split]`, `[perf] all threads`, `[vr] runtime
counters` (Quest), and new: `[gx2] hot vsync waits`, `[vulkan] submission pool`, `[vulkan smooth defaults]`.

## Remaining work

- Measure on the Quest (same scene, old vs new build) before further changes.
- Pool resets of worker-submitted slots and the fork's three extra descriptor pools off the render thread (P3),
  once `cleanupPoolTiming` shows their cost.
- Multiview: eye 0's descriptor set made and dropped for stages with per-view bindings; Shadow blur's stand-in
  takes lit materials out of replay (only with Shadow blur, now off in stereo).
- #533 (the sound listener's exact camera on a blended pass) stays off in VR, as before the merge.
- Shadow blur in VR would need its bookkeeping per thread / per eye.
- Decomp builds of the fork (WWHD_NATIVE_DRAW) don't compile (upstream's native draw code uses R.drawCount etc.).
- Pre-existing failing tests (12) predate the sync.

## Second audit (2026-12-10): every integrated upstream PR against VR

All 470 upstream pull requests merged in were classified by the code they touch (81 renderer, 79 game / timing /
input, 70 runtime and platform, 240 mods / editor / setup / decomp / macOS / docs) and each was checked against the VR
paths (stereo::XR, multiview, eye 1, the fork's drawing threads, the VR passes, the Quest build). Verdicts: the
large majority fully compatible (mods, editor, decomp and macOS code doesn't reach the VR builds, or returns at
once without mods); the ones below needed changes. One PR is incompatible as merged (#559) and is fixed.

| PR | Problem in VR | Fix |
|---|---|---|
| #559 Android render passes by default | Quest / Lepton lost dynamic rendering: multiview off, and CAS, the upscalers, frame synthesis, the handheld GamePad, god hands, the laser and the window layers bailed out | 7c8d9590 (headset keeps dynamic rendering) |
| #606 instanced same-state runs | a second run detector beside the fork's took the draws first and didn't forward register changes to the drawing threads | 25c3e719 (upstream's detector off) |
| #746 sharpening / Vivid before HUD | ran on the VR eye scans: a full copy and pass per eye per frame, sharpening twice | 1fac6828 |
| #599 hidden TV | its quad check ran every VR swap for nothing | a28d5783 |
| #813 keep off the fastest cores (opt-in) | the scene drawing threads were given the slow cores | adbf7ff9 |
| #553 pool reset thread | unnamed ("GX2 render" in the thread logs) | a9b6d926 |
| #573 pipeline futures | the background compile lane at nice 10 on the frame threads' cores | d340b74e (nice 19 on headsets) |
| #575 Japanese game | the rest of VR's play-field offsets (aspect.cpp, the VR sky) | ac967391 |
| #858 Menu confirm / back | a menu binding on a shoulder / stick was overwritten in the VR menu | da0d38b7 |
| #580 STABLE_SRC | VR / Lepton / PGO builds shared one folder | 3f0a5dbd |

Threading and memory, compared with the fork's own history: the mutex fast path (2026-12-08), per-thread object
lookups and wake-only-with-waiters (12-01), the game thread's own core and L3 group (12-06), memory pre-fill on PC VR
(12-06), the open-addressed buffer / descriptor caches (12-02) are all intact (every added line present). Upstream's
log queue replaced the fork's writer and is cheaper (one lock, no allocation and no wake per line). Upstream's message
queue fast path is decomp-only and no better than the fork's per-thread lookups.

Installer: the fork's file picker work (2eb1d5b3, 69b1512c: every line present) builds in wwhd-setup and the VR
launcher; file_picker_uri, launcher_install, picked_source pass; file_picker_portal 7/9, the same 2 GTK fallback
cases failing on this PC with the pre-merge code built from the baseline.

Not done / known: randomized games can't be built in the fork (pre-existing: randomizer profiles hash the hook set,
which includes the VR hooks); the record worker's 30 us idle spin (check "idle spins" in a Quest log); #533 stays off
in VR. Final checks (Linux x86_64 only): VR, VR-off and setup builds; ctest 882/895, the same failures as above.

## Quest 3 / 3S audit (2026-12-10): every upstream change active on a standalone headset

Upstream's phone defaults (`smooth_defaults`) apply to every Android build, so a Quest gets them. Each against 0.8.0:

| Change on the Quest | In VR | Verdict |
|---|---|---|
| Record worker | on | unchanged: the fork already turned it on for a standalone headset |
| record_mt 1, 2, 4, 16, 32 (pool reset on the worker, publish at pass cuts, recycled buffers, descriptor tokens, pipeline futures) | on | work moved off the render thread (the headset's limit) or allocations/stalls removed; render-thread only on the fork's drawing threads (86c58a4e); spin 0 on the headset (4c1da716) |
| record_mt 64 (no draw-batch submissions) | **off on the headset** | upstream's reason (a split past 8 slots waits for the GPU) does not hold within the fork's 6 slots, and on a GPU-bound Adreno the split starts the GPU early; 0.8.0's behaviour kept, WWHD_VK_RECORD_MT still wins |
| record_mt 8 (native worker present), late present ack, display pacing (11) | not reached | the window's present returns before them in a headset (backend.cpp present: quest_theater::visible) |
| Submission slots 8 | 6 kept | 3bcbb29b |
| Hot vsync waits (8 ms spin) | off | 5a58e183 |
| Pool resets on a reset thread | on | the resets leave the render thread |
| Dynamic rendering default off on Android | kept on for the headset | 7c8d9590 (multiview needs it) |
| Light taps (fractional in stereo) | lean taps | 8d99d10a |
| Shader identity (sharper text) | pre-merge ids | bbe1eecf: no pipeline rebuilt in play |
| FXAA before the HUD, colour pass, toon clouds | not in stereo | gates in reproj.cpp layout / clouds.cpp; color_scan gated for XR (1fac6828) |
| Full-size torchlight, shadow scale | unchanged | off on the headset as before |
| Audio: 4-tap voice SRC, 72-tap 32 -> 48 kHz | on | about 15 M multiply-adds a second on the AX thread (~0.5 % of a core); a sound quality fix, WWHD_AX_LINEAR=1 for the old lines |
| Grid anchor (785f71ab) | unchanged | anchor_vsync_grid / anchor_grid identical; flip_executed's new keep is 0 outside the decomp build; standalone check: drift 4.16 ms mean -> 0.000 |
| drawoff, render replay, grid keep | not built | decomp fast mode only |
