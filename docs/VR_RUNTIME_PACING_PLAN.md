# VR frames paced by the runtime (plan, 2026-11-18)

## Why

In PC VR the game kept its own time: a virtual vsync on the PC's clock with the headset's period
(`gx2::lock_vsync_to_display`), its phase wherever it started, and xrWaitFrame called only at the swap, after the frame
was drawn. Nothing tied the phase to the runtime's frames. Under SteamVR, xrWaitFrame then returned at once (0.01 ms in
the 2026-11-18 frame logs) and the game ran on its own clock; the phase wandered (8.2 to 9.3 ms of the refresh over
16 s) and jumped after hitches (9.0 to 6.0 ms at a 29 s hitch), and frames that drifted onto the runtime's deadline
were shown late (reprojected: a double image) or moved a slot (the "runtime's frame smoothing on/off" lines). The
half-refresh move (`note_display`) and the fixed period were workarounds for the same drift.

## The change

After each OpenXR frame (a real frame, a refresh fill, a frame kept alive) the render thread asks the runtime for the
next one at once (xrWaitFrame), so the runtime holds the game every frame, as Monado does in OpenXR mode. The game's
vsync grid is re-anchored to the moment the runtime releases each real frame, so its flips and its 30 Hz logic steps
follow the runtime's display times. Gameplay, game speed and the game's own clock (OSGetTime) do not change.

`WWHD_VR_RUNTIME_PACING=0` keeps the old timing (a comparison run). PC VR only; Android and Quest are untouched.
Fast Forward and the other game-clock speed modes keep the old timer while they run.

## Phases

0. Baseline: a logged headset run on the old build (frame log and pose log, Capped 90 and Capped 45). A simulated
   runtime in the tests (`runtime/tools/vsync_pacing_test.cpp`): releases on its own clock, slightly off 89.91 Hz, with
   jitter.
1. Core: `Session::wait_frame` (xrWaitFrame, kept as the waited frame) and `Session::begin_frame` (xrBeginFrame, takes
   the waited frame; waits itself when none is waiting), so `predicted_display_time()` stays the begun frame's while
   the next is waited for (the end-frame thread's xrEndFrame reads it). The next xrWaitFrame after every frame's end (`ask_next`, on the
   end-frame thread: after its own xrEndFrame, or as a job after a frame the render thread ended, `end_thread::ask_async`); the
   vsync grid re-anchored to each real frame's release (`gx2::anchor_vsync_grid`, with the step slots moved by the same
   amount); the half-refresh move off in this mode. The camera keeps predicting one frame ahead of the newest display
   time (the game thread builds frame N+1 while the render thread presents N; gating it on the runtime would remove
   that overlap).
2. Frame planner: in this mode the game thread's waits (the vsync wait, waits for the render thread) are taken out of
   each pass's time, as its own sleeps are, so the planner compares work, not the headset's rhythm; a missed refresh
   (a real frame later than its slot) holds one in-between frame back for a second.
3. Audit and adapt: refresh filling, keep-alive during loads, turn and head movement smoothing, steady hands, Auto
   Mode, frame synthesis, controller poses, streamed headsets, session events, dynamic resolution and the GPU watcher.
4. Diagnostics: the timing lines that assume the old pacing; a line for where the runtime holds the game (xrWaitFrame
   or xrEndFrame) and how far the grid moved to follow it.
5. Verification in the headset (the owner): Capped 90 / 45, Auto, Steady 30, Unlocked; turning, steady hands; a load,
   the title; SteamVR with the Monado driver and Sony's, native Monado, Windows SteamVR. Before/after from the frame
   log: off-slot frames, missed refreshes, smoothing switches, frames a step at the title.
6. Docs (`docs/VR_FRAME_RATE.md`, "Paced by the runtime"), release note, commits per phase (local only).

## Auto dropped to 45 after a hitch and stayed (2026-12-04, the owner: "check my logs why did my fps drop at the end fix it")

The log: 90 fps held (89.7 frames/s, 3 late in 10 s), then Auto "capped at 45 fps (unlocked drew 69% of its in-between
frames)", then 36-40 frames/s and the logic at 16-27 steps/s for 50 s until "the work fits the full rate: tried now".
Two causes:
1. Auto counted every late frame in its 3 s window, those of no normal play too (15 in that window: a shader made, a load,
   the menu). Capped has left those out since 2026-12-02 (note_vr_missed_refresh's `fallback`); Auto had not. Now Auto's
   share counts only normal play's misses (`g_vr_miss_play`), and the steps within half a second of a miss of no normal
   play are not judged at all (their in-between frames were held back by the same hitch).
2. At 45 fps the slow-state detector (the last 20 real frames' xrEndFrame on average, `state_recovery`) read half's own
   frames, each followed by a refresh fill and its frame end longer, as SteamVR's slow state, on and off throughout; Auto
   is not judged in the slow state, so its "half not held" check (AutoHalf: under 85 % of 45 fps for 3 s, the full rate
   instead) never ran while it drew 36-40. At half the slow state no longer stops the judging (`runtimeSlow` only at the
   full rate, where its purpose was).
3. (the owner: "if fps was ready 90 no issues should have come up anyways") The hitch itself: a pipeline made for its
   first use ("frame 49512 repeated while a shader or pipeline is made") and the new textures uploaded behind it, 56
   frames past their deadline, the longest render batch 75 ms; only 15 of the 70 late frames flagged as of no normal play.
   One 3 s window took it to 69 % and Auto left a full rate that held. Now (interp_pacing.h auto_rate_step) the full rate
   is judged in slices of a third of its window (1 s wired, 2 s streamed optimal) and left only when 4 of the last 6
   slices fall short of 90 %: a hitch of a second or two spoils two or three slices wherever it falls; a scene that does
   not fit still drops it within 6 s. A trial of the full rate is still judged on its one 2 s window. Harness: a 1.5 s
   burst at 20 % and a 2 s total stall, at every offset across the slices, keep the full rate; a scene at 60 % from a
   given step goes to half 4 s later; a trial at 90 % goes back to half; 95 % throughout stays.

## Busy spots: the frame overlap on by default in PC VR (2026-12-04)

The owner's 16:01 log, Capped 90, after the buffer cache's first-sight fix (write watch 3-28 protecting calls a frame,
mprotect 1-8 % of the render thread): busy spots (2,000-3,150 draws a frame, the actors' lists +0x5D78 and +0x5D80 full)
still at 60-66 fps. Not the render thread's CPU (about 6 ms a frame of work), nor the GPU (29 %): the game thread worked
41 % of the time and the frame planner drew 2.15 of a step's 3 frames, 224 refreshes in 10 s filled. The logic pass (8 to
10.5 ms there) and each in-between pass (4 to 6 ms) each had to finish within their own refresh: the game waits at every
frame-end GX2DrawDone for the render thread, which waits in xrWaitFrame for that frame's refresh. The frame overlap
(gx2_core.cpp, 2026-11-20; on by default on a Quest since 2026-11-27) is now on by default in PC VR builds too: GX2DrawDone
returns at once and the game goes on to the next frame while the render thread finishes the last (one frame ahead at
most; it waits where it must: a hint, a write fault on a page the renderer reads, the next frame end). The camera's
prediction already counts the queued swap. `WWHD_GX2_DRAWDONE_OVERLAP=0` turns it off. To check in the next log:
`[gx2] frame overlap ... on by default`, its 10 s line, `[perf split]` (the game's wait a pass), the planner's frames a
step and the refresh fills at the busy spots, and the picture (anything drawn with the next frame's data: flicker, a
jumping model).
- (the same day, the owner after a run with it: "screen was locked 90fps but i was getting screen jitters and
  ghosting", then "ok go") Off again in PC VR. The evidence: in windows holding 85+ fps, frames submitted after their
  display time 0.05 % and 0.19 % with the overlap off (15:22, 16:01 logs), 0.68 % and 0.72 % with it on (16:13, 16:29);
  the runtime's frame smoothing followed the late frames window by window (0 late: 1 %, 2 switches; 17: 9 %, 81; 166:
  16 %, 165): the ghosting and the jitter. The camera's prediction stayed one frame ahead in every frame of every log
  while, with the overlap, the game ran a frame ahead in 50-70 % of them. SteamVR's slow state B and the turn evenness
  were the same in the logs before. Capped 90 staying at 90 is kept.
