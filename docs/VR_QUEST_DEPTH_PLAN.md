# Quest: the shake on head turns, and depth without frame synthesis (plan, 2026-12-24)

**Status: plan only. Nothing here is built. Each step needs its own OK.**

A Quest 3 player (build 923b835) reports the screen shaking when they move their head, at 72 Hz / Capped 36 with frame
synthesis and at 90 Hz / 30 fps without it. Their log covers the 72 Hz run only.

## Read this first: depth alone will probably not work

The idea was to send each eye's depth when frame synthesis is off, so the headset corrects the eyes' sideways movement
between the game's frames, not only the turn.

- **Meta says no.** Positional timewarp is "only enabled for your application if App Spacewarp (AppSW) is also enabled"
  ([Meta, OS compositor](https://developers.meta.com/vr/documentation/unreal/os-compositor/), updated 2026-04-22).
- **One source says yes.** A third-party Quest 3 benchmark says depth submission enables it, at about 0.3 ms of GPU
  ([openxr-vulkan-multiview-msaa](https://github.com/myers/openxr-vulkan-multiview-msaa)). It measured the cost, not the
  effect, and does not say clearly that AppSW was off.

So stage 2 is a small test with a stop rule, not a promised fix.

## Rules for every step

- No frame pacing change: no change to waits, fills, slot hold, grid anchor, prediction or refresh rate.
- No new logging. The existing line `[vr frame synthesis] depth for reprojection` shows whether depth is sent.
- PC VR and the Steam Frame behave exactly as now.
- One step per OK. Commit and push only when told.

## Stage 1: the 72 Hz setup (already in main)

`4b9270b7` gives the sky, the sea and batched draws the camera's motion; `20a0daca` builds on it. Neither has been tried in a
headset, and the player's build has neither.

1. **Build** a Quest APK from current main. No code change. (This PC has no Android NDK: built where the APKs are made.)
2. **The player tests** 72 Hz, Capped 36, frame synthesis on: stand still outdoors with sea and sky in view, and look around.
   - Shake gone: the 72 Hz cause is confirmed and fixed.
   - Still there: `WWHD_VR_SYNTH_CAMERA_FILL=0` and `WWHD_VK_MOTION_ONLY_MOVING=0`, one at a time, show whether either
     change makes a difference. Report before changing anything.

This is also the setup Meta supports for correcting sideways movement, so it may be the better one for this player.

## Stage 2: the 90 Hz / 30 fps setup (test switch, off by default)

First ask the player: at 90 Hz, do only near things shake, or the distance too? Sideways movement gives about 0.5 degrees at
half a metre and 0.03 at 10 m in a fast turn. **If the distance shakes as much, stop: depth cannot be the cure.**

3. **The switch.** `WWHD_VR_QUEST_DEPTH=1`: a standalone Quest with frame synthesis Off chooses depth alone.
   `runtime/src/vr/vr_framesynth.h` (`choose`), `openxr_session.cpp` (the choice at start). Tests in `vr_test`
   (`test_frame_synthesis`): the switch off, PC and Steam Frame all choose as now.
   Not covered: frame synthesis On or Auto, held at 30 fps. Only if step 7 passes.
4. **The depth image's size and part.** Two things in `openxr_session.cpp`:
   - a quarter of the eye's size per axis, as frame synthesis uses (depth alone takes half today);
   - the part sent must match the picture. With synthesis off, a Quest sends the eye's picture as a part of its image
     (Quest Super Resolution at its own size, CAS with a narrower field), but the depth is drawn over the whole depth
     image. `end_frame` would scale that part onto the depth and send the wrong piece: a new shake of our own. For those
     pictures the whole depth image is sent. A `vr_test` check for each case.
5. **Frames shown again keep their depth.** `show_again` (the slot hold, stick-turn fills, stalls) sends the last frame
   without depth, so depth would switch on and off between refreshes. With the switch on it calls the existing
   `reuse_last_depth`. The same frames at the same times: only what they carry changes.
6. **Review and build.** The full diff read against the rules above, `vr_test` run, then the APK.
7. **The player tests** the same build twice, 90 Hz, 30 fps, synthesis Off, switch 0 then 1: half a metre to a metre from a wall
   or fence, standing still, turning the head quickly; then a conversation, a menu and the wrist HUD.

| Result with the switch on | Then |
|---|---|
| Near things clearly steadier, text and HUD fine, fps the same | ask whether to make it the default |
| No difference | Meta's page is right: take the switch out, stop |
| Ghosting, wobble, hidden text, lower fps | take the switch out, stop |

### Needs an exception to "nothing new on the render thread"

With the switch on, the render thread records one small depth pass per eye each frame, and about 20 camera draws a frame are
sampled to find the depth (`note_camera`). The GPU must also keep the scene's depth to read it. The cost here is not
measured. With the switch off: nothing.

### Known risks

- Depth hid conversation text on a Quest 3 through Virtual Desktop (2026-11-03). The guard that holds depth back while text,
  menus or panels show stays, so the correction switches off and on around conversations.
- Movement smoothing with depth ghosted on PC (2026-11-12). Its movement part is not used here.
- Link's hands are a layer of their own and get no depth.
- Meta recommends no depth submission for most Quest apps, for its GPU cost
  ([Unity OpenXR settings](https://developers.meta.com/horizon/documentation/unity/unity-openxr-settings/)).

## If stage 2 fails

What is left for 90 Hz / 30 fps, none of it planned here:

- 72 Hz / Capped 36 with frame synthesis for players who notice it (stage 1).
- Our own correction of the in-between refreshes (Head movement smoothing). Removed 2026-12-03 as making things worse; it also
  adds render-thread and GPU work. Not recommended.
