# Quest 3 performance audit, 2026-12-18

Source of truth: one player log, build v0.9.0+3 (1423852), Meta Quest 3S, Android 14. "Line N" means line N of that
log. Settings in the log: headset resolution 50 % of 1680x1760 (eye pictures 630x660, line 121), Capped 30, 90 Hz
then 120 Hz, frame synthesis off. Code was read only to explain a measured number.

Labels used below:
- **Measured**: a number printed in the log.
- **Inferred**: worked out from measured numbers plus code; not printed anywhere.
- **Needs a headset run**: only the next log can show it.
- Nothing in this report was built or run on a headset after the changes.

## 1. Baseline (measured)

| What | Value | Lines |
|---|---|---|
| Frames to the headset | 29.9-30.0 fps in every window after start-up | 1051-2608 |
| Start-up windows | 23.4 and 26.0 fps (0.1 % lows 8.5 and 1.5 fps) | 547-550, 824-827 |
| Frame readiness | ready 3.3-4.1 ms before their slot's end on average, -5.5 to -8.6 ms at worst; 3-5 of 300 frames late (shown one refresh late) | 1106, 1223, 1386 |
| Holds given up | 0 | 1105, 1222, 1385 |
| GPU per frame shown | 19.0-21.8 ms (58-65 % busy) | 1058-2614 |
| Render thread work | 13.4-14.1 ms a frame | 1105, 1222, 1385 |
| Game thread | waited 9.07 ms a frame for the render thread | 1468 |
| VR code on the game thread | 0.35 ms a frame | 1461 |
| Threads (10 s) | game 35-37 %, render 35-37 %, record 13 % of a core | 1077, 1467, 1611 |
| Heat | thermal headroom 0.32 -> 0.40 over the session | 653, 2683 |
| Memory | game 1813 MiB resident, system 1453 of 7757 MiB free | 2620 |

The 30 fps is the cap the player chose, not a slowdown: the game thread waits, and frames reach the headset evenly.
The old build (9696f4f) ran 30.3-35.4 fps at 72 and 120 Hz with p99 frame intervals of 34-70 ms, which means uneven
refresh counts; this build holds 29.9-30.0 at both 90 and 120 Hz.

### GPU breakdown, a steady window (lines 1510-1521)

| Step | ms per frame |
|---|---|
| Headset eyes (CAS upscaling, 1680x1760 per eye) | 7.77 |
| Main scene, 630x660 (2 passes, 197 draws) | 3.50 |
| Second scene pass, 630x660 (88 draws) | 1.60 |
| Sun-shadow mask, 473x495 (6 passes) | 0.93 |
| Hands layer, 1680x1760 | 0.78 |
| Hidden GamePad picture, 641x360 (134 draws) | 0.51 |
| Smaller passes (6 more scopes) | 1.81 |

The eyes step was 7.2-8.1 ms in every window (lines 970-2689). It is the largest single cost. Its timer can include
waits, so not all of it is pixel work.

### Stereo (lines 1523, 1528)

515 scene draws a frame are drawn once for both eyes (multiview). About 20 are drawn once per eye: 18 small targets
that are not two-eye images, and the sun-shadow mask (2 draws, held per eye). Work duplicated between eyes is small.

### Start-up (lines 128-131, 275, 555, 832, 984)

- 381 pipelines prepared at start in 0.2 s (line 129). A light memory trim then dropped 370 of them (line 275).
- First 10 s: 684 pipelines built, 2968 ms inside the driver calls; 145 of them two-eye pipelines (line 555).
- 295 two-eye pipelines built in the session, in 7 windows. In the one sample that caught it, 18 draws a frame were
  left out of both eyes while their two-eye pipeline was built (line 984).
- Driver calls that found the pipeline in a cache: 0.3 ms (line 1927) and about 2.6 ms on average (line 1188).
  Windows dominated by two-eye pipelines: about 16-36 ms each (inferred from lines 1459, 1603, 2049; the log gives one
  total for all threads).

## 2. Changes and their frame-time effect

All committed and pushed to the private repo, none built yet.

| Commit | Change | Cost before (measured) | Expected effect | Label |
|---|---|---|---|---|
| 14238523 | Quest 30 fps pacing (slot hold waits for the queue, fills while turning) | old build: 30.3-35.4 fps, uneven | 29.9-30.0 fps, 0 holds given up | **Measured** (this log) |
| 3f51477a | Eye picture written only for the narrowed field (0.75 of each side: 1260x1320 of 1680x1760) | eyes step 7.77 ms | up to -3.4 ms GPU (56 % of the pixels), less if part of the step is waiting | Inferred; needs a headset run |
| 3f51477a | Hands layer at its own size, the same part | 0.78 ms | up to -0.34 ms GPU | Inferred; needs a headset run |
| 3f51477a | Hidden GamePad picture skipped (the game's one full-screen draw into the GamePad buffer, cking.rpx 02750FB4..027510A4, recognised) | 0.51 ms GPU, 134 draws a frame | -0.5 ms GPU; about -1.8 ms render thread (134 draws x 13.32 us, line 1503) | Inferred; needs a headset run |
| 3f51477a | Prepared pipelines kept on a light trim | 370 of 381 dropped (line 275) | fewer pipelines built again at start | Inferred; needs a headset run |
| 84432dd3 | Eye images' writes submitted before the frame's end (A1) | not visible in any log | correctness (no older picture shown at a new pose); adds a short render-thread wait, logged every 10 s | Inferred from code; needs a headset run |
| ecc95308 | Two-eye pipelines' driver cache kept between sessions (B1) | ~16-36 ms per two-eye pipeline, 295 a session, 145 in the first 10 s | from the second session on, about 0.3-2.6 ms each; the start-up windows (23.4 and 26.0 fps) and new areas gain | Inferred; needs two headset runs |
| ecc95308 | New logs: two-eye build time and queue wait; CPU/GPU clocks and temperatures | not logged before | none (log only, off the render thread) | - |

### Frame time totals (inferred, steady play)

- **GPU**: up to about 4.2 ms less, from 19.0-21.8 ms to roughly 15-17.5 ms a frame.
- **Render thread**: about 1.8 ms less, from 13.4-14.1 ms to roughly 11.6-12.3 ms a frame, minus A1's wait.
- **What it buys at 30 fps**: frames are ready 3.3-4.1 ms before their slot on average and up to 8.6 ms late at worst,
  with 3-5 of 300 frames shown a refresh late (lines 1106, 1223, 1386). With the GPU part of the frame up to ~4 ms
  shorter, the average margin should roughly double and most of those late frames should arrive in time. The cap
  stays at 30, so the fps number itself does not change in steady play.
- **Start-up**: B1 and the kept pipelines target the two slow windows (23.4 and 26.0 fps). The log cannot split
  that time between two-eye pipelines, other pipelines and loading, so the gain there needs a headset run.

## 3. Looked at and not changed

| Item | Why not |
|---|---|
| CPU work on the game and render threads | spread over many functions, no single hot spot; at 30 fps the game thread waits for the render thread (line 1468), so CPU is not the limit |
| Sun-shadow mask (0.93 ms, drawn per eye) | it is likely different for each eye; held per eye by design (line 1528) |
| Preparing two-eye pipelines at start (B2) | needs a new recipe format (keys known only when drawing, shaders from source text); after B1 the remaining gain is a couple of ms per pipeline the first time it is seen. Dropped by the owner |
| Quest Super Resolution instead of CAS | rejected by the owner: the own CAS method was made because it looked better |
| New PGO profile | owner's choice: the existing profile only |

## 4. What the next logs must show

1. Pacing unchanged: 29.9-30.0 fps, 0 holds given up, frames ready before their slot (`30 fps pacing on a Quest 3`).
2. A1's cost: `[vr] eye images submitted before the frame's end` - the render thread's wait, average and maximum.
3. GPU: `headset eyes (upscaling)` and `headset hands layer` scopes lower; the 641x360 scope gone.
4. `[vulkan multiview] twins' driver cache written` in the first run; in the second run `twins builder: ... seeded
   with N bytes` and `twins built` build times near cache-hit times.
5. `[perf] clocks`: CPU and GPU clocks, the clocks they may reach, temperatures (or "not readable").
6. Start-up windows: fps of the first two windows against 23.4 and 26.0.
