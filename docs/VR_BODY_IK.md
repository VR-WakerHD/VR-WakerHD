# VR body IK: estimating Link's pose, then building his skeleton

Work on a VR-driven body for Link (started 2026-12-16): his whole visible body responds to the headset and controllers
while Wind Waker's own animations stay the base pose. The approach is to **estimate the pose first** (neck, chest and
pelvis facing, crouch, clavicles, elbow direction), then build the skeleton from that estimate with closed-form solvers
(two-bone IK per limb, the torso through the game's own local-rotation callback), blended per gameplay state. There is
no generic full-body solver and no neural inference. The research and the full plan were written up outside the repo
(reports/Link VR body IK research.md, from VRArmIK, hvr-ik, MANIKIN, BodyTracking, Meta's VRIK and Unreal's FBIK).

## Phases

Each phase is behind its own setting, off by default, and needs the owner's go-ahead.

| Phase | What | State |
|---|---|---|
| 0 | Measure: Link's skeleton in code, the joint-callback census, the body capture, the arms' cost | Done, 2026-12-16 (below) |
| 1 | One arm solver for step and frame; fades blend; wrist twist split between forearm and hand | Done 2026-12-16: fades keep the bones (`blend_arm`), the per-frame elbow hinge, the twist split, the sword elbow (docs/VR_ARM_ANIMATION.md) |
| 2 | Pose estimator, computed and logged only | Done 2026-12-16 (below) |
| 3 | The drawn body turns with a dead zone (gameplay facing unchanged); the torso turns through the spine | Done 2026-12-16 behind `vr.bodyIk` (off; below) |
| 4 | Clavicles, the elbow's direction, the animation's elbow shape blended in by state | Done 2026-12-16 behind `vr.bodyIk` (below); the reach mode for visible arms is phase 6 |
| 5 | Crouch, lean and legs (pelvis drop, legs re-reaching the game's feet) | Crouch done 2026-12-16 behind `vr.bodyIk` (below); the body hold's legs fixed the same day |
| 6 | The per-state weight table; a visible-arm mode | Done 2026-12-16 (below; the arms stretch to the controllers; ladders on the game's climb) |
| 7 | Optional: room-scale stepping, two-handed contacts | Done 2026-12-16 (below: stepping; the Skull Hammer's two-handed grip) |

Decisions for the owner: how a 35-unit arm meets a player's 60 (stretch, stop short, or a Link-scaled world); whether
the dead zone stays visual (recommended) or also turns Link's gameplay facing; ladders on the animation.

## Link's skeleton

`runtime/src/vr/vr_link_rig.h` holds his 42 joints: names, parents and rest bone lengths in game units, read from his
model's skeleton. All proportions come from there: upper arm 17.03, forearm 18.33 (longer than the upper arm),
shoulder to wrist 35.35, thigh 14.00, shin 14.27, hips 31.5 above the soles, about 123 tall. The spine (joint 2 and
below it the chest, arms and head) and the waist (29 and the legs) are separate children of `center` (1), so the torso
can turn without moving the legs. Limb bones point along their local +X.

Once per Link, `link_arms` compares his live bones with the table and logs it:

    [vr] body rig: 32 of 32 bones within 5% of the measured skeleton; the furthest ... (32 bones have a length)

## The joint-callback census

`daPy_lk_c::jointBeforeCB` (hook_023D6B30, `mods.cpp`) is where the game poses joints in local space before his
skeleton is built; the game bends joint 2 there for the aim, and the sprint pose (`mods/sprint_pose.h`) bends 3, 4, 6,
7, 10, 11 and 15. Once per Link the log lists every joint it is called for:

    [vr] body rig: the game's joint callback before his skeleton (jointBeforeCB) poses joints ... (spine 3/4, neck 14: ...)

A torso turn added there must compose with the sprint pose, not replace it.

## The body capture

`WWHD_VR_CAPTURE_BODY=1` (or a file name) writes `captures/body.wwvrbody`: every logic step that `link_arms` runs, the
headset and controllers in tracking space, the mapping into the game, Link's place, action and arm weights, and all
his joint matrices twice, as the animation and the game's foot IK left them and as the VR code left them. About 4.3 KB
a step, 8 MB a minute. Off, nothing is read or written. `tools/vr/body_capture.py <file>` prints a summary (steps,
actions, bone length changes, how far the feet moved from the game's place); `--steps` prints one line per step. The
capture is what the offline replay tests of the later phases run on.

## Pose estimation (phase 2)

`runtime/src/vr/vr_body_estimate.h` (`body::Estimator`, header only, so an offline replay can run the same code)
estimates Link's body each logic step from the headset and the two hands, in his proportions:
- **Head joint and neck** from the eyes: the eyes 12.5 above and 17.5 in front of the head joint in the head's frame,
  the head joint 4 above the neck, the clavicles' pivot 2.6 below that.
- **The head's facing**: its forward across the ground, its up where it looks straight down or up, so it never jumps.
- **The chest's facing**: the head's, pulled towards the hands by how far out each reaches (a hand by the chest or
  behind the head has no say), at most 45 degrees from the head, smoothed over 0.1 s. VRArmIK's behind-the-head switch,
  which its author calls unsolved, is left out.
- **The pelvis's facing**: still until the chest is 30 degrees away, then turned to it until within 5 (Meta's VRIK
  dead-zone root, the same numbers as docs/VR_BODY_FOLLOW.md).
- **Crouch**: the eyes against the highest they have stood lately (0 standing, 1 at half that height).
- **Lean**: the neck over his feet, in his frame.
- **Clavicles**: VRArmIK's: from half an arm forward or up, 30 degrees an arm length, at most 33, with its upward sign
  fixed (its issue #9).
- **Elbows**: each elbow's angle about its shoulder-to-wrist line (0 straight down, positive outwards) three ways: the
  natural rule's (`natural_pole_body`), the animation's (the elbow's place in his animated pose, what phase 4 blends
  towards) and as posed.

Nothing of it is applied to his skeleton yet. Every 2 s in first-person play the log has a line:

    [vr] body estimate (2 s): chest turned from the head ... pelvis ...; crouch ..., neck ... ahead of his feet,
    clavicles up to ...; steadiness, most per step: chest ..., pelvis ..., elbows .../...; elbow posed against the
    natural one .../..., against the animation's .../... deg (left / right)

and the body capture (version 2) has the whole estimate in every record. Checked on made-up poses before the build
(a 20-degree head turn leaves the pelvis still, a 60-degree one turns it; looking straight down keeps the facing; the
elbow reads positive outwards, negative inwards); not yet in the headset.

## The drawn body's facing (phase 3, `vr.bodyIk`)

"Body IK (experimental)" in the launcher and in the game (F1 > VR), off by default. Standing in first-person play
(`body_follow_proc`) his facing in the game is the head's at once, as before; drawn, from the estimate:
- his whole body turns to the pelvis's facing (still until your view is 30 degrees away, then turning to it);
- his spine turns his chest towards the chest's facing: 40 % of the turn about the stomach (joint 3), 60 % about the
  chest (4);
- his neck (14) turns his head back to the head's facing.

Each is a turn about the vertical through that joint, applied in `link_arms` after his animation and the body hold and
before the arms, so the arms are posed from the turned shoulders. The shoulder hold works in the chest's frame
(`g_bodyChestTurn`) and the elbows' natural rule faces the chest. The estimate is the step before's (this step's hands
come from the arms), turned by any turn of the view since, so a stick turn turns the body at once. Faded in and out
over 0.25 s. While he moves (the game turns him) the estimate's pelvis is held on his facing and nothing turns.
Gameplay is untouched: his facing, position, collision and the view. Not yet tried in the headset.

## Shoulders and elbows (phase 4, `vr.bodyIk`)

In first-person play with the arms on the controllers (any action, faded over 0.25 s):
- **The clavicles** turn as the estimate has them (forward as the hand reaches out in front, up as it rises, from half
  an arm on, at most 33 degrees), about their pivot on his centre line, the arm carried with them. This replaces the
  shrug on long reaches (`ArmStyle::shrug`), and comes after the shoulder hold (which steadies the shoulder against the
  run's bob).
- **The elbow** follows the natural rule with or without anything in the hands (2026-12-16, one body model). Until
  then empty hands took a share of the animation's elbow (a fifth standing, half moving, 0.6 swimming) and held ones
  none: two arm models by what the hands held.

## Crouching (phase 5, `vr.bodyIk`)

Standing in first-person play, your eyes lower than you stand moved only the view, down into his chest. His drawn body
now goes down with them (the estimate's eye drop: the eyes against the highest they have stood lately, which sinks a
unit a second so a new height becomes the standing one):
- first his hips, his knees bending, by up to 16 units (his legs are 28 long);
- then a squat: his spine bends forward about the stomach, at most 35 degrees, his hips going back by half of what
  that brings his head forward.

His feet stay where the game put them (`replant_feet`, shared with the body hold). Replayed on a capture's standing
poses: the feet exactly in place, the knees 40 to 87 degrees at the deepest, the head about 10 units forward. With the
hips going back by the whole lean the knees straightened (a bend from the waist, not a squat), so half it is.

The game's crouch is not started (his collision, his height for the game, its roof checks are his own), and the view
never follows the drawn body: what the body IK moves his head by (`g_bodyIkHeadMove`) is taken back out of the eyes'
height and place the view measures from his head (`link_executed`). The game's own eye point is built from his head
joint after this hook, so without that the view would have followed his crouch down and the crouch fed on itself.

## Two modes: Link's body and yours (2026-12-16)

Asked for by the owner after the first try: "in normal mode, IK needs to be closer to matching Link's body which is
meant to be smaller than your own body. But in True Height mode, we need to unhide the body now and have the IK match
your own real body". With the body IK on:
- **Normal**: his hands are exactly where your controllers are, moving 1:1 with yours, and his arms stay on his
  shoulders: past 95 % of his reach his upper arm and forearm are drawn longer along their bones (`ArmStyle::maxStretch`,
  as far as the controller is; Detached Arms is not used). At first the reach was scaled down to his arm's (0.59 of yours) so his arms
  kept their length, and his hands moved 0.59 of yours, stopped at his reach and shook there (the step's hand held at
  the reach, each frame's moved on by the controller): "my arms kept shaking and they don't move with my movements".
- **Crouch** is how far your head is below where you recentred (none when seated, `vr.posture`): measured against the
  highest the eyes had been, leaving True size read as a crouch of 60 units that faded for a minute.
- **True size**: with Hide Link's body off the body IK is used, whether or not its own setting is on (`body_ik`; the
  owner, 2026-12-16: "if True Size is selected and the hide body isn't selected, then it should just use Body IK").
  With Hide Link's body on, True size is as it was: his body and arms hidden, his hands free at the controllers. With
  the body IK his body is first scaled up evenly to you (to 2026-12-16 afternoon), then rebuilt with a person's
  proportions at your height (below, "Human proportions"). The arms stay on his shoulders and are re-aimed every frame
  from the rebuilt shoulders, so the hands are on the controllers. What he holds keeps the game's size, so the sword's
  reach and hits stay the game's.

Fixes from the second capture (same day):
- The drawn legs snapped up to 30 degrees at every start of a run: the turns and crouch now fade out from the last
  standing step's.
- With his body shown the body hold moved him up to 12 units, beyond his legs' reach, and the feet dragged up to 10.9
  units: the hold now goes only as far as keeps each hip within 99 % of its leg (replayed: feet within 0.14; the whole
  hold kept in half the steps, 93 % of it at the median).
- The sword elbow is found continuously and eased over 0.08 s: from nine fixed candidates it jumped up to 36 degrees
  between steps. That capture also measured the wrist bend the natural elbow would need with the sword: 52 degrees at
  the median; the 30-degree limit kept the elbow off its natural place much of the time, so it is now 45 (to try).

Fixes from the third capture (same day):
- **True size hands locked.** The step's arm was aimed at his own size, which could not reach your hands at your size:
  the hand stayed at the edge of his reach and each frame only moved it by the controller's motion since ("the hands
  are locked in a place and cant move 6dof"); the sword's hits came from there too. The step keeps True size's own arm
  again (its hand at the controller: the sword's hits and held items are placed from it), and each drawn frame starts
  the scaled arm where his scaled clavicle ends (`rig::kClavicleToUpperArm`) and aims it at the controller, its
  elbow by the natural rule (down, out and back from his chest; `natural_pole_body`), not the step's arm's: True
  size's own arm starts at your shoulder, and its elbow pointed up in 84 % of the right arm's steps.
- **The body spun round.** Where the game turned him round in one step (a turn-round, 0x6D) with the view staying, the
  estimate was half a turn from his facing and phase 3 turned his whole drawn body by up to 171 degrees. Phase 3 now
  acts only while the head is within 60 degrees of his facing, and the legs turn at most 50.

## The neck (2026-12-16)

The owner: "a normal neck length for a human is 8cm", "everything should still line up correctly to the players actual
head". In True size his eyes scaled to yours put your eyes 27 to 35 cm above his neck base and 19 to 21 cm in front of
it (a capture): his big head scaled up with him. With the body IK, every drawn frame now places his neck base where
yours is, from that frame's head pose: your skull's base 10 cm below and 8 cm behind your eyes in the head's frame
(turning with your head), then an 8 cm neck straight down (`kSkullBaseBelowEyes`, `kSkullBaseBehindEyes`,
`kNeckLength`):
- **Across the ground**, in both modes: his whole drawn body moves there (at most 40 units), his feet carrying it. As
  your head turns about your neck your eyes move round it and the neck stays. This replaces the body-behind-the-eyes
  shift (below) while the body IK is on: his body is under your head whichever way he faces.
- **In height**, True size: at first an even scale putting his standing neck base at yours; replaced the same day by
  human proportions (below).
- The arms are re-aimed each frame from the moved shoulders, stretched further where needed (docs/VR_ARM_ANIMATION.md
  "The hands are always at the controllers").

From the sixth capture and the owner's report (same day):
- **Looking down was a crouch.** Looking down 60 to 90 degrees lowers the headset by 13 to 37 units, and the crouch
  (your head below where you recentred) read 0.3 to 0.45: his body sank whenever you looked at it, which also left his
  neck about 10 units low in True size. The crouch, and True size's standing taller, are now measured at the base of
  your skull (the same 10 cm below and 8 cm behind the eyes), where looking down is no drop at all (0 to +1 unit).
- **True size arms "way too unnatural and long".** His arm scaled with him is longer than yours, and the frame's
  further stretch lengthened it more. In True size the arms are now your own length, shoulder to wrist (vr.realArmLength,
  which is to the grip, less 7 cm), and longer only where the controller is farther (2026-12-17).
- **Power Bracelets sliding up and down the wrists** (normal mode): the game copies the forearm, stretch and all, onto
  the bracelets each step, and the band, near the wrist end, slid along with the stretch. They keep their own size now
  (his scaled size in True size), placed on the hand as before.

Also from the fifth capture: the roll about the arm is kept from step to step (`ArmStyle::twistMemory`), so a roll past
a half turn goes on instead of flipping (the elbow jumped up to 90 degrees in a step there). A spin
attack handed the arms to the game's with the body IK (the stretched arms snapped long and short); since 2026-12-17 they
stay on the controllers there too, the elbows from your body's facing, which the view carries round with him.

## While he moves (phase 6)

Standing is the whole of phase 3. While his animation walks his legs (`g_animWalks`), his legs keep its way, his drawn
chest takes 0.3 of its turn towards you (the estimate's chest: your head and hands; at most 45 degrees from his
facing), his head turns to your view (at most 80 degrees) and your crouch lowers him as standing. One share in every
action (`kBodyIkWalkChestShare`; 2026-12-16, the owner: "there should only ever be 1", "only time they should change is
between true height on and off"): until then it was by action (aiming walks 1, locked on 0.5, walking and sailing 0.3,
a cut's lunge 0) and your crouch reached him walking only while he aimed. Where his body is the game's (`body_yours_proc`:
ledges, ladders, slides, jumps, spins and the rest) none of it.

The wanted turns (legs, chest, head) and the crouch are worked out each step and the drawn ones eased to them over 0.1 s,
so every change of action turns him smoothly. The arms stay on the controllers whichever way
he faces (2026-12-17).

**Ladders** (the owner, 2026-12-16: "his hands should stay on the ladder and move as he climbs"): on a ladder (LADDER_*
0x38..0x3C) the arms take the game's climb, his hands on the rungs, at once as on a ledge or a vine wall; with or
without the body IK. Before, they stayed on the controllers.

## Stepping (phase 7)

Standing still (the game not moving him), his drawn feet stay where they are planted while his body turns and moves over
them (the pelvis catching up with your view, his body following your head round the room), each leg bent from his hip to
its foot. When a foot is 6 units or 25 degrees from where his body would have it, it steps there over 0.22 s, lifted 2.5
units at the middle, one foot at a time (scaled with him in True size). A stick turn turns the planted feet with the
view. While the game moves him the feet are his animation's. Before, his feet turned and slid with the body.

## Fixes from the seventh capture (2026-12-16)

- **The hammer's grip never took hold**: the handle is learned against the sword hand as the hammer is drawn, and only
  the same pass's hand counted; drawn before his body in a pass it was never learned. The pass before's counts too now,
  and every 10 s while the hammer is out the log says what stands in the way (`[vr] Skull Hammer two hands: ...`).
- **True size neck 6 to 8 units low**: the even scale took his neck's rest height (79) and his idle stands lower (77.3).
  (Since replaced by human proportions, which are fitted to his standing pose the same way.)
- **True size body in front of the head** ("should be underneath and slightly behind the head"): his joints were 7 to 12
  units behind your eyes, but his round chest and belly, scaled up 1.9 times, stood out in front of them. Moving his neck
  further back was tried and taken out the same hour ("neck size must be human average, you can't have unreal body
  demensions"): the head and neck are always a human's (10 cm, 8 cm behind, an 8 cm neck); his body's own proportions are
  the open question.
- **True size Power Bracelets in the sword and shield**: their place against the hand was his own size while the
  bracelets were drawn scaled; the place scales with him now.

## Human proportions (True size, 2026-12-16)

Scaled up evenly, Link keeps his cartoon proportions: at 1.9 times (a 1.70 m player) his legs are about 54 cm against a
person's 83, his torso about 90 against 51, his shoulders 56 apart against 40, and his round chest stood out in front
of your eyes ("the body is in front of the head"). The owner: "neck size must be human average, you can't have unreal
body demensions", and chose human proportions. With the body IK in True size his drawn skeleton is now rebuilt every
frame to an average person of your height (`body::human_factors`, `body::human_body`):
- **Your height**: your measured stature, kept (see "Your size" below). (Until 2026-12-16 it was your eye height at the
  recentre plus your head's rise above it, which made a seated player 230 cm tall: replaced.)
- **A person's measures** (anthropometric tables): the neck's base at 0.83 of your height, the hip joints at 0.53, the
  knees about 0.285, the ankles 0.039; the shoulder joints 0.20 of it apart, the hip joints 0.10; the foot 0.10 long;
  the arms from the same stature, shoulder to wrist 0.305 of it (`body::kHumanShoulderToWrist`, set with the
  shoulders' width so fingertip to fingertip is a person's span; not the separate vr.realArmLength, which left him out
  of proportion).
- **Fitted to his own standing pose**: his idle stands with bent knees and dropped shoulders, so his standing spans as
  drawn (hips above ankles, neck above hips, shoulders apart) are averaged over about a second while he stands and you
  do not crouch, and the factors are chosen so that pose comes out at a person's. On a captured standing pose, at
  1.50, 1.70 and 1.90 m: the neck's base, hips, ankles, shoulders and hips' width within 1 to 2 units of the targets.
- **How**: each joint is placed from its parent's rebuilt place by its offset in the parent's frame, resized along the
  bone (legs about 3 times his, his torso about his own length, the shoulders about 1.15); every joint keeps its turn,
  its skin is resized with it (his legs thicker, as a person's are); the whole is put back on the ground. What is on his
  back moves with his rebuilt back; what he holds keeps its size. The head and neck are a person's (the neck fit: 10 cm
  below and 8 cm behind your eyes, an 8 cm neck).
- The crouch (phase 5) is your head's drop over his legs' factor. The log every 10 s: `[vr] True size body: human
  proportions for ... units tall: legs x..., torso x..., shoulders x..., hips x..., arms x...`.

## The shoulders never roll (2026-12-16)

The owner: "when holding the bow the shoulders are wrong, the arm zigs in and out of the shoulder", "the arm can only
bend at the elbow, the shoulder should never roll inwards". From the recorded bow session: his clavicles were turned
away from where his chest carries them by 46 degrees (median) and up to 152 to 178, standing 25 to 29 and up to 68, and
his shoulders' width (the shoulder balls) went from 28 units to 17 to 23 and back. Three turns did it: the shoulder hold
(the run cycle's steadying, to 34 degrees, lagging a turning chest), the estimate's clavicle (phase 4, to 33 degrees
forwards and up, its forward taken from the chest's turn) and the arm solver's shrug (to 20). With the body IK none of
them turns the clavicle (`clavicleFixed` in link_arms): it stays where his animated, turned chest has it, and the arm
moves at the shoulder joint and bends at the elbow. Without the body IK, as before.

(While the bow is aimed the log has a line every 5 s: `[vr] bow arm`, its drawn length shoulder to wrist against a
person's of your stature and where his shoulder is from your eyes: the owner found it too long in normal view.)

## Whose body (2026-12-16)

The owner, after testing items: "his body stopped moving and only his arms move", "body is just frozen in place when
the any item is out", "why isn't his legs moving", and: "you are making blind patches versus a root cause fix".

**The cause (an audit of the whole pipeline and every recorded session).** His drawn body was the game's animated pose
with corrections on top, each allowed only in a list of actions and capped: where his body is (the game's position, the
neck fit at most 40 units), which way he faces (the game's heading, turns only in listed actions), his legs (the game's
animation; feet planted only standing and only in a step the game had not moved him). In VR your head and hands say
where his body is, and the game constantly puts him elsewhere: the stick walks him while you aim, the room-scale walk
moves him, the game turns him to an aim. Wherever the two parted beyond a cap or in an action not listed, his body froze,
slid or stretched. Measured over the recorded sessions (first person):

| Action | his animated feet still while he travelled (a slide) | your head over 40 units from his neck |
|---|---|---|
| Standing | 52 % of his moving time (room-scale walk, turns) | 0 % |
| Aiming the bow | 89 % (the stick) | 12 % |
| Aiming the hookshot | 55 % (the stick) | 4 % |
| Walking (Move) | 0 % (the game's walk) | 2 % |

Two of the lists were built on wrong labels: 8 and 9, treated as the sword's cuts, are AtnActorWait and AtnActorMove
(locked on), so the real cuts (CutA 0x41 to CutKesa 0x4A) had no body at all; 0x6D, the "turn-round" the facing guard
was for, is GuardSlip. (The procedures' names and numbers are read from the game's code: each `daPy_lk_c::proc*_init`
calls the common init, 023DFDD8, with its number; all 167 resolve, and the known ones match.)

**Now: one table, his body yours or the game's** (`body_yours_proc`):
- **Yours** whenever he is on his feet doing it himself: standing and walking (Scope 0 to AtnActorMove 9, WaitTurn 0x17,
  MoveTurn 0x18), the sword's cuts (0x41 to 0x4A, CutReverse 0x5A), a picked-up weapon's and the Skull Hammer's swings
  (0x4B to 0x54), holding and carrying (0x6E to 0x75, not a pot, barrel or rock overhead: the game sits it on his
  hands), every item aim on foot (grappling hook 0x76, boomerang and hookshot 0x80 to 0x84, bow 0x94, 0x95), the Wind
  Waker (0x9A to 0x9D), the Iron Boots (0xA1), bottles and bait (0xA3 to 0xA8).
- **The game's** in the rest: side steps, crouching and crawling, hiding at walls, slips, slides, rolls, jumps, falls,
  landings, hanging, pushing and pulling, swimming, ladders, climbing, spin attacks, jump attacks, damage, the rope, the
  hookshot's flight, the boat and the Deku Leaf, tornadoes and whirlpools, ice.

His body yours:
- **Where:** his neck under your head every frame (the neck fit), as far as you are (300 units only against a load or a
  warp), and he walks with you in the game too (the room-scale walk, with its walls), in every such action.
- **Facing:** his hips, chest and head as you have them (the estimate's, its pelvis no longer held to his facing),
  whatever the game faces him to; no turn-round guard. Measured from where his animation has his hips and shoulders,
  not from his facing (below: one body model).
- **Legs:** his feet planted on the ground, stepping after his body whatever moves it (your walking, the stick while he
  aims, a turn), each step landing where his body will be a step's time on (0.30 s standing to 0.18 s at a run; VRIK's
  prediction), one foot at a time. Except while his animation walks his legs (`g_animWalks`: travelling, his stiller
  animated foot moves under half as far as he does; Move 92.5 %, the aims' slides 0 and 2.9 %, standing slides 10 %,
  a cut's lunge counted as a step): then its legs, his chest a share of the way to you (`kBodyIkWalkChestShare`, 0.3 in every action).
- **Arms:** hands at your controllers, the shoulders where the chest carries them (never rolled), bending at the elbow.

**The steps are a person's** (`body::gait`, `body::FootStepper`, tested on their own: a body walking straight at each
speed, 90 frames a second). The first stepping (a 6-unit trigger, 0.30 to 0.18 s steps) would have taken 236 steps a
minute of 0.33 m at 1.31 m/s, twice a person's cadence and half their step: a shuffle. Now the cadence is a person's for
the speed (walking: 116.65 steps a minute at 1.31 m/s, Tudor-Locke et al. 2020, rising as the square root of the speed;
running: 2 x (75.01 + 3.006 v), wearable data, PubMed 31079578), a step its speed over that, each foot swinging 40 % of
the cycle. True size (a person's legs, 0.91 m), the game's stepper against the published:

| m/s | 0.5 | 1.0 | 1.31 | 1.8 | 3.0 | 4.0 | 4.5 | 5.0 |
|---|---|---|---|---|---|---|---|---|
| steps a minute | 75 (72) | 105 (102) | 112.5 (116.7) | 135 (137) | 172.5 (168) | 172.5 (174) | 172.5 (177) | 187.5 (180) |
| step, m | 0.40 (0.42) | 0.57 (0.59) | 0.70 (0.67) | 0.80 (0.79) | 1.04 (1.07) | 1.39 (1.38) | 1.57 (1.52) | 1.60 (1.67) |

Normal view (Link's own legs, 0.28 m): the same gait scaled to his legs by dynamic similarity (Froude) while he walks.

**Running: his own run** (`body::RunRecorder`, `body::run_pose`, `body::run_speed`). Planted steps with the hips at a
standing height cannot keep up with a run: a runner's hips rise and fall and both feet leave the ground. Replaying every
recorded session through the game's stepper (his body under your head, his posed ankles), his feet were over 5 % past
his legs' reach in 61 to 87 % of the frames above 2 m/s (the stick while he aims, the game's slides after a run, the
room-scale catch-up). VRIK plays an animation for travel ("animated locomotion"); here it is his own: while the game's
Move animation walks his legs, his hips', knees' and ankles' poses are recorded along the distance he covers, and a whole
stride (three crossings of his feet, a steady speed) is kept as 24 poses. From the recordings it finds his run's stride at
2.27 to 2.44 m at 4.7 to 5.1 m/s, 239 to 265 steps a minute (measured directly: 246 to 264), his feet always within his
legs. Faster than planted steps can follow (a Froude number of 0.5: 2.1 m/s for a person's legs, 1.2 for his) and his
animation not walking his legs, his legs play that stride along his travel, for his drawn legs' length, the stride
longer with speed as a runner's step is; blended in and out over 0.15 s. Before a stride of his has been recorded his
feet go with his body (the game's own pose), never stretched.

**The hips come down as the feet spread** (`body::hip_drop_for`): a walker's pelvis rises and falls 4 to 5 cm a step
(Saunders' determinants of gait); held at his standing height, a step of his nearly straight legs could not reach its
foot. His drawn body is lowered by what keeps each foot within 98 % of his leg, at most 15 % of it, eased over 0.08 s.

Replayed over every recorded session (a foot's reach past its leg, as a share of the leg):

| | before | planted steps by the gait | and his own run | and the hips lowered |
|---|---|---|---|---|
| True size, worst 1 % of frames | 52 % | 52 % | 6.8 % | 0.3 % |
| normal view, worst 1 % of frames | 93 % | 93 % | 11.6 % | 4.1 % |

Left: normal view at 1.5 to 2.5 m/s, 20 to 26 % of those frames over 5 % past (155 frames, 0.7 % of his play there),
mostly the 0.15 s blend between walking and running.

All of it is in the drawing (the per-frame pass) or posed before the arms at the step, so the aim, the shots and what he
holds come from your hands as before. The body capture (version 3) now records his body as drawn and the view's head it
was drawn for, so the legs, the neck under your head and True size's body can be checked from a recording.

## Moving backwards (2026-12-16)

The owner: walking backwards while facing forwards, "Link's legs turn around and perform forward walking in the wrong
direction"; facing and movement must be independent. The game never turned him: walking backwards keeps him standing
(0x4) and VR slides him back (back_slide, at his full run speed), aiming slides him too (0x94), and his hips and chest
stay yours. The cause was the drawn legs' run (frame_correct_pose, "Running"): faster than planted steps keep up
(run_speed: 1.2 m/s for his own legs, 2.1 in Real VRIK) it laid his forward run along his travel, ankles, knees and feet
turned with it (body::run_pose's travel yaw). Moving backwards, his legs turned round and ran forwards that way: in two
recorded runs his knees pointed backwards in 52 to 75 % of the backward running steps (the game's own forward run: 11 %).

The game has its own: LkAnm.bfres (the player's game files) holds his Z-targeted moves, `atnwb` (walk backwards),
`atndb` (run backwards), both with his feet facing forward (read with the mod's clip reader: the planted foot goes
forward under his hips, +49 and +64 a loop, his toes forward); no side walk (`atnwl`, `atnwr`, `atnl`, `atnr` are one
held pose; `atnwls`, `atnwrs` the shield's shuffle, one foot sliding). The clip's joints are the game's own (a recorded
standing step against `wait` at frame 0: every leg joint within 0.02 units, the same turns).

Now (`gait_clips::back_run`, `body::run_pose`, `body::run_along`): his travel measured from his hips' facing (the signed
angle); within 100 degrees of it (back under 80) his recorded forward run, past it the game's back run `atndb`, read
from the game files once the game has opened its 3D pack. Either way the stride runs along his travel (backwards: the
back run's own forward opposite it) and his knees and feet turn with his hips, never his movement; changing between the
two his planted steps take over for a moment; under running speed his planted steps (any direction, his feet facing his
body) as before. The game plays its runs in place, moving him on faster than the feet go (its own forward run's planted
foot slides 0.68 of his travel), so a loop's travel is the game's: its forward run covers 233 to 239 units a loop at
full speed (29 strides, runs 10 to 13) for a foot swing of 38 to 42 (`dash`: 42.2), 5.6 swings; the back run the same,
from its swing (26.3: about 147 units a loop), or the session's recorded forward run's own ratio once there is one.

Replayed on every fast backward stretch of runs 12 and 13 (716 frames): knees pointing backwards 0 % (52 to 75 % drawn
before), toes 0 %; the planted foot slides 0.50 of his travel (the game's own forward run 0.68); the legs reach at most
0.99 of their length (median 0.73). The log: `[vr] legs running backwards (the game's back run): travel ... degrees from
his hips' facing ...` every 5 s while it runs, and `[vr] gait clips: ...` once when read. Sideways at speed: no game clip;
the forward run with its stride sideways and his feet facing his hips.

## Your size (True size, 2026-12-16)

**Body off has a height too** (the owner, 2026-12-16: "when body is off, you should still be able to set your height,
True Height or Manual starting at links height"; "true height worked before with no body"): Body off is True size
without his body, as it always was (`vr.trueSize` with `vr.hideBody` and `vr.hideArms`: only your hands, free at the
controllers, the view at the height's eyes). The Height choice (True Height or Manual, `vr.trueHeight`) is Body off's
and Real VRIK's; Toon Link VRIK's view is at his own eyes. Defaults: Body off, Manual, 1.22 m (Link's own height; the
eyes 1.14 m up, his own 0.93); the world at its own scale either way (`vr.matchLinkBody` off by default). The arms held
out are asked for only where they are used: True Height, and Real VRIK's arms.

**Real VRIK's arms are always yours** (the owner, 2026-12-16: "when we set our own height in Real VRIK, can we make it
use the height selected but still detect our own arm length"): `your_arm_metres` (shoulder to wrist, 0.305 of your
measured stature: the arms held out, measured in Real VRIK with True Height on or off; an average adult's, 0.52 m,
until then). With True Height that is the same as before (your height's arm); with a height set, the body, its
proportions and your eye height are the height set and its arms yours, so your hands are where his are. The menus show
it under Body height.

**One Body dropdown** (the owner, 2026-12-16: "also have body off as an option and that will hide links arms and body,
then we don't need the toggles"): Body off (`vr.hideBody` and `vr.hideArms`: only his hands, the default), Toon Link
VRIK, Real VRIK (once Body VRIK: "rename Body VRIK to Real VRIK"); `vr::body_mode` / `vr::set_body_mode` (vr_config.h)
read and write the four settings, the Hide Link's body, Hide Link's arms and Body IK switches gone from both menus.

**Toon Link VRIK and Real VRIK** (the owner, 2026-12-16): the Body setting (`vr.trueSize`) is Toon Link VRIK (Link's
own body, the view at his eyes) or Real VRIK (a person's proportions, the view at its eyes). "Real VRIK should always
function the same, and all that should change is the height": one height, `body_vrik_stature` (vr_config.h), is all
that its size, proportions (`body::human_body`) and eye height (0.935 of it) come from; its arms are yours (below).
True Height (`vr.trueHeight`, on by default) is your actual height: measured (`vr.bodyStature`, your arms held straight
out, again any time; an average adult's, 1.71 m, before). Off, the height set (`vr.bodyHeight`, 0.8 to 2.3 m, from
1.22 m: Link's own height, his head's top 122 units over his feet, the game's own mHeadTopPos).

The owner, after a test: "links body is way too big and keeps changing sizes, and its bigger when im seated than when i
stand". The cause, from that run's capture: his size came from where your head was at each recentre (the headset's
height above the STAGE floor, taken as your standing eye height when between 0.9 and 2.2 m). The PS VR2 on Monado puts
that floor 0.94 m low: seated your head read 2.13 m, which passed, and built him for 230 cm; standing it read 2.53 m,
which failed, and fell back to vr.playerHeight, 169 cm. Rising above the recentre point grew him further, and his arms
came from a separate setting, so nothing kept his proportions. Sizing a body from a head's height at all is the error:
a person's size does not change when they sit.

Research (`reports/VR avatar body size calibration.md`; notes in `research_notes/VR avatar body size calibration/`):
every system checked keeps one size, measured once and saved (Final IK's VRIK calibrator, Meta's body tracking, VRArmIK,
HexaBody, Godot XR Tools, VRChat), and treats sitting, crouching and recentring as poses against it; Blade & Sorcery,
which reads the head while seated, draws seated players oversized.

So:
- **One number, your stature** (`vr.bodyStature`, metres), measured in the game and saved; before the first
  measurement an average adult's (1.71 m, ANSUR II's sample mean) and the game asks, every 30 s, for the arms out.
- **Measured from your arms held straight out to the sides** for half a second (`body::ArmsOutMeasure`): grip to grip
  is 0.88 of your stature (the span 1.033 men, 1.020 women, ANSUR II, less the fingers past each grip), one standard
  error about 4 to 5 cm. No floor is needed. The pose: both grips 2 to 45 cm below your eyes, level within 15 cm, your
  head between them (within 30 cm of the line, its middle third), at least 1.15 m apart, still. Checked on 9 recorded
  sessions (24,000 steps of play): never set off by play. If the tracking space is floor level and your eye height
  over it then gives the same stature within 5 %, that is used instead (from the eye height: within 0.9 cm, one
  standard error); on the PS VR2 with Monado it does not agree and is not used.
- **Everything from it**: the view's standing eye height (0.935 of it, `true_size_eye_metres`), his rebuilt body
  (Human proportions above) and his arms (0.305 shoulder to wrist). Sitting, standing and recentring never change it:
  a recentre says where your head is standing; your head below that is a crouch.
- The arms hanging at your sides (eyes to grips 0.485 of the stature, either seated or standing) would measure without
  asking, but in the recorded sessions your still hands were never lower than 0.62 m under your eyes (held up in
  front), so it is not used.
- Not covered: standing up after recentring seated puts your view above your standing eye height (the recentre's
  rule, unchanged), and his neck stays at your stature's height below it; recentre standing.

## Measured against real bodies (2026-12-16)

The owner: "I want data and proof", "as long as body follows real movements like how a real body moves thats fine".
The numbers and sources are in `research_notes/Link VR body IK research/`: `human_sagittal_geometry.md` (where a
standing person's neck, shoulders and chest are against the eyes), `archery_biomechanics.md` (full draw),
`link_torso_depth.md` (Link's torso from his mesh: chest front +11.56 u ahead of his chest joint, back -9.66, 21 deep).
They were checked by replaying recorded poses through the game's own code (`body::human_body`, the neck placement, the
stance and arm rules) and measuring the result.

**The neck.** The head turns about the base of the neck (C7), 12.5 cm below and 9 cm behind the eyes in the head's
frame (eye to C7 12.5 +- 1.3 cm down, ANSUR II 2012, 4082 men and 1986 women; the eye 7.0-7.6 cm ahead of the ear,
NASA RP-1024 Vol II; ear to C7 at a craniovertebral angle of 50 +- 5.2 degrees, Titcomb 2024): his neck joint goes
there every frame (`kNeckPivotBelowEyes`, `kNeckPivotBehindEyes`) and his torso hangs from it in its own direction.
Before, a skull's base 10 cm down then an 8 cm neck put the neck 18 cm down, and a chest placed along the gaze slid his
torso back when the head turned from the body. True size: the neck's base at 0.8615 of the height (eyes 0.935), the
shoulder joints 0.065 of it below the neck and, standing, 0.0118 of it ahead (published acromion about 7 cm behind the
eyes, a textbook ideal), measured on the rebuilt pose.

Replayed, True size standing (cm from the eye; + ahead, + down):

| Point | Published | The game |
|---|---|---|
| Base of the neck (C7) | -9 (head level), 12.5 +- 1.3 down | -11.3 (head tilted down to 25 degrees), 13.1 down |
| Shoulder joints | about -7, 23-24 down | -8.3, 24.1 down |
| Chest front, head level | +3 to +6 at 35.1 +- 2.3 down | +4.0 |
| Chest front, looking down | about 1.7 behind at 45 degrees | 0.4 behind |
| Top of the breastbone | -2 to -4, 20.4 +- 1.4 down | -3.8, 13.5 down (his collar mesh sits 7 cm high: not fixable by placement) |

**One body model** (2026-12-16, the owner: "there should only ever be 1", "only time they should change is between
true height on and off"). His body was the same with the sword and the bow until the bow got a model of its own: an
archer's stance (his shoulders along the line between your hands, his hips side-on 15 degrees open), the bow arm kept
straight and the draw elbow straight back along the arrow. The owner: with the bow "his body is smaller, shoulders in
the wrong spots and legs move completely wrong and the body is see through"; with the sword normal. The recorded
session (run 12; signed medians from his facing, sword standing / bow aimed):

| | Sword (0x4) | Bow (0x94) |
|---|---|---|
| The game's animation: shoulders, hips | 0.0, 0.0 | +32.6, -31.1 (twisted 65 apart in 99 % of steps) |
| Your chest, hips (the estimate) | -1.0, -0.5 | -25.6, -20.2 |
| Drawn chest from your view: median, 90th percentile | 6.5, 17.5 | 40.6, 88.5 (179 at most: facing away) |
| Drawn hips from your view | 5.9, 22.8 | 32.6, 73.6 |

The first difference is the game's: its bow aim stands him side-on. The turns to your body were added to his facing,
which holds only where his animation faces it (the sword); the bow's own stance then replaced your body with the line
between your hands (your left hand mostly at your waist, so his chest swung 40 to 90 degrees off, and facing away
when your hands went behind your head). The same session ruled out his size: the bones (arms 25.1, legs 87.9 / 87.0),
every joint matrix's scale (identical to 0.02) and his head over his feet (140.5 / 134.9) match; the eyes never came
within 10 units of a torso bone. The game's draw (daPy_lk_c::draw, 023D9820) has no bow test on his body: its one
(checkBowItem) hides the held item's model.

Now one model: standing, his hips and chest go to yours from where his animation has them (`animHips`, `animChest` in
link_arms: the shoulder balls' and hips' line, as the stance measured them), in every action; the arms follow the same
rules with every item. With the sword nothing moves: its animation faces his heading (1.3 degrees median, 3.1 at the
90th percentile, its breathing sway). It changes only with True size (his proportions and size).

**Every held-item state, not the bow alone** (the owner: "check all other items too"). All recorded sessions (runs 2 to
12, the game's animation before VR touches it; degrees from his facing, median / 90th percentile of the size):

| Action | Steps | Root joint | Shoulders | Hips | Twist | Head over feet | Joint scale |
|---|---|---|---|---|---|---|---|
| Wait 0x04 (sword, shield, empty) | 18994 | 0.0 / 0.0 | 0.0 / 3.1 | 0.0 / 0.0 | 1.3 | 78.7 | 1.00-1.04 |
| Move 0x06 | 6705 | 0.0 / 0.4 | 1.3 / 14.1 | -0.2 / 31.0 | 23.7 | 72.3 | 1.00-1.03 |
| GrabWait 0x73 (a bomb, a pot) | 92 | 0.0 / 0.0 | 0.0 / 0.0 | 0.0 / 0.3 | 0.0 | 77.0 | 1.00-1.04 |
| BowSubject 0x94 | 5147 | -29.5 / 73.3 | 33.7 / 68.2 | -29.5 / 73.3 | 64.6 | 74.5 | 1.00 |
| HookshotSubject 0x83 | 335 | -18.8 / 152.4 | -62.7 / 145.6 | -18.8 / 152.4 | 43.9 | 73.8 | 1.00 |
| AtnActorWait 0x08 (locked on) | 52 | 0.0 / 40.0 | 14.3 / 37.3 | -11.6 / 36.3 | 9.1 | 68.4 | 1.00 |
| AtnActorMove 0x09 (locked on) | 81 | 0.0 / 30.0 | 19.1 / 24.8 | -27.1 / 42.4 | 16.6 | 68.4 | 1.00 |
| CutL 0x44 | 451 | 0.0 / 0.0 | 15.7 / 53.2 | -20.1 / 27.3 | 38.6 | 60.5 | 1.00-1.18 |

The shared cause: in the aims (bow, hookshot; the boomerang and grappling hook aim the same way, not recorded yet) and
locked on, the game turns his whole model away from his heading (the root joint) and twists him; with the sword
standing, a bomb or a pot it does not. No item scales his skeleton (every joint 1.00 to 1.04, the sword's too); the
aims stand him about 5 % lower (74.5 and 73.8 against 78.7). The turns were added to his heading, so every such state
put his chest and hips off yours by the game's turn: the one body model measures his joints instead. The hookshot's
aim turned his shoulders from -152 to +124 degrees of his heading within one aim (run 10).

**The first point of divergence is the game's item pose itself**, keyframed into his stomach and chest (their turn
from their parents against standing, median): the bow's aim 33 and 51.5 degrees, the hookshot's 7.5 and 44.7, locked on
5 to 7 and 30 to 48, standing with the sword 1.3 and 3.1 (breathing). That leans his spine 22 to 30 degrees off upright
(standing 2.2), which is why he came out shorter (his head 74.5 and 73.8 over his feet against 78.7) and his chest out
from under your view. Lock-on also bends his knees (his hips 23.5 over the lower ankle against 27.4).

The one body model, standing with his body yours, in every state: his stomach and chest take their standing turns
(`kStandingSpine`, the game's idle: the same in all 12 sessions within 1 to 2 degrees), his hips their standing height
(`kStandingHips`, 27.4; his feet where the game put them), then his hips and chest turn to yours. Replayed on every
recorded standing step (the same order and maths, in Python): the spine off upright 22.6 to 1.9 degrees with the bow,
24.4 to 1.9 with the hookshot and locked on (the sword 2.2 to 2.1); his head over his feet 74.5 to 78.7 with the bow,
73.8 to 78.5 with the hookshot (the sword 78.7, unchanged); his chest and hips on yours to 0.0 degrees in every state.

Still open: "see-through". Nothing in his skeleton explains it (above); the game's draw has no item test on his body.
The body capture (version 4) records the held item every step and his body model's draws since the step before, with
how many the frame pass corrected; the log has `[vr] body draw diag` on each change of action or item (the camera's
attention status, his flags +0x3B8 / +0x3BC, his draw's colour and fog). A draw left uncorrected is the game's own pose
at his own size.

## Two hands on the Skull Hammer (phase 7)

The only two-handed hold left (the Deku Leaf's glide already takes both hands): the Skull
Hammer follows the sword hand alone in VR. With the body IK, your off hand touching its handle (within 7 cm of it,
anywhere from just past its root to short of its head) as you press that hand's grip takes hold there: his off hand goes
onto the handle at that place and stays on it while the grip is held, eased on over 0.1 s. Letting the grip go (or your
hand more than 30 cm away) lets it go, back to your controller. Without the grip pressed nothing holds, touching or not
(the owner, 2026-12-16: "his second hand must touch the hammer and press grip"). While it holds, that grip's own
binding is held back until it is let go (`g_hammerGripClaim`, as a grip that lifted something). The handle is learned
against the sword hand as the hammer is drawn (`g_hammerGrip`); each drawn frame the sword arm is re-aimed first, then
the off arm onto the handle. Only the drawing: the hammer is steered by the sword hand, and the step's off hand is the
controller's. Logged: `[vr] Skull Hammer: the off hand takes hold of its handle`.

## The body behind the eyes (2026-12-16)

The eye point is in front of his head along his own facing (the head joint plus about 18.6 units). Where he faces away
from where you look (running and turning: the stick takes him one way while you look another) his body came out level
with or in front of your eyes: in a capture, his chest and shoulders 24 units in front of the eyes along the view with
him facing more than 90 degrees from it, level at 30 to 60 degrees, and 13 behind facing the view. Each drawn frame
(`frame_correct_pose`) his body, and what is on his back, now moves back along the view where his head is less than
the eyes' distance (less 8 units of slack) behind the eyes. Facing the view nothing moves. Replayed on the capture: it
moves in 12 % of the steps (all facing away), by 28.5 units at the median. It moves at once where the game turns him
round in one step (turn-round actions), as his model does. Only the drawing changes; his position, collision, the
game's reads of his joints and the view do not.

## The arms' cost

The arms run once per 30 Hz step, too little for the two places of `[vr] VR work on the game thread`: before
2026-12-16 every log line read `arms 0.00`. The figure now has three places (milliseconds per frame shown).

## Body facing

Today, standing in first-person play, Link's facing follows the head at once (`vr_game.cpp`, the body follow, since
2026-10-28). That facing is his gameplay facing (`set_link_facing` writes his angles and the statics that keep them):
sword swings, item use and what A talks to follow it, so a dead zone on it would change play. The planned dead zone
(phase 3) turns only the drawn body; docs/VR_BODY_FOLLOW.md's 30-degree threshold applies outside standing play.
