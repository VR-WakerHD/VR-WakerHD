# VR settings

Every VR setting, its unit, range and default. The definitions live in one place,
`runtime/src/vr/vr_config.h` (numbers, ranges) and `runtime/src/vr/vr_bindings.h` (buttons); the game, its
settings overlay (F1) and the VR launcher ([VR_LAUNCHER.md](VR_LAUNCHER.md)) all use them.

The defaults are the settings the port was tuned with in the headset (PS VR2 through SteamVR, 2026-10-25): smooth
turning, Detached Arms, the world at `vr.unitsPerMetre` (not sized to Link), a 90 Hz refresh, the menu panel at
1.7 m, and the game starting in VR when a headset is there. A settings file that already has a key keeps its value.

## Where they are stored

In the game's own settings file, `settings.ini`, as `key=value` lines:

| Install | File |
|---|---|
| Release folder (portable, `portable.txt`) | `<release>/data/user/settings.ini` |
| Windows, source build | `%APPDATA%\WWHD\settings.ini` |
| Linux, source build | `$XDG_CONFIG_HOME/wwhd/settings.ini` (default `~/.config/wwhd/settings.ini`) |
| Linux AppImage | `~/.config/wwhd/settings.ini` |
| any | `WWHD_USER_DIR` (folder) or `WWHD_SETTINGS` (file) override |

The VR launcher keeps its own state (the game's path) in `vr-launcher.ini` next to it.

**Format and versioning.** `vr.format=1` is written with the VR settings. A file without it (older versions) reads the
same way; a file from a later format keeps every key this version knows. Unknown keys are ignored and kept;
unreadable values (`vr.menuDistance=abc`, `nan`, `1.5x`) keep the default (the launcher lists them); numbers outside
their range are clamped to it; the swing end speed is kept below the start speed. A key written twice takes the
last value, as the game reads it.

**Who writes what.** The launcher rewrites only `vr.*` keys and the four game graphics keys it shows (`resScale`,
`fxaa`, `aniso`, `perfOverlay`, only when changed there); all other lines stay as they are, in their place, through a
temporary file that replaces the old one. The game rewrites the whole file (from its in-memory copy) whenever one
of its settings changes, so the launcher does not save while a game it started is running.

**When changes apply.**
- From the launcher: at the game's next start.
- From the game's settings overlay (F1 > VR headset): at once, except `vr.enabled` (next start) and
  `vr.renderScale`, `vr.refreshRate`, `vr.autoFrameRate` (the next VR session, i.e. the next start).
- The menu panel's settings apply the next time the panel opens.

## General

| Key | Default | Range / values | Meaning |
|---|---|---|---|
| `vr.enabled` | 1 | 0, 1 | start in VR (`--vr` / `--no-vr` / `WWHD_VR=1\|0` override for one start) |
| `vr.format` | 1 | | settings format version (written, not edited) |
| `vr.eyeCrop` | on | auto, on, off | each eye submitted as its own field of view (on: every runtime; auto: all but SteamVR on Windows); fixes the bubble look on Quest 3 / VDXR (docs/VR_MENU.md) |
| `vr.texturePacks` | 1 | 0, 1 | runtime texture packs (a `textures` mod package from Texture Studio, docs/mod-manager.md) are used; does nothing unless such a package is enabled; applies at the next start; set in `settings.ini` |
| `vr.texturePackBudgetMB` | 0 | 0 .. 65536 | MiB of video memory the replacement images may take; 0 = automatic (half of the graphics card's memory budget, no more than is free once the VR session runs, at least 1 GiB); set in `settings.ini` |

## Menu panel (the GamePad screen: pause, item, map and bag menus)

| Key | Default | Range / values | Unit | Meaning |
|---|---|---|---|---|
| `vr.gamepadScreen` | handheld | handheld, menus, always, off | | when the panel shows; handheld: the handheld GamePad at your hips, and the panel for the menus opened by a button ([VR_HANDHELD_GAMEPAD.md](VR_HANDHELD_GAMEPAD.md); settings format 30 moved the old default, menus, to it) |
| `vr.menuPlacement` | gaze | gaze, head, front | | where you look when it opens (then fixed in the room); following the head; ahead of the recentred forward |
| `vr.menuDistance` | 1.7 | 0.4 .. 4 | m | from the head to the panel |
| `vr.menuHeight` | -0.08 | -0.8 .. 0.8 | m | above (+) / below (-) eye level |
| `vr.menuScale` | 1 | 0.25 .. 3 | x 0.8 m | the panel's width |
| `vr.menuCurvature` | 0 | 0 .. 1 | | 0 flat, 1 curved around the head (needs `XR_KHR_composition_layer_cylinder`; flat otherwise) |

The menu distance is its own setting: it never moves the gameplay camera, and the camera settings never move the
panel. See [VR_PAUSE_MENU.md](VR_PAUSE_MENU.md).

### God Hands ([VR_GOD_HANDS_PLAN.md](VR_GOD_HANDS_PLAN.md))

| Key | Default | Range / values | Unit | Meaning |
|---|---|---|---|---|
| `vr.godHands` | 1 | 0, 1 | | the player's translucent hands in the boat's Free Roam Camera (off on entering it; both grips together turn them, and Link, on and off) |
| `vr.godHands.opacity` | 0.45 | 0.15 .. 0.9 | | how solid they look |
| `vr.godHands.scale` | 1.3 | 0.6 .. 2 | x | their size against a real hand's |
| `vr.godHands.reachLeft` | 60 | 2 .. 60 | m | the left God Hand's grab distance along its palm's ray (Free Roam view scale: about 100 game units a metre) |
| `vr.godHands.reachRight` | 60 | 2 .. 60 | m | the right God Hand's grab distance |
| `vr.godHands.holdDrop` | 40 | 0 .. 150 | units | how far under the God Hand's palm a held character hangs |
| `vr.godHands.holdOut` | 150 | 0 .. 400 | units | how far out from the God Hand, away from your eyes, a held character is (he is the game's size) |
| `vr.godHands.throwScale` | 1.96 | 0.2 .. 2 | x | a released character's speed against the hand's (capped at 2,500 units/s) |
| `vr.godHands.rayPitch` | 30 | 0 .. 60 | degrees | the finger's selecting ray tilted down from the line through the fist (0 before 2026-11-26; 60 is the PS VR2 controller's own pointer); F1 > Cyclos Hands pointing angle |
| `vr.godHands.slapSpeed` | 0.5 | 0.5 .. 3 | m/s | an open hand swung through the boat slaps it at this speed sideways, down or up (1.2 until 2026-11-26); F1 > Slap speed |
| `vr.godHands.slapAcross` | 1 | 0.3 .. 3 | x | ... and at least this times its speed forward or back (a reach forward to point never slaps); F1 > Slap: sideways over forward |
| `vr.godHands.thrustSpeed` | 0.8 | 0.8 .. 4 | m/s | an open hand thrust forward over the boat (or its ray on it) pushes it away at this speed forward from the head; F1 > Thrust speed |
| `vr.godHands.thrustForward` | 0.72 | 0.5 .. 0.98 | | ... with at least this share of its movement forward; F1 > Thrust: forward share |

### Handheld GamePad (`vr.gamepadScreen` handheld; [VR_HANDHELD_GAMEPAD.md](VR_HANDHELD_GAMEPAD.md))

| Key | Default | Range / values | Unit | Meaning |
|---|---|---|---|---|
| `vr.gamepad.enabled` | 1 | 0, 1 | | the handheld GamePad on (with `vr.gamepadScreen` handheld) |
| `vr.gamepad.holster.enabled` | 1 | 0, 1 | | taken from the hips |
| `vr.gamepad.holster.leftOffset` | -0.20,-0.62,0.02 | each -1.2 .. 1.2 | m | the left hip from the head, in the body's frame (x right, y up, z back) |
| `vr.gamepad.holster.rightOffset` | 0.20,-0.62,0.02 | each -1.2 .. 1.2 | m | the right hip |
| `vr.gamepad.holster.height` | 0 | -0.5 .. 0.5 | m | added to both hips' heights |
| `vr.gamepad.holster.rotation` | 20 | -90 .. 90 | degrees | how far the holstered device leans out from upright |
| `vr.gamepad.holster.zoneScale` | 1 | 0.5 .. 1.5 | x | the grab zone's size: the whole body but the back of the shoulders, standing or sitting back |
| `vr.gamepad.holster.reachRadius` | 0.16 | 0.06 .. 0.4 | m | no longer used (the grab zone replaced the hip's radius); kept so older files read |
| `vr.gamepad.holster.pullDistance` | 0.04 | 0.04 .. 0.4 | m | out of the holster once the hand has pulled this far (0.12 until 2026-11-23) |
| `vr.gamepad.holster.sensitivity` | 1 | 0.5 .. 2 | | higher: a shorter pull, and a faster-moving hand still takes it |
| `vr.gamepad.gripOffset` | 0.142,0,0.009 | each -0.3 .. 0.3 | m | the screen's centre from the holding hand (left hand; mirrored for the right): the open hand's palm on the slab's near end |
| `vr.gamepad.gripRotation` | 0 | -90 .. 90 | degrees | the screen tilted back (+) from facing the eyes squarely; it always faces the head, upright to the view |
| `vr.gamepad.scale` | 1.25 | 0.6 .. 1.6 | x | the device's size (1 until 2026-11-26: the owner, "make the tablet about 25% larger"); F1 > Handheld size |
| `vr.gamepad.touch.enabled` | 1 | 0, 1 | | the other hand's fingertip touches the screen |
| `vr.gamepad.touch.sensitivity` | 1 | 0.5 .. 2 | | higher: the touch starts and lets go further from the screen |
| `vr.gamepad.touch.fingertip` | 0,-0.025,-0.085 | each -0.2 .. 0.2 | m | the controller-estimated fingertip from the touching controller's grip (x right, y up, z back; mirrored for the left hand) |
| `vr.gamepad.touch.fingerRadius` | 0.006 | 0 .. 0.03 | m | the fingertip's size: its surface touches |
| `vr.gamepad.touch.contact` | 0 | -0.01 .. 0.03 | m | the finger's surface this near the screen touches |
| `vr.gamepad.touch.offset` | 0,0,0 | each -0.05 .. 0.05 | m | where the touch lands moved across the screen (x right, y up) and nearer (z): to line it up with the finger seen |
| `vr.gamepad.returnDistance` | 0.14 | 0.06 .. 0.4 | m | no longer used (it goes back on the body with the grip, 2026-11-23); kept so older files read |
| `vr.gamepad.haptics` | 1 | 0, 1 | | vibration when it is reached, taken, touched and put back |

## Camera (menu scenes, cutscenes)

| Key | Default | Range | Unit | Meaning |
|---|---|---|---|---|
| `vr.menuZoomOut` | 3 | 1 .. 4 | x | title and file select: the game's camera this much farther from what it frames, their layouts this much smaller |
| `vr.cutsceneZoomOut` | 1 | 1 .. 3 | x | cutscenes: the game's camera this much farther from what it frames |
| `vr.cutsceneFollow` | 1 | 0, 1 | | cutscenes: the game's camera with your head's rotation and movement, up to 0.5 m from where it began (0: a flat, head-locked picture) |

The gameplay camera (your head at Link's eyes) has no zoom setting.

## Body, comfort and locomotion

| Key | Default | Range / values | Unit | Meaning |
|---|---|---|---|---|
| `vr.heightOffset` | 0 | -1 .. 1 | m | added to your calibrated eye height (seated play: raise it) |
| `vr.unitsPerMetre` | 100 | 40 .. 250 | game units / m | world scale when `vr.matchLinkBody` is off (the launcher's and Settings > VR's World scale slider: moving it sets this and turns the match off) |
| `vr.matchLinkBody` | 0 | 0 / 1 | | world scale = Link's arm / `vr.realArmLength` (docs/VR_ARM_ANIMATION.md); not with `vr.trueSize` |
| `vr.trueSize` | 1 | 0 / 1 | | with `vr.hideBody`, `vr.hideArms` and `vr.bodyIk`, set by the one Body dropdown (launcher Camera, F1 > VR): Body off (body and arms hidden, only your hands, the view at the Height's eyes; the default), Toon Link VRIK (his own body, the body IK, the view at his eyes), Real VRIK (`vr.trueSize` 1: a person's proportions, the view at its eyes, in his world at `vr.unitsPerMetre`; the same at every height) (docs/VR_BODY_IK.md "Your size") |
| `vr.trueHeight` | 0 | 0 / 1 | | Height (Body off, Real VRIK): 1 True Height, your actual height (`vr.bodyStature`, measured); 0 Manual, `vr.bodyHeight` |
| `vr.bodyHeight` | 1.22 | 0.8 .. 2.3 | m | the Manual height (1.22 m: Link's own) |
| `vr.playerHeight` | 1.70 | 1.0 .. 2.3 | m | no longer used by True size (its size is `vr.bodyStature`, measured) |
| `vr.bodyStature` | 0 | 0 .. 2.3 | m | True Height: your actual height, measured in the game (arms held straight out; again any time); 0 until then (an average adult's, 1.71 m) |
| `vr.maxHeadOffset` | 1.0 | 0.05 .. 2 | m | how far you may lean or walk from Link before the view stops (walls stop it sooner) |
| `vr.eyeForward` | 0 | -0.3 .. 0.3 | m | first person: the view in front of (+) or behind (-) Link's eyes (the game's eye point) |
| `vr.roomScale` | 1 | 0, 1 | | first person: leaning or walking in your play space moves Link with you, his body under the view (while he stands or walks on the ground) |
| `vr.startThirdPerson` | 0 | 0, 1 | | normal play starts in the third-person view (the right stick click toggles) |
| `vr.hudInset` | 0.3 | 0.15 .. 1 | | normal play: the game's edge HUD this share of the way from the view's centre to the edges (docs/VR_HUD.md) |
| `vr.hudSize` | 0.5 | 0.2 .. 1.5 | | normal play: the game's edge HUD at this share of its size |
| `vr.shieldOffsetX`, `vr.shieldOffsetY`, `vr.shieldOffsetZ` | 0, 0, -0.13 | -0.4 .. 0.4 | m | the shield moved in the off-hand controller's grip space from its place (+x right, +y up, +z towards you); right-handed play only |
| `vr.stickOffsetX`, `vr.stickOffsetY`, `vr.stickOffsetZ` | 0.03, 0, 0.10 | -0.3 .. 0.3 | m | a picked-up weapon (the stick) moved in the controller's grip space from its handle at the hand (+x right, +z towards you); right-handed play only |
| `vr.swordWristStraight` | 1 | 0 .. 1 | | the sword hand's wrist in line with the forearm (1) or as the controller holds the sword (0) |
| `vr.swingAcrossDistance` | 0.12 | 0.05 .. 0.6 | m | a side slice attacks once the hand has carried this far across |
| `vr.swingDownDistance` | 0.15 | 0.05 .. 0.6 | m | a chop attacks once the hand has carried this far down (`vr.swingFullDistance` and `vr.swingFullDegrees` are no longer used) |
| `vr.armHearts` | 1 | 0, 1 | | the wrist HUD's hearts on top of the left wrist ([VR_WRIST_HUD.md](VR_WRIST_HUD.md)) |
| `vr.wristItems` | 1 | 0, 1 | | its item buttons (X, Y, R) under the left wrist |
| `vr.wristRupees` | 1 | 0, 1 | | its rupees on top of the right wrist |
| `vr.wristHudAlong` | 0.07 | -0.05 .. 0.2 | m | the panels' place from the controller's grip towards the elbow |
| `vr.wristHudLift` | 0.035 | 0 .. 0.1 | m | and off the wrist's axis |
| `vr.wristHudScale` | 1 | 0.5 .. 2 | | their size |
| `vr.turn` | smooth | snap, smooth | | right-stick turning |
| `vr.snapDegrees` | 30 | 10 .. 90 | degrees | snap turn |
| `vr.smoothDegreesPerSecond` | 120 | 20 .. 360 | degrees/s | smooth turn at full stick |
| `vr.moveDirection` | head | head, hand | | left stick forward: where you look / where the left controller points |
| `vr.moveSpeed` | 1 | 0.2 .. 1 | x | left stick scale |
| `vr.stickDeadZone` | 0.15 | 0 .. 0.6 | | radial dead zone of both sticks |
| `vr.batonHands` | on | | | conducting with the Wind Waker, the hands play it too: the left the notes, the right the beat ([VR_WIND_WAKER.md](VR_WIND_WAKER.md)) |
| `vr.batonHandReach` | 0.12 | 0.05 .. 0.4 | m | how far a hand is held out from where it was when conducting began for a direction (held until within 60 % of it) |
| `vr.showBody` | 0 | 0, 1 | | show Link's head in first person |
| `vr.posture` | standing | standing, seated | | recorded only (no effect yet; use the height offset) |

Recentring: both stick clicks held 0.6 s, the settings overlay's Recentre button, or automatically at each stage
change.

## Hands, sword, arms

| Key | Default | Range | Unit | Meaning |
|---|---|---|---|---|
| `vr.leftHanded` | 0 | 0, 1 | | the sword in the left hand |
| `vr.armIK` | 1 | 0, 1 | | Link's arms follow the controllers |
| `vr.detachedArms` | 1 | 0, 1 | | Detached Arms: the hands reach where the controllers are even beyond Link's shoulders' reach (the arm moves out from the shoulder), the wrists turn as far as the controllers; at once, also while playing ([VR_ARM_ANIMATION.md](VR_ARM_ANIMATION.md)) |
| `vr.realArmLength` | 0.6 | 0.3 .. 1 | m | your shoulder-to-hand length (scales your reach to Link's) |
| `vr.trackedSword` | 1 | 0, 1 | | the sword drawn at the sword hand's controller |
| `vr.physicalSword` | 1 | 0, 1 | | while the sword hand swings, the blade hits and cuts along its tracked path without Link's attack animation (TPVR's physical sword); full swings still attack |
| `vr.swordImpactHaptics` | 1 | 0, 1 | | sword hits' haptics by how fast the blade moved where it struck (35% to 100% of `vr.hapticStrength`, full at 15 m/s); a deflected hit a sharp pulse; off: one pulse per hit ([VR_SWORD_COMBAT_PLAN.md](VR_SWORD_COMBAT_PLAN.md)) |
| `vr.physicalSwordSpeed` | 4.5 | 0 .. 15 | m/s | how fast the blade must move, three quarters of the way to its tip, for a swing: with `vr.swordPlayerOnly`, a real swing is this fast and goes `vr.swordSwingDistance` (light movements of the hand do not count); without it, this speed alone arms the physical sword |
| `vr.swordSwingDistance` | 0.3 | 0.05 .. 1 | m | with `vr.swordPlayerOnly`: how far that point must travel at that speed before a swing counts (its hits); about 27 degrees of arc |
| `vr.swordVoiceSpeed` | 7 | 0 .. 20 | m/s | with `vr.swordPlayerOnly`: how fast that point must get in a real swing before Link yells, once a swing (Settings > VR > Sword and items: "Swing speed for Link's yell"). A gentle real swing cuts without a yell. 0: he yells on every real swing |
| `vr.swordPlayerOnly` | 1 | 0, 1 | | first person with the sword: every swing is your blade's own attack (it cuts where it goes, locked on too, a fast back-and-forth hits again); no swing plays Link's attack animations. B attacks, A parries (the finishing cut started by your swing) and the spin attack stay on their buttons; 0: full swings play the game's attacks as before |
| `vr.swordStrongHitSpeed` | 10 | 0 .. 12 | m/s | a physical-sword hit at least this fast (where it struck, three quarters down the blade) has a finishing cut's power, twice the normal cut's; 0: off |
| `vr.swordDebug` | 0 | 0, 1 | | (diagnostics) once a second, the sword's measured motion in the log |
| `vr.itemWheel` | 1 | 0, 1 | | the item wheel: the sword hand's trigger or the shield hand's grip over its shoulder opens it; the item goes on a button ([VR_ITEM_WHEEL.md](VR_ITEM_WHEEL.md)) |
| `vr.itemWheelButton` | x | x, y, r | | the item button the wheel puts its choice on |
| `vr.itemWheelHand` | 1 | 0, 1 | | choose by moving the hand that opened it onto the item, take it by letting go; 0: the right stick chooses, as before |
| `vr.shoulderItemWheel` | 0 | 0, 1 | | the shield hand's grip over its shoulder: 0 takes out the last used item; 1 opens the item wheel, as before 2026-11-22 |
| `vr.itemWheelDistance` | 0.35 | 0.25 .. 0.8 | m | choosing by hand: how far ahead of the eyes the wheel opens (its size goes with it) |
| `vr.bodyFollowDegrees` | 30 | 10 .. 90 | degrees | standing still in first person, Link turns to face where you look once your head has turned this far from his body; he turns until within 5 degrees ([VR_BODY_FOLLOW.md](VR_BODY_FOLLOW.md)) |
| `vr.gripOffsetX/Y/Z` | 0, 0, -0.04 | -0.3 .. 0.3 | m | the sword's root in the controller's grip |
| `vr.gripPitchDegrees` | -40 | -90 .. 90 | degrees | the sword's tilt from the grip |
| `vr.bladeLength` | 0.85 | 0.3 .. 1.5 | m | blade length for swing detection |
| `vr.swingStartSpeed` | 2.6 | 0.5 .. 10 | m/s | tip speed that starts a swing |
| `vr.swingEndSpeed` | 1.2 | 0.2 .. 8 | m/s | tip speed that ends it (below the start speed) |
| `vr.swingMinTime` | 0.05 | 0 .. 0.3 | s | time above the start speed before it counts |
| `vr.swingCooldown` | 0.25 | 0 .. 1.5 | s | before the next swing may start |
| `vr.hapticStrength` | 0.6 | 0 .. 1 | | vibration on hits |

Button bindings (`vr.bind.*`): [VR_CONTROL_MAPPING.md](VR_CONTROL_MAPPING.md).

## Headset and performance

| Key | Default | Range | Unit | Meaning |
|---|---|---|---|---|
| `vr.refreshRate` | 90 | 0 .. 240 | Hz | ask the headset for this rate where the runtime lets applications choose (`XR_FB_display_refresh_rate`); 0 = the runtime's choice |
| `vr.renderScale` | 1 (0.70 on a Quest, 0.65 on other standalone headsets) | 0.5 .. 2 | x | the headset resolution: the eye pictures' size relative to the runtime's recommended eye image (see "Headset resolution") |
| `vr.desktopView` | left | left, right, both, off, leftDominant, rightDominant | | the desktop window's VR View while the headset plays (PC; SteamVR's choices): the left eye, the right eye, both side by side, nothing (a black window), or both eyes blended into one wider picture, the left or right eye dominant; the headset's picture is unchanged |
| `vr.desktopViewFill` | off | on, off | | the desktop window's eye picture fills the window, its edges cropped, instead of the whole picture with black bars |
| `vr.nearHeadCorrection` | off | off, basic, full | | no menu entry; felt worse on than off in a headset: near things moved to where the eyes will be, when the game draws fewer frames than the headset shows (docs/VR_NEAR_HEAD_CORRECTION.md) |
| `vr.foveation` | off (low on a Quest, medium on Steam Frame - Native) | off, low, medium, high | | foveated rendering: the edges of each eye drawn at less detail on GPUs that support it (docs/VR_FOVEATION.md); applies at once |
| `vr.foveationWholeField` | off | on, off | | Quest 3 and 3S: foveation's rings measured on the headset's whole field, so less of a narrowed picture is in blocks (docs/VR_FOVEATION.md); at the next start |
| `vr.sharpTextures` | off (on on a Quest 3 or 3S) | on, off | | Quest 3 and 3S: texture detail for the enlarged picture (docs/VR_UPSCALING.md); at the next start |
| `vr.drawDistance` | 1.0 (0.7 on a Quest) | 0.4 .. 1.0 | | the share of the game's culling distance things are drawn to (docs/VR_PERFORMANCE.md "Draw distance"); applies at once |
| `vr.lensFlare` | 1 (0 on a Quest) | 0, 1 | | the sun's lens flare in the headset (docs/VR_PERFORMANCE.md "Expensive effects"); applies at once |
| `vr.autoFrameRate` | 1 | 0, 1 | | frame interpolation on (120 fps, paced) for the session when it is off; not saved |
| `vr.debugCollision` | 0 | 0, 1 | | reserved (the collision visualisation is not implemented) |

The game's own graphics keys the launcher also shows: `resScale` (internal resolution 1, 1.5, 2, 3), `fxaa`, `aniso`,
`perfOverlay` (the performance overlay).

## Headset resolution (`vr.renderScale`, 2026-11-08)

The eye pictures are drawn at the runtime's recommended eye image size times `vr.renderScale` (the VR tab's
"Headset resolution"; the launcher's slider), not at the internal resolution: `[vr] headset resolution 100% of the
runtime's 3400x3468: eye pictures 3400x3468` at the session's start.

- **PC VR** (default 1): the headset's images are that size too, so the picture is copied 1:1, no stretch either way
  (before: 1280x720 times the internal resolution and an aspect stretch, e.g. 3840x2771 resampled into 3400x3468).
  Above 1 the picture is shrunk into the images (smoother edges, more GPU); below 1 it costs less.
- **Standalone headsets** (Quest, Steam Frame; default 0.65, the user's choice: 1092x1144 on a Quest 3, 1.4x the
  pixels the 0.75x internal resolution drew, sharper for some GPU time; format 18 moves format 17's 0.55 to it): the headset's images keep the runtime's size and the smaller picture is upscaled into them (Quest
  Super Resolution at the picture's own size, docs/VR_UPSCALING.md; SGSR1).
- Quick choices beside the slider (2026-11-09; `vr::kHeadsetResolutionPresets`): 0.65x, 0.70x, 0.75x and 1.00x on a
  standalone headset (Quest 3: 1092x1144, 1176x1232, 1260x1320, 1680x1760), 0.75x to 1.50x on a PC. The slider
  keeps the value to 0.05 steps (`snap_headset_resolution`), so a controller's drag lands on one.
- How (`gfx/vulkan/surfaces.cpp` `latch_headset_resolution`): with each eye's own projection the screen targets' aspect
  factors become the picture's size over the game's 1280x720 at the internal resolution. The internal resolution still
  sizes what is not screen-shaped (shadow maps, the light atlas); dynamic resolution still lowers the picture. With the
  shared projection (`WWHD_VR_EYE_PROJECTION=shared`) or `WWHD_VR_HEADSET_RES=0` the pictures follow the internal
  resolution as before.
- Settings format 17: a standalone headset's saved `vr.renderScale` (which sized only its images) goes to the new
  default (format 18: and a saved 0.55, format 17's default, to 0.65); a PC's is kept (its images keep their size, the pictures now match them).
- Applies at the next VR start. Not yet seen in a headset.
