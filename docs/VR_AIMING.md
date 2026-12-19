# VR aiming: the bow, hookshot, boomerang and grappling hook

## How the game aims them (decomp: `d_camera_subject.cpp`, `d_a_player_main_*.cpp`)

- **The camera aims, not Link's hand.** Each of these items aims from the first-person subject camera.
  `dCamera_c::CalcSubjectAngle` (02506964) gives that camera's pitch and yaw from the right stick (and the GamePad's
  gyro):
  - the yaw is Link's (work `m3BA`) plus `yawMax` × the yaw input (`m384`);
  - the pitch is `pitchMax` × the pitch input (`m388`);
  - both inputs are held in −1..1, so the item's own limits hold.
- **The game's sight** (`daPy_sightPacket_c` at Link +0x58E8) is where that camera's aim lands:
  - shown (+4);
  - locked (+5): the game takes what it aims at, such as a hookshot target or a grappling point;
  - its point (+8).
  Projectiles and the checks on them follow from the camera's aim and the sight.
- **The procedures while aiming**, measured on the desktop (all in `mods::camera_mouse::aiming_item`):

  | item | procedure while aiming |
  |---|---|
  | hookshot | 0x83 |
  | Hero's Bow | 0x94 |
  | boomerang | 0x80 |
  | grappling hook | 0x76 (0x7E after it is thrown, not aiming) |

- **Measured conventions** (`WWHD_VR_TRACE_AIM=1`):
  - the yaw output is the view's heading (game convention, 0 along +Z), and Link's body turns to follow it;
  - the pitch output is the negative of the view's elevation: the stick's −1 input gave −12743, a view 70° up.

## In the sword hand

All four are already drawn in the sword hand by the held-item code (`docs/VR_HELD_ITEMS.md`):
- what is in `mpEquipItemModel` is measured in the game's hand once per step (`measure_held`);
- it is moved rigidly to the dominant hand's posed joint on every draw pass (`link_draw_begin`), placed at an absolute
  target, so every pass agrees;
- that is the fix for the sword's and the telescope's earlier flicker: one writer, one mapping, one measurement per
  step.

Nothing new writes these models, so the four items use the same attachment, hand choice (`dominant_side`,
`vr.leftHanded`) and lifecycle as the sword.

## Now: aiming by pointing (`mods/vr_hooks.cpp`, `vr_game.cpp` `subject_angle`)

- **The hook.** `hook_02506964` runs the game's `CalcSubjectAngle`, then replaces its pitch and yaw while:
  - VR runs, in first person (third person aims with the sticks, as on the GamePad);
  - Link is in an aiming procedure;
  - the sword hand's controller is tracked.
  Not tracked, the game's own aim stays.
- **The direction** is the sword hand's controller aim pose, forward (−Z), turned into the game world with the
  mapping the arms use (`to_game_dir(g_map, ...)`).
- **The angles:** `vr_camera.h` `pointing_aim` turns it into the game's angles. The pitch is held within the item's
  own limit, read back from the game's own result over its pitch input.
- **The game's aim state follows.** The pitch input is set to match and the yaw input to 0, so leaving the aim or
  losing tracking carries on from where the controller pointed, without a snap.
- **Everything after is the game's:** the sight, its lock, the projectile (arrow, hook, boomerang, grapple), range,
  collision, ammunition and target checks. The camera's view only aims; the headset still draws what the head sees.

## The red laser (`vr_laser.h`, `vr_laser.cpp`, `vulkan/vr_vulkan.cpp`, `openxr_session.cpp`)

- **Two OpenXR quad layers:**
  - a beam 4 mm wide from the item to its end point, turned about its own line to face the head;
  - a dot at the end point, sized by its distance so it stays the same size in view.
- **Their picture** is one small image (96×32, drawn once): the beam's strip, a bright red dot with a white core,
  and a dim red dot. It sits in a swapchain of its own (`kLaser`) and is blended by its alpha, as the wrist HUD's
  panels are. No render pass of the game's draws it.
- **Its start** is the sword hand's aim pose, moved forward by the item's muzzle offset:

  | item | muzzle offset |
  |---|---|
  | hookshot | 14 cm |
  | bow | 4 cm |
  | boomerang | 8 cm |
  | grappling hook | 6 cm |

- **Its line** is the aim's own, every frame (2026-12-17): the hookshot's barrel and the bow's arrow as drawn
  (`hook_laser_drawn`, `bow_laser_drawn`), the claw hook's and boomerang's hand, the way the game shoots. Drawn to the
  sight point itself, which the game moves 30 times a second, the claw hook's and boomerang's ghosted as the view turned
  with the stick. The bow's ghosted because the bow itself turned against the hand: it was placed at every draw from the
  controller as it is now, in a hand posed from the controller at the step, and the frame's correction turned both by the
  turn since the step, so part of it counted twice: 0.6 degrees a frame at 120 degrees a second, 15 cm at the laser's
  end and a few millimetres at the arrow's. The bow is placed from the step's controller sample now (`g_lag`, as the hand
  is). The log says how steady the line is against the hand (`[vr] bow laser`: about 0) and that each of the headset's
  frames had its own laser (`[vr] aiming laser in the headset's frames`).
- **How far it goes** is the game's sight point along that line, when the game shows its sight:
  - the dot is bright when the sight is locked (the game takes the target) and dim otherwise;
  - with no sight shown, the beam runs 15 m along the controller and the dot is dim.
  - Since the camera aims from Link's eye along the controller's direction, the beam converges a little from the hand
    onto the point the game will actually hit.
- **It shows** only in VR first person, while one of the four aims, with the sword hand tracked and no GamePad menu
  open. The log says `[vr] aiming laser shown` / `hidden`. It is updated after each pad read on the game thread, and
  the render thread draws whatever was set last.
- **`vr.aimLaser`** (on by default) turns it off. It is in the launcher ("Sword and arms": Aiming laser) and in
  F1 > VR.

**In the desktop window** (2026-11-26): the laser's quads are drawn into the window's picture too, as the headset shows
them (`vr_laser_draw.cpp`, from `vrvk::laser_quads`; docs/VR_GOD_HANDS_PLAN.md "The rays in the desktop window"): before,
the window never had them, the compositor laying them over the eyes' pictures only.

## Used again while held (2026-10-31)

After one use, Link holds the grappling hook without aiming. Its trigger only became the hook's button while he aimed, so it could not be fired again (reported in the headset). The boomerang had the same problem after its catch.

Now the trigger presses the hook's own item button while Link holds it standing or walking (actions 4 to 7), as it does for the held boomerang and Deku Leaf (`vr_game.cpp`, the aimed items' trigger block). That lasts until he puts it away or takes out another item. While he hangs on or swings from the rope, the trigger stays as before.

## Used again after a roll (2026-11-22)

Reported: after a roll, the hookshot, the grappling hook and perhaps the boomerang stayed in Link's hand but could not be used, as the bow couldn't before its fix (2026-11-14). The hookshot's trigger reached the game only while he aimed, and a roll leaves the aim. A pull during the roll was also lost: the game takes no press then, and a held trigger never gives it a fresh one.

Now, the same way as the bow (`vr_sword.h` `trigger_raises_item`, `taps_to_raise`):

- The hookshot and the grappling hook take their trigger while in his hand standing, walking, locked on or rolling (actions 4 to 9 and `PROC_FRONT_ROLL` 0x1E). The boomerang does always, as before.
- Out of the aim, a held trigger taps the item's button on alternate steps until the game raises it, then holds it. The hookshot fires and the boomerang is thrown on the release, as before.
- The log says when it starts ("[vr] item 0x2F: its trigger out of the aim ...") and when the game aims again ("raised again"). A pull with one of these items in hand during any other action is logged once per action ("... a trigger pulled in action 0x.., not given to it"), so a case still missed shows in the log.

Not yet tried in the headset.

## Lock-on with the grappling hook (2026-10-31)

The left trigger fires the grappling hook, and it is also where lock-on (ZL) normally is, so the hook could not be used with lock-on. While the hook is in hand (aimed, or held standing, walking or locked on: actions 4 to 9), the physical right trigger presses ZL. Lock-on works as the game's own, and the left trigger still fires the hook at what is locked on. In left-handed play that trigger is the off hand's binding, so it is still the physical right trigger. Asked for in the headset; not yet tried there.

## Turning while holding the hookshot or grappling hook (2026-10-31)

While either one is out, Link is in an aiming action, and the right stick was passed to the game's aim. So he could not turn (reported in the headset). His tracked hand aims these anyway (`subject_angle` overrides the stick's aim). Now in first person, with that hand tracked, the right stick turns the view and Link with it, snap or smooth, as it does without an item, and the pointing aim follows the turn. The bow and the boomerang are unchanged.

## The arrow along the bow (2026-11-03)

The game keeps the arrow on Link's left hand (`daArrow_c::setKeepMatrix`, 0205244C): that hand holds the bow there, and
the arrow rests at it (the model's origin is the nock, +Z the way it flies: a stuck arrow's model sits 50 units behind
where it hit). In VR the bow is in the right hand and the left
draws, so the arrow stood out of the drawing hand at that hand's angle, neither flush nor parallel with the bow
(reported with a video). Now, each drawn frame (`vr_game.cpp` `frame_correct_pose`, with the hands as drawn that pass):
- the arrow lies along the line from the drawing hand through the bow hand, its nock at the drawing hand, so it slides
  through the bow as the hand draws back (`kArrowLength`, an estimate of 60 units);
- its head stays at least `kHeadPastBow` (5 units) past the bow hand when the hands are further apart than the arrow;
- its roll follows the bow hand;
- the aim, the shot and the laser follow the same line (`g_bowLine`, read by `bow_aim`).
The string is drawn as soon as the arrow is on (vr_bow.h), as before.

## Fire, ice and light arrows (audit, 2026-11-20)

Asked for: "make sure all arrows have the same settings in VR first person as the normal arrow". Checked against the
decompilation (`d_a_arrow.cpp`, `d_a_player_main` bow code) and the VR code:

| What | Normal arrow | Fire, ice, light | Result |
|---|---|---|---|
| The actor | `daArrow_c`, `fpcNm_ARROW_e` (0x1D8) | the same class and name; only `mArrowType` (1 fire, 2 ice, 3 light) differs | same |
| The bow recognised | item 0x27 | 0x35 (with fire and ice), 0x36 (with light): `bow_in_hand`, `bow_item` | same |
| The aim and the laser (`bow_aim`) | along the arrow drawn between the hands | the arrow read from Link's kept item each frame | same |
| The arrow drawn along the bow (`frame_correct`, `g_bowLine`) | its model moved rigidly onto the line | matched by the kept arrow's model pointer, any model (light arrows use `ARROWGLITTER`) | same |
| The shot (`arrow_kept`) | the angles from the drawn line | the same: the game flies every type at 200 units a step along its angles | same |
| Dropping an arrow (`arrow_fall_step`) | by its actor name | the same name | same |
| **Changing the arrow type** | — | the game's Swap Modes, its R (this port's **ZR**) while the bow is aimed: `changeArrowType` | **was missing in first person: fixed** |
| **The glow on the arrow** (`ARROW_LIGHTEFF`) | none | placed from the arrow's own matrix (`+0x7CC`) plus 62 units | **was beside the arrow: fixed 2026-11-30** |

- **Changing the arrow type.** ZR is right stick down in first person. It was taken off while any item was aimed (so the
  stick could not make Link crouch mid-aim), which also took away the only way to change arrows. With the bow aimed
  it now stays: push the right stick down to go through normal, fire, ice and light (the game skips those you don't
  have or lack the magic for). In third person the left grip already gave ZR. The log says `[vr] bow: right stick
  down: Swap Modes`. On the boat too, with the bow aimed (2026-11-26: it was the camera's there, and the
  arrows could not be changed). The game's boat bow (procedure 0x8D, `0243333C`) runs the same arrow code as the land's
  (`023EB208`: Link's trigger flag `+0x690D` bit `0x40`, its R, calls the next-type function `0205578C`), so ZR works
  the same. Sailing without the bow, the right stick stays the camera's.
- **The right trigger too (2026-11-20, asked for).** With no arrow on the bow the triggers shoot nothing, so there the
  right controller's trigger is ZR as well: it sets the type of the next arrow (`changeArrowTypeNotReady`). With an
  arrow on the bow it still shoots; right stick down changes that arrow. Logged: `[vr] bow: the right trigger, no arrow
  on the bow: Swap Modes`.
- **Changing it replaces the arrow.** The game deletes the arrow on the bow and makes a new one
  (`fopAcM_fastCreate(fpcNm_ARROW_e)`). Everything above reads the arrow from Link's kept item each frame, so it follows
  the new one at the next frame.
- **The glow** (2026-11-30, reported: "the fire and ice animations on the arrow appears off to the left and not on the
  top of the arrow head"). The effect is its own actor. Its model (`02056EB8`), its sparks and its light (`020570BC`) all
  come from the matrix the arrow keeps at `+0x7CC`, a copy of its base at Link's game hand; VR moved only the arrow's
  drawn joints. `hooks_arrow.cpp` (`tools/recomp/hooks_arrow.txt`, the game code regenerated):
  - each step, right after the game's copy (`02053D60`), the matrix is the arrow's as VR has it, from his hands as posed
    that step, not the line last drawn, so it does not trail on a moving boat (`arrow_glow_base`, `arrow_on_bow`);
  - the first step of flight copies the game's base once more (`02054118`): the same again (`arrow_glow_shot`);
  - each pass the model is placed on the arrow as drawn that pass (`frame_correct_pose`).
  Land (0x94) and boat (0x8D) bows use the same arrow, effect and code. The sparks follow at the game's steps.

## Tested

- `vr_test`: `test_pointing_aim` (the measured conventions, the pitch limit, bad directions) and `test_laser` (the
  beam's pose, length and facing, looking along it, the dot's facing and size, degenerate cases).
- Desktop, not in VR (`WWHD_VR_TEST_KEY` puts each item on X, X aims, X again uses it):
  - all four aim in the procedures above;
  - the hookshot fires and the grappling hook is thrown;
  - nothing changes outside VR (the override runs only in VR).
- The whole suite passes.

## Still to check in the headset

- The items in the sword hand, steady while pointing, turning and walking (the held-item code's, unchanged).
- Aiming where the controller points, for each item:
  - the arrow, the hook, the boomerang and the grappling hook landing at the dot;
  - Link's body turning with a sideways aim.
- **The laser:** steady in both eyes, the right length, the dot bright on a valid target.
  - The beam is placed from the controller's pose at the last pad read; the item is drawn from the posed hand. So a
    fast swing may show the beam a little ahead of the drawn item.
- Left-handed play, tracking loss while aiming, and the grappling hook after its throw (0x7E: the game's aim, no
  laser).

## The hookshot's tip in the hand (2026-11-03)

Link's draw sets the hookshot's tip (the barrel's end, joint 4 of the held model) to the hookshot actor's top matrix
(`daPy_lk_c::draw`: `setAnmMtx(HOOKSHOT_JNT_HSHOTTIP, hookshot->getMtxTop())`), after VR moved the held model to the
tracked hand. That matrix comes from the game's own hand, where the aiming animation holds it in front of the view, so
the barrel stayed low in the view while the hand moved (reported with a video: the hookshot arm stuck in place). Now
(`vr_game.cpp` `hookshot_tip_begin` / `hookshot_tip_end`, around Link's draw): before the draw the tip's place against
the model's root is taken as the game calculated them, and whether the actor's top is in the barrel (within 50 units of
the tip's rest); after the draw a resting tip is put back rigid with the hookshot in the hand. A fired hook keeps the
game's tip (the flying hook). `[vr] hookshot:` logs which, with the distance.

## Taking the string with the grip (2026-11-03)

As another VR game does (asked for with a comparison video): the arrow hand's grip squeezed at the bow (within
`kNockMetres`) takes the string and puts the arrow on; letting go of it once drawn back (the hands `kFireDrawMetres`,
0.32 m, apart) shoots. Let go before that, the arrow is dropped (asked for in the headset): it falls out of the
hand. The game shoots it as any arrow; from the next step, for at most 1.5 s and only while it is still that arrow, its
speed is set (an arrow in flight only moves by its speed): 1.5 units a step along the bow and falling from rest, 2.5
units a step faster each step (`arrow_fall_step`). Shot straight down at the game's speed instead, it went into the
ground like a shot (reported). Either trigger
still shoots as before (`vr_bow.h`, `vr_test`).

## Moving while aiming (2026-11-03, being looked into)

HD's first-person aims move Link with the left stick (`procBowSubject`: `setSpeedAndAngleAtn`, `lk_aimSpeedBoost`),
and VR passes the left stick on while aiming, yet he did not move in the headset (comparison video). `[vr] aiming and
moving:` logs, once a second while aiming with the stick pushed, what the game is given and his speed, to find where it
is lost.
At 20 units the resting hook read 21.9 on alternate draws and was handed back to the game's hand every other draw
(reported: "disconnected from the player's hand"); fired, it is 100 units and more out at once.

## Turning with the bow out (2026-11-03)

The right stick turns the view and Link while the bow is out in first person, as it does with the hookshot and the
grappling hook (`aimByHand`): the bow aims along its arrow, between the hands, not with the stick (asked for).

## One dot, not two (2026-11-03)

With the red laser on (`vr.aimLaser`) the game's own aiming sight is not drawn (`sight_scale` 0): the laser's dot is at
the sight's own point and bright on a valid target, and the two dots showed side by side with the hookshot (reported).
With the laser off the sight is drawn at 1/16 as before.

## An easier draw, and the string following the hand (2026-11-03)

Asked for in the headset ("easier to shoot ... the string follow the player's hand"):
- **Shot after a shorter pull:** letting go shoots once the hand has pulled `kMinPullMetres` (8 cm) back from where it
  took the string, or with the hands `kFireDrawMetres` (0.25 m, was 0.32) apart; less, the arrow is dropped
  (`vr_bow.h`, `vr_test`).
- **The string at the hand:** the bow model's joint the string bends at is found once, in the game's own drawn pose,
  as the joint nearest his drawing hand (`measure_held`, within 25 units; `[vr] bow: its string is joint N of M`
  logs it). Each pass while the arrow is on, that joint is put at the drawing hand as drawn (`frame_correct_pose`),
  so the string comes back with the hand instead of the game's fixed full draw. Not yet tried in the headset: the
  joint chosen is the log's to confirm.
- **After the first test:** the string joint was not found (no log line), so the string still went from relaxed to
  the game's full draw at once. The search now looks within 40 units and logs the bow's joints against both hands of
  the drawn pose once (or why it did not look), to find it. The draw is measured from the controllers themselves:
  Link's shorter, reach-clamped arms made a pull look short and dropped arrows that were pulled.
- **The search never ran:** it waited for the drawn pose's hands of the same step, which are taken after the bow is
  measured, so they were never fresh there (`[vr] bow: its string not looked for yet ... not taken this step`). It now
  uses the hands as last taken, a step old.
- **Both halves of the string:** found in the headset, the Hero's Bow has 12 joints and its string two, its top and
  bottom halves (6 and 11, each about 27 units from the drawing hand in the drawn pose). With only the top moved the
  bottom stayed straight (reported); both are now moved to the hand (a second joint within 3 units of the nearest's
  distance is the other half).

## Aiming and moving with the bow: the arms no longer lock to the animation (2026-11-04)

Reported with a video: moving around with the bow out, after a couple of shots the shots stopped, Link would not move and
the aim no longer followed the hands ("frozen and I can't aim"); the video shows the game's own bow pose, the arms not at
the controllers. The arms took the animation while Link faced more than 100 degrees from the head (a rule for walking
backwards, gone since 2026-12-17), and while aiming the game turns him to the aim, which for the bow is the line between his hands
(`bow_aim`). Turned away, the arms took the animation, the aim came from the animation's hands and kept him turned: a
lock until the bow was put away.
- While aiming an item (`aiming_item`: the bow standing or moving, the hookshot, boomerang, grappling hook) the arms
  always follow the controllers, as with the Deku Leaf.
- The line between the hands pointing back from the bow (the drawing hand past the bow hand) is not the aim: the bow
  hand's own pointing is used instead, so the aim never turns him round to face behind you.
Not yet tried in the headset.

## Moving while aiming: VR moves Link (2026-11-04)

Reported with videos (the bow and the hookshot): with an item aimed, Link stayed where he was. The game's own aims walk
him slowly or not at all (`[vr] aiming and moving:` measured the grappling hook's aim, action 0x76, at 0.00 a step with
the stick pushed, and another aim at 3.2, against about 17 running). Now, while aiming any item in first person
(`aiming_item`), VR moves him the stick's way from where the head looks, by the same slide as walking backwards
(`back_slide`): at a full push his running speed (`mMaxNormalSpeed`), walls checked from his eyes, the game given no
left stick (its aim keeps him facing where the hand aims). `[vr] moving while aiming:` logs when it starts and ends.
Not yet tried in the headset.

## The bow's turn in the hand (2026-11-04)

Reported with a video (bow test 1): the bow "twisting around into the wrong position at certain times when you move or
aim": upright in some frames, flat or sideways in others. In the hand the game holds it in (his left), the bow was left
on the game's own attachment, which is that of the action playing: upright while aiming (0x94), flat or sideways while
walking with it or standing. With the hand on the controller, the bow turned in it as the actions changed.
Now its place in the hand (turn and position, `measure_held`) is taken from the aiming pose once that has settled
(5 steps in 0x94; logged once, `[vr] bow: its place in the hand taken from the aiming pose`) and used in every action
(`g_bowHold`, `place_held`): the bow is placed from the tracked hand with it. Until the first aim it is the game's as
before. Game thread only. Not yet tried in the headset.

## The bow's string on the boat (2026-11-06)

The string's joints are found by the bow model's shape: its two halves meet at one place (the Hero's Bow: joints 6
and 11 of 12), `vr_bow.h` `bow_string_pair`. The joint nearest the drawing hand in the game's pose was taken before;
on the boat, after turning, the game's pose held that hand 20 to 60 units from every joint, the limbs (1 to 3) were
taken, and drawing pulled the whole bow ("the entire bow model looks like it gets pulled"). The nearest joint is still
the fallback for a model without such a pair. The log says `[vr] bow: its string is joint 11 and 6 of 12 (its two
halves at one place; ...)`.

## The game's aiming sight in the UI layer (2026-11-06)

The game's own sight (`daPy_sightPacket_c`: the bow's, the hookshot's, the grappling hook's and the boomerang's aim
mark) is a 2D mark: its setSight projects the aim point to the screen with the game's camera and puts it on the 2D
draw list. In the eye pictures each eye drew it at the same pixel of a different field, so it showed twice (a double
red dot) in third person, on land and on the boat. It is now drawn once into the UI layer's image, as the boomerang's
lock-on sights already were (`mods/vr_hooks.cpp` hook_02414834, hook_020CDBFC). First person with the laser still
draws it at size 0 (the laser's dot marks the point).

## The bow turns only with the hand (2026-11-14)

Reported with a video ("WWVR Bow Flipping Issue when moving"): aiming while moving left or right, the bow kept turning
over, upside down and back, about one axis. Asked for: the bow moves and turns only as the player's hand does.

**Why.** The hand that holds the bow was not held to its controller as an empty hand is (`ArmStyle::rigid`, since
2026-11-10). A hand holding an item kept the game's hold: its roll was the animation's plus the controller's
(`vr_arm.h`), and the aiming animation rolls the hand as Link moves sideways, the same roll that once turned the empty
hands over when he ran left or right. The bow is placed from that hand, so it turned over with it. The controller's
roll was also clamped at 100 degrees either way. Its place in the hand was also taken again every aiming step, though
this doc said once.

**Changed** (`vr_game.cpp`, not yet tried in a headset):
- `link_arms`: the bow's hand is held rigidly to its controller, as an empty hand is (the controller's orientation
  through the hand's fixed offset, `g_ctrlToHand`, within the wrist's limit of the forearm).
- `place_held`: the bow is turned by that controller frame itself, not by the posed hand (which the wrist's limit may
  turn back), at the posed hand's place. Without the controller or the offset, the posed hand as before.
- `measure_held`: its place in the hand (`g_bowHold`) is taken once, after the aim settles, and kept until the bow is
  put away or another is taken out. The log says `[vr] bow: its place in the hand taken from the aiming pose (kept
  while it is held)`.

To check: aim and strafe left and right, walk in circles, and sail with the bow (the boat's aim, 0x8D). The bow should
stay as the hand holds it. Also check the string and the arrow still sit at the drawing hand, and the bow looks held
upright when the controller is held as usual.

## Hookshot pull through the Wind Temple's wall (2026-12-06, open)

A player's video: in the Wind Temple's tower, first person, a hookshot to a wall target twice put Link outside the wall
on arrival; he fell and voided out (the log's respawns, action 0x25 and 0x27, each right after a pull). The log had no
place of his during a pull, and none of VR's movers (room scale, body under the head, walking backwards, moving while
aiming) acted then. One thing of ours misbehaved in every pull: the hookshot tip's rest check flipped every draw between
"out, ~900 units" and "in the barrel, 0.0" (578 times each), and on the "rest" draws `hookshot_tip_end` put the tip back
by the hand while the hook was at the target. Resting now also needs the hook within 100 units of the hookshot's own
muzzle (from its root as the game calculated it). `[vr hook pull]` logs each step of a pull (0x84, 0x85) and 1.5 s after:
Link's place, his move by his logic and between steps, the hook's place and distance, the game's line check across his
move at his waist, and the tip's writes and misreads that step. Whether the tip or the hand-held hookshot decides where
the game stops him is what that log is for.

### Fire, ice and light arrows as fast as normal ones (2026-12-06)

A player's video and log: magic arrows went out about every 3 s (90 steps between shots in the log), normal ones about
every second (25 steps). The wait is the game's own, not VR's: a magic arrow's effect (`daArrow_Lighteff_c`) sets
Link's `daPyFlg1_USE_ARROW_EFFECT` (`mNoResetFlg1`, HD +0x3BC, bit 0x2000; set at 02057AF4) once the arrow is shot,
and clears it only when it is deleted (02057610): 60 steps after the arrow hits, about 100 if it hits nothing. The
bow's reload (`checkNextActionBowReady`, 023EB45C) makes no next arrow while it is set. A search of every load of
+0x3BC tested for 0x2000 in the game's code found that one reader only. Asked for: `vr_game.cpp`
`magic_arrow_no_wait` clears it before each of Link's steps while the bow is in his hand, so the next arrow goes on
as soon as a normal one would. Each arrow still costs its magic (`daArrow_c::arrowUseMp`: 1 for fire and ice, 2 for
light). The log says `[vr] bow: a fire, ice or light arrow's wait on the next arrow lifted`.

### Hookshot: no catch Link's body cannot reach (2026-12-06)

The cause of the pull through the Wind Temple's wall, from the game's code (decomp `d_a_hookshot.cpp`,
`d_a_player_hook.inc`) and the `[vr hook pull]` lines of the owner's next log:
- **Where the hook flies from.** The hook flies from the hookshot's muzzle (`mHookshotRootPos`: his left hand plus
  22 units) and catches the first surface on that line.
- **How the pull moves him.** The pull moves his body by the step along muzzle-to-hook, with his own wall correction
  thrown away (`checkNoCollisionCorret`; `current.pos = sp8` after `CrrPos` for `HOOKSHOT_FLY`).
- **How the pull ends.** Any end of the pull puts him 35 units from the hook.
- **Why VR breaks this.** In the game the hand is beside his body. In VR it is the controller's, so it can reach past a
  wall's edge while his body is behind it.
- **What the log showed.** At sea he was pulled through a platform's side ("a wall across his move: YES") and voided
  out on landing. The owner reported the same in the temple as an instant death.

`vr_game.cpp` `hook_catch_guard`: when the hook catches (its mode `Mode_Pull` 3, the actor's parameter +0xB0) and
before Link's step starts the pull, the game's line check runs from his body (50 units over his feet) to 45 units short
of the hook. A wall on it sends the hook back (`Mode_Return` 2, which `procPlayerPull` honours), so he stays where he
is. Logged as `[vr] hookshot: its catch at ... refused`.

The hook-tip change of the same day (`hookshot_tip_begin`: the tip kept at the barrel only near the muzzle) only
changes where the tip is drawn. The pull is the game's either way.
