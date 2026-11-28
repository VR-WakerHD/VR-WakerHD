# Headset profiles (2026-11-25)

The owner: "detect headset should be able to tell the difference between quest 3 and quest 3s and set the correct
profiles, also under it add a check box for headset override and a drop down box were they can select Quest 3, Quest
3S, Steam Frame or PSVR2".

## Identification (`runtime/src/vr/vr_headset.h`)

One function, `identify_headset`, used by the game's session (`openxr_session.cpp`) and the VR launcher's Detect
Headset, says which headset it is and why:

| What the runtime reports | Profile |
|---|---|
| `XrSystemProperties::systemName` "Meta Quest 3S" (Meta's runtime on a 3S, a player's log) | Quest 3S |
| "Meta Quest 3" | Quest 3 (checked after the 3S: the 3S's name contains it) |
| "Monado: PS VR2 HMD" (Monado), "SteamVR/OpenXR : playstation_vr2" (SteamVR) | PS VR2 |
| "Steam Frame", or the Steam Frame's own build | Steam Frame |
| On a standalone headset when the runtime's name does not say: Android's `ro.product.model` ("Oculus Quest 3S", "Quest 3") | Quest 3S / Quest 3 |
| "SteamVR/OpenXR : oculus" (a Quest through Link or Steam Link: it does not say which) | generic |
| anything else | generic |

A name that could be either Quest is never given the Quest 3's profile. The game logs the profile used and why:
`[vr] headset profile: Quest 3S (identified); identified as Quest 3S from the runtime's name for it, "Meta Quest 3S"
(runtime oculus)`.

## The override

`vr.headset.override` (off by default) and `vr.headset.model` (`quest3`, `quest3s`, `steamFrame`, `psvr2`): the
launcher's General tab, under Detect Headset, shows the profile found and why, a **Headset override** checkbox and a
**Headset** list (Quest 3, Quest 3S, Steam Frame, PS VR2). While the override is on, the chosen headset's profile is used
whatever the runtime says; the log says `(chosen by vr.headset.override)` with what was identified.

## What a profile decides

- the controllers' calibration: `vr.calibration.quest3.*`, `vr.calibration.quest3s.*` or `vr.calibration.other.*`;
- with the override on, the Quest fixes (head and hand tracking gaps, recentre events, one input sync a frame): on for
  Quest 3 and 3S, off for Steam Frame and PS VR2. Without the override the name's rule as before (a Quest through
  SteamVR keeps them).

Not in a profile, on purpose: each eye's recommended and largest image (`xrEnumerateViewConfigurationViews`), the
refresh rates offered and the one running (`XR_FB_display_refresh_rate`: listed, asked for, the running rate checked
against the asked one, vr_vulkan.cpp), each eye's field of view and pose (`xrLocateViews` at the frame's predicted
display time). The runtime reports them for every session on every headset, and the renderer already uses those: no
headset's numbers are written into the game. The settings' platform defaults (a Quest's 72 Hz, Capped 36 FPS, Headset
resolution 0.70; a PC's 90 Hz) are unchanged.

## The Quest 3S's head-motion jitter: what the log shows

A Quest 3S player's log (v0.6.0, Meta's runtime 210.137.0, 72 Hz asked for and accepted):
- the runtime's own numbers in use: images 1680x1760 per eye, each eye's field of view its own and asymmetric (left
  -40.8 / right 36.9 degrees for the left eye, mirrored for the right), the eyes 64.8 mm apart, poses predicted one
  frame ahead;
- the frames: a 36 fps target, 19.8 to 31.4 fps delivered; in one 10 s window intervals p50 36.5 ms, 2 to 3 refreshes
  apart (36.31 +- 5.69 ms), 498 missed display periods in 224 frames; frame synthesis off (`vr.frameSynthesis`);
- the cause of the slow frames: the render thread (23 to 37 ms a frame against 27.8 ms), not the GPU (24 to 61 % busy);
  see docs/VR_SCENE_THREADS.md, "The second drawing thread after Link's brackets".

So the evidence points at uneven frame delivery (each frame shown for 2 or 3 refreshes in turn), not at a Quest 3
projection, resolution or lens assumption: none is in the game. That is not confirmed on the headset. To compare: the same
scene on a Quest 3 and a Quest 3S, each log's `[vr] headset profile`, `[vr] frame times over`, `[vr] frame pacing` and
`refresh rates offered` lines, at 72 and 90 Hz.

## Not tried on hardware

The profiles, the override and the launcher's controls are checked by `vr_test` (the real runtimes' names above) and
built for the desktop; not yet run on a Quest 3, a Quest 3S, a Steam Frame or a PS VR2.

## The Quest 3 and Quest 3S default: 72 Hz, Capped 36 FPS, frame synthesis On (format 33, 2026-11-25)

The owner: "make it 72hz and capped 36fps with frame syn on". A Quest 3 or Quest 3S (by the device's own model,
`vr::quest3_family`) starts at 72 Hz with Capped 36 FPS, as every Quest, with frame synthesis On (Auto before): Meta's
synthesis (Application SpaceWarp, at half the refresh rate) makes the frame between each two the game draws, where
refresh filling would only show the same one again. The Quest 3S log that led here had it off (the player's own choice)
and frames 2 and 3 refreshes apart in turn. The other Quests keep synthesis Auto. Settings saved with Auto (the old
default) take On; Off chosen stays.

Considered and not taken: 72 Hz with Capped 24 FPS (the game draws a frame for each of its 30 steps a second: 24 fps
would drop one frame in five or slow the game to 80 %; the synthesis fills one frame between two, not two) and 90 Hz with
Capped 30 FPS (synthesis would raise it to 45).
