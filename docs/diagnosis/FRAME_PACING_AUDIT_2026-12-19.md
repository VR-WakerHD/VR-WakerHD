# Frame pacing audit, 2026-12-19

Asked for: proof that the pacing is still good after this session's changes (317d2114 to 923b8359). **Measured** is from a
player log, **compared** from the sources. Not covered: the new build has not run in a headset.

## 1. Measured: the same pacing code at 90 Hz, Capped 30

A Quest 3 log of build v1.0.0-preview (431c87c), `[vr] late frames' fills (10 s)`, lines 1144-29937, 178 windows
(the first two, start-up, left out). At 90 Hz a 30 fps frame should stay for 3 refreshes.

| Refreshes a frame stayed | This build (431c87c) | Before the fix (a Quest 3S, early December) |
|---|---|---|
| 1 | 0 | 0 |
| 2 | 0 | 0 |
| 3 (right) | 52584 | 3529 |
| 4 | 1155 | 610 |
| 5 | 57 | 190 |
| 6 or more | 6 | 71 |
| **On time** | **97.7 %** of 53802 | 80.2 % of 4400 |

- Never early: 0 frames under 3 refreshes. Holds given up: 0.
- Game speed: 28.7 to 31.8 steps a second, 30.18 on average (30 expected).
- Worst windows: line 29826 (74.2 %), line 14783 (84.7 %), line 14106 (87.1 %).
- Two different headsets and places, so the two columns are not a controlled comparison.

## 2. Compared: the pacing code is that build's

Whole files, git blob ids (`git rev-parse <commit>:<file>`):

| File | 14238523 (the December 13 fix) | 431c87cd (measured above) | now | Since the measured build |
|---|---|---|---|---|
| vr_vulkan.cpp | 4f70371057 | 83de213c1b | 83de213c1b | identical |
| openxr_session.cpp | 133d9d535e | df0a905a3e | df0a905a3e | identical |
| interp_pacing.h | 16da1be3e1 | 16da1be3e1 | 16da1be3e1 | identical |
| vsync_pacing.h | fc2fb1e4f3 | fc2fb1e4f3 | fc2fb1e4f3 | identical |
| vr_late_fills.h | b05f711264 | b05f711264 | b05f711264 | identical |
| hot_wait.h | 2cf4f35fea | 2cf4f35fea | 2cf4f35fea | identical |
| xr_queue_sync.h | bc74ba0e26 | bc74ba0e26 | bc74ba0e26 | identical |
| vr_config.h | 29048ce80f | 61ba4ad605 | 61ba4ad605 | identical |
| record_worker.cpp | 87659a4bec | 87659a4bec | 87659a4bec | identical |
| record_mt.cpp | b07ae0dcf5 | b07ae0dcf5 | b07ae0dcf5 | identical |

Functions (SHA-256 of the text, the longest definition of the name):

| File | Function | Lines | 14238523 | 431c87cd | now |
|---|---|---|---|---|---|
| vr_vulkan.cpp | frame_begin | 375 | 7f2282109f | 7f2282109f | 7f2282109f |
| vr_vulkan.cpp | lock_to_headset | 15 | 49cc497c66 | 49cc497c66 | 49cc497c66 |
| vr_vulkan.cpp | note_display | 57 | 30074a0634 | 30074a0634 | 30074a0634 |
| vr_vulkan.cpp | planned_repeats | 8 | 466653879d | 466653879d | 466653879d |
| vr_vulkan.cpp | planned_repeats_now | 136 | 07e3512508 | 07e3512508 | 07e3512508 |
| vr_vulkan.cpp | fills_left | 86 | 67bf63efca | 67bf63efca | 67bf63efca |
| vr_vulkan.cpp | late_fills_on | 15 | cee2b2a600 | cee2b2a600 | cee2b2a600 |
| vr_vulkan.cpp | work_fills_on | 11 | 8564e81a7a | 8564e81a7a | 8564e81a7a |
| vr_vulkan.cpp | show_again | 72 | cfd628a4fe | cfd628a4fe | cfd628a4fe |
| vr_vulkan.cpp | frame_end | 194 | 8f4c3a146d | 8f4c3a146d | 8f4c3a146d |
| vr_vulkan.cpp | headset_frame | 12 | 3acdbf442b | 3acdbf442b | 3acdbf442b |
| vr_vulkan.cpp | low_rate_repeats | 9 | a3d95ee273 | a3d95ee273 | a3d95ee273 |
| vr_vulkan.cpp | turning_now | 1 | ea1c06b17e | ea1c06b17e | ea1c06b17e |
| vr_vulkan.cpp | fill_seconds | 1 | c48e42af88 | c48e42af88 | c48e42af88 |
| vr_vulkan.cpp | update_auto_synth_hold | 55 | 10d579f6eb | 10d579f6eb | 10d579f6eb |
| vr_vulkan.cpp | restore_frame_rate | 15 | 448d896295 | 448d896295 | 448d896295 |
| vr_vulkan.cpp | record_eyes | 793 | b5a811af73 | 5f867d608a | 5f867d608a (not as 14238523) |
| openxr_session.cpp | wait_frame | 87 | f9390f71ba | f9390f71ba | f9390f71ba |
| openxr_session.cpp | begin_frame | 17 | 20822a4da9 | 20822a4da9 | 20822a4da9 |
| openxr_session.cpp | end_frame | 341 | c86b35741f | f19d25fc90 | f19d25fc90 (not as 14238523) |
| openxr_session.cpp | request_refresh_rate | 25 | dbe13aabac | dbe13aabac | dbe13aabac |
| interp.cpp | apply_vr_frame_mode | 79 | d07d369570 | d07d369570 | d07d369570 |
| interp.cpp | set_vr_frame_mode | 3 | 1a0bf0a68e | 1a0bf0a68e | 1a0bf0a68e |
| interp.cpp | output_fps | 9 | de62aee075 | de62aee075 | de62aee075 |
| interp.cpp | effective_swap_interval | 1 | 471317adfe | 471317adfe | 471317adfe |
| interp.cpp | step_ticks | 4 | a253e55449 | a253e55449 | a253e55449 |
| interp.cpp | set_vr_display_hz | 6 | 651e5fd6ce | 651e5fd6ce | 651e5fd6ce |
| gx2_core.cpp | lock_vsync_to_display | 12 | ea54f82e26 | ea54f82e26 | ea54f82e26 |
| gx2_core.cpp | anchor_vsync_grid | 14 | 137915c021 | 137915c021 | 137915c021 |
| gx2_core.cpp | flip_due | 6 | 5bdb46fbf7 | 5bdb46fbf7 | 5bdb46fbf7 |
| gx2_core.cpp | tick_time | 9 | 816b5478fe | 816b5478fe | 816b5478fe |
| gx2_core.cpp | vsync_index | 3 | 303919b08a | 303919b08a | 303919b08a |
| gx2_core.cpp | vsync_granule | 3 | 3f755d67b3 | 3f755d67b3 | 3f755d67b3 |
| gx2_core.cpp | step_ns | 3 | ebefc8bd09 | ebefc8bd09 | ebefc8bd09 |

34 of 34 as in the measured build, 32 of 34 as in the December 13 fix.

Changed this session in files next to the pacing: `backend.cpp` (log lines), `gx2_core.cpp` (the unseen GamePad's draws),
`interp.cpp` (actors too small to see). `git diff 431c87cd HEAD -- <file>` shows them.

## 3. Not proven, and a known weakness

- **The new build in a headset.** The changes lower the work a frame; what that does to the pacing is not measured.
- **72 Hz, Capped 36 with frame synthesis is not held.** This session's player log: 101 frames of 3485 stayed 1 refresh, 1846 stayed 2
  (53.0 % right), and the game ran at up to 36.1 steps a second (30 expected). The slot hold leaves this mode out
  (`frame_begin`, `!vr_framesynth::carrying()`). As before this session; left so on the owner's word. Less GPU work may make it run faster still.

## 4. What the next log must show (90 Hz, Capped 30)

`gaps between real frames in refreshes`: at least about 98 % under 3, none under 1 or 2; `holds given up` 0; `logic` near 30.
