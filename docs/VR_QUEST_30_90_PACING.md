# Quest 3S: 30 fps game on a 90 Hz headset (2026-12-04)

The owner's spec ("Achieve Perfect 30 FPS Game Pacing and 90 Hz Headset Synchronization"): exactly 30 real frames and 30
simulation steps a second, 90 Hz, each real frame three refreshes, fresh head pose every refresh, no repeated frames from
missed deadlines, no quality reduction. Analysed from a Quest 3S player's two logs (both v0.7.0+73, fbe35b9-dirty):
`wwhd-previous.log` (frame synthesis on, 72 Hz, the game at 36) and `wwhd.log` (synthesis off, Capped 30, 90 Hz), and a
code audit of the timing pipeline.

## Who controls each clock (code)

| Clock | Controlled by |
|---|---|
| Guest simulation (30 steps/s) | the GX2 virtual vsync grid, `gx2_core.cpp` vsync_clock/tick_time (3122-3143): `GX2WaitForVsync` sleeps to the next tick (3991-4003), a flip is due two vsyncs after the last at Capped 30 (swap interval 2, 3156-3161) |
| GX2 vsync period 16.6667 ms | `lock_vsync_to_display` (gx2_core.cpp 3168-3179) from `lock_to_headset` (vr_vulkan.cpp 1079-1093): refreshes per step x 1e9 / (2 x hz) = 3/(2 x 90) s, two vsyncs a step: the game steps at exactly 30.00 Hz. Correct guest timing, intended |
| The grid's phase | on PC VR: anchored to the runtime's frames each real frame (`gx2::anchor_vsync_grid`, vr_vulkan.cpp 1932-1941). On Android: **not anchored**, the grid runs on steady_clock from its epoch; only a one-time half-refresh shift after 3 slips in 2 s (`delay_vsync_grid`, vr_vulkan.cpp 1145-1164). Runtime pacing was PC-only by scope (docs/VR_RUNTIME_PACING_PLAN.md: "Android and Quest are untouched"), not by a measured problem |
| Interpolation at Capped 30 | off: 30 means no in-between passes (interp.cpp 211-217, 470-476, 504-508); every real frame is one step |
| Headset frames | OpenXR: xrWaitFrame (openxr_session.cpp 1115, predictedDisplayTime stored 1117-1118), xrBeginFrame (1209), xrEndFrame (1578, displayTime = predicted 1288) on the end-frame thread (vr_vulkan.cpp 842-860) |
| The two refreshes between real frames | refresh fills (`show_again`, vr_vulkan.cpp 3532-3597): the last frame again at the pose it was drawn with; the runtime reprojects it to each refresh's head pose. On a standalone headset only the refreshes left of the slot are filled (`fills_left`, 4026-4073); a real frame early waits for its slot (slot hold, 1844-1879), a late one is shown when it comes |
| Head pose | real frames: the game thread predicts the display time (vr_game.cpp 1762-1809) and locates the views; fills: the old pose, reprojected by the runtime (turned by the stick's turn with Turn smoothing) |

## Frame synthesis: why it is off at Capped 30 / 90 Hz

- Meta's runtime synthesizes only at **half** the refresh rate: with synthesis carrying, a chosen 30 at 90 Hz was raised
  to 45 (vr_vulkan.cpp 1967-1983, `vr_framesynth::set_held`, 2026-11-13). Two synthesized frames per real frame (30 ->
  90) is not a cadence that runtime offers; at Capped 30 / 90 Hz synthesis is therefore held and the refresh fills (the
  runtime's reprojection of the last frame to the current head pose) make the two refreshes.
- The newer log says "chosen: off (vr.frameSynthesis)": the player's setting (Quest default Off from 2026-11-27, format
  36: "its not compatible with 30fps mode"; Auto again from 2026-11-28, format 38). Even on Auto it would be held here.
- The older log ran synthesis at 72 Hz with the game at 36 (1:2, spacewarp_mode 1.0): 27-124 late real frames per 10 s,
  the app's GPU time 18-27 ms a frame and motion-to-photon 51-73 ms, against 17-76 late, 4-15 ms GPU and 45-56 ms in the
  newer log. Synthesis did not fix the late real frames, and cost GPU and latency.

## What the newer log shows (Capped 30, 90 Hz)

- 24.4-29.4 fps to the headset, the game at 19.5-29.4 logic steps a second (30 expected).
- Real frames mostly 3 refreshes apart (192-284 per 10 s), 17-76 per 10 s at 4-6 refreshes.
- A late real frame: 45-104 ms of wall time on the render thread, only 6-20 ms of its CPU; an on-time one 33 ms with
  6-17 ms CPU. Late frames are spent waiting, not working.
- The game thread waits for the render thread 8.5-19 ms a pass; motion-to-photon 45-56 ms; GPU 4-15 ms a frame (not the
  limit).
- Consistent with an unanchored grid: the game's 33.33 ms steps run on their own clock against the headset's 11.11 ms
  refreshes; when the phase drifts near a deadline, a frame that is ready just after it waits a whole refresh, and the
  slot hold then pushes the next frame out to at least three refreshes.

## Steps (one timing system at a time, each measured)

1. **The grid anchored to the runtime's frames on a Quest** (this change): only the anchor of runtime pacing, not its
   SteamVR-specific parts (slow-state detector, pipelined xrWaitFrame). `WWHD_VR_GRID_ANCHOR=0` keeps the game's own clock.
   Measure: the gaps histogram (`[vr] late frames' fills`: 3 vs 4-6), logic steps/s, late frames, motion-to-photon.
2. Then the remaining late frames by cause (CPU core waits on the game's three cores, the render thread's work, the
   driver compiler threads), from that log.
3. The pacing report the spec asks for, from the existing lines: most of it is logged already (gaps between real frames
   in refreshes, late frames, xrWaitFrame/xrEndFrame, GPU time, motion-to-photon, the compositor's dropped frames); a
   single 30/90 line to be added for "real frames exactly three refreshes apart" as a share.
