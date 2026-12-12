# VR sword combat: audit and staged plan

Status (2026-11-20): this doc holds the audit (phase 1) and the plan. Stage 1 (tracking), stage 3c (the arc sweep) and a
first part of stages 3, 8 and 9 are built and pass the offline tests (`vr_test`). Nothing in this doc has been tested in the headset yet.

## 1. Audit: what exists today

### Files

| File | What it does for the sword |
|---|---|
| `runtime/src/vr/vr_swing.h` | `blade_from_grip` (the blade from the controller's grip), `SwingDetector` (swing phases from the hand's speed, swing kinds), `sweep` (the 3 capsules), `PhysicalSword` (arms the game's attack capsules while the hand swings), `HitLedger` (each target once per swing) |
| `runtime/src/vr/vr_sword.h` | the sword's state (sheathed, drawn), when a swing may hit (`hits_allowed`, `can_swing`) |
| `runtime/src/vr/vr_game.cpp` | `sync_input_locked`: pose sampling, swing detection, the game's attack presses (B, thrust, parry). `link_executed`: hit haptics, the physical sword, the capsules along the tracked blade, the game's attack parameters. `link_executing`: the physical sword's hits, then the capsules disarmed. `link_draw_begin` / `frame_correct_pose`: the drawn sword in Link's hand (`g_swordRot`, `g_grip`) |
| `runtime/src/vr/vr_ik.h`, `vr_arm.h` | Link's arms posed to the controllers (the drawn sword's hand) |
| `runtime/src/vr/openxr_session.*` | controller poses at the predicted display time, `haptic(hand, amplitude, seconds)` |
| `decomp/wwhd_src/d/actor/d_a_player_main_02.cpp` | `setNormalCutAtParam` 023E5B0C (power 1, normal sword), `setFinishCutAtParam` (power 2) |
| `decomp/wwhd_src/d/d_cc_s.cpp`, `d_cc_d.cpp` | the game's collision: sets the attack's hit position, the shield-hit flag |

### Tracking

- The controller poses are predicted for the frame's display time (`display_time()`), once per headset frame (90 Hz).
  The pad is read every 4 ms or more, and a read with the same pose time measures nothing (fixed 2026-11-04).
- `SwingDetector` measures only the hand's (blade root's) **linear** velocity from 2 poses. It has no angular velocity
  and no history: a wrist flick moves the tip fast but is not measured as such.
- There is one transform for the sword (the tracked pose). There is no separate "physical" sword pose.

### Collision

- Link's attack has exactly 3 capsules (`daPy_lk_c::mAtCps[3]`, at link + 0x7B1C, 0x138 apart). The game's collision
  (`cCcS`) runs **once per logic step (30 Hz)**.
- The VR code writes the tracked blade into those 3 capsules each logic step: blade now, the tip's path, root to the
  tip before (`sweep`). This is a swept test, but between two logic steps only: 3 headset frames of motion are
  joined by one straight chord. A fast curved swing can cut inside its arc.
- With the physical sword (`vr.physicalSword`), the capsules are armed with the game's normal cut
  (`setNormalCutAtParam`) and entered into `cCcS::Set` 0200E240 and the mass check 02516C14. Everything after that
  is the game's own: damage, enemy hit reactions, guard, deflection, hit marks, sounds.
- What the game records on a hit (confirmed in the decomp):
  - the hit object at cps + 0x08;
  - the hit position at cps + 0x70 (`mGObjAt.mHitPos`, `d_cc_s.cpp:394`);
  - the shield-hit flag, bit 1 at cps + 0x54 (`d_cc_s.cpp:403`).

### Damage

- The game's damage is its attack power, `mAtp` at cps + 0x14. It is 1 for a normal cut and 2 for a finishing cut
  (Master Sword: twice those), whatever the swing's speed.

### Enemy reactions

- These are the game's own animations, run by each enemy's own hit handler (dozens of actor files). No procedural
  layer exists.

### Haptics

- One pulse per target per swing, at a fixed `vr.hapticStrength` for 0.06 s.

### Recognition

- `SwingDetector` judges the swing kind once per swing: horizontal, vertical, thrust or rising. It uses distances and
  thresholds, not confidence scores. A "full" swing presses the game's attack. Parries are the game's own, on A with
  the parry prompt up.

### Limitations

1. No angular velocity, so wrist flicks and tip speed are not measured.
2. Impact speed is not known, so haptics and damage ignore how hard the swing was.
3. The collision is 30 Hz with 3 capsules: a chord between steps, no sub-step sweep.
4. There is no sword-on-sword contact (enemy weapons hit Link only through the game's own guard).
5. There is no resistance: the blade passes through enemies and walls.
6. Enemy reactions are animation only.
7. There is no visual debug of the blade or the sweep.

## 2. Architecture: new parts and how they fit

- **`vr_sword_motion.h` (new, stage 1).** `SwordMotion` is a ring of the last 32 sword poses with their times. Each
  pose gets:
  - its linear velocity;
  - its angular velocity, from `q1 * conj(q0)` taken the shortest way round;
  - glitch and gap rejection.

  `point_velocity` gives v + ω × r for any point down the blade. `peak_impact` gives the fastest a point moved
  over a time window. It only measures, and it is header only and tested offline.
- **Target and physical transforms.** The target is the tracked pose (`SwordMotion`). The physical pose is what
  the game sees (the capsules, Link's drawn hand). Today they are the same. Stage 4 makes the physical pose follow the
  target with tunable resistance only while in contact, so free swings keep zero added latency.
- **The game stays the physics.** No second physics engine. Hits, damage, guarding and reactions remain `cCcS` and the
  enemies' own code. The VR layer feeds them better input: where, how fast and how hard.

## 3. Stages

| Stage | What | State |
|---|---|---|
| 1 Tracking | `SwordMotion`: 90 Hz history, linear and angular velocity, v + ω × r, glitch and gap rejection; sampled in `sync_input_locked` at each new pose | **built, offline-tested** |
| 3a Impact | per hit: its place along the blade (the game's hit position), that point's peak speed over 0.1 s, its cut-or-stab share, deflected or not; a log line per hit | **built** |
| 3b Damage | `vr.swordStrongHitSpeed` (m/s, **0 = off**): a physical-sword swing this fast at 3/4 of the blade gets a finishing cut's power (twice the game's) | **built, off by default** |
| 8 Haptics | `vr.swordImpactHaptics` (on): the pulse from 35% to 100% of `vr.hapticStrength` by impact speed (full at 15 m/s; 6 before the first headset test), 0.04 to 0.10 s; a deflection a sharp 0.12 s pulse | **built** |
| 9 Debug | `vr.swordDebug` (off): once a second, samples, their spacing, the tip's peak speed and turn rate, glitches and gaps | **built** (log only; the visual overlay is later) |
| 3c Arc sweep | `path_between` / `sweep_path` (`vr_sword_motion.h`): the blades the swing passed through between two logic steps, from the headset's poses (two a step at 90 Hz), put into the game's frame. Capsule 0 stays the blade now; capsules 1 and 2 are the pair (tip path pieces, in-between blades, the old ones) that leaves the least of the swept area outside the capsules' radius (cps + 0x134). The old pair wins ties | **built, offline-tested** |
| 5 Recognition | continuous scores (horizontal, vertical, overhead, thrust, diagonal, parry) from the history, with no lock; logged beside `SwingDetector` first, then compared | planned |
| 4 Resistance | physical pose behind the target while in contact (a hit or a shield), stiffness and maximum lag as settings, so free swings keep zero lag | planned |
| 3d Sword on sword | enemy weapon capsules versus the blade sweep, deflection on contact | planned (needs the enemies' attack capsules found per actor) |
| 6 Reactions | a small hit offset on the hit enemy's root joint along the impact, blended out over about 0.2 s, on top of the game's animation | planned (per-actor joint access) |
| 7 Pipeline | no render-thread work, no new thread waits; measure the game thread's cost (the stage 1 work is a few vector operations per frame) | each stage |
| 10 Tests | `vr_test` for each stage's maths; a headset test at Capped 90 for the finished stages, reporting the average fps and the % of frames at 90 | each stage |

### Rules kept

- Nothing here runs on the render thread, and no new locks or waits are added (stage 1 runs inside
  `sync_input_locked` under the existing `g_mutex`).
- The game's logic rate stays 30 Hz.
- Third person and the game's own attacks are unchanged. The stage 1 measurement only feeds haptics, the log and the
  opt-in damage.

## 4. Test plan

- **Offline:** `vr_test` `test_sword_motion` covers:
  - the angular velocity of a known turn, including the shortest way round;
  - a wrist flick measured at the tip (8.5 m/s at 0.85 m for 10 rad/s) and not at the root;
  - a stab, all along the blade;
  - gaps, glitches and NaN poses rejected;
  - the peak window, the ring's oldest-out order and the blade fraction;
  - the power and haptic maps;
  - `sword_pose_from_grip` matching `blade_from_grip`.
- **Offline:** `test_sword_arc_sweep` covers:
  - the in-between blades of a 90-degree swing;
  - a small target inside the arc, missed by the old chord and hit along the arc;
  - 300 random swings, with turns, hand moves, Link's own step and 1 to 4 poses a step: the chosen capsules never
    leave more outside than the old ones, and the path meets both ends;
  - no poses between steps: exactly the old sweep;
  - the game's frame turned from the tracking space's.
- **Headset** (Capped 90, after asking), for the stage 1 + 3a + 8 build:
  1. Hit enemies with slow and hard swings and a wrist flick. The log's `[vr] sword hit:` lines should show low
     speeds for soft hits, high for hard ones, the place along the blade, and "deflected" on shields. The haptics
     should feel weaker and stronger to match.
  2. The `[vr] sword sweep (10 s)` lines: how many moving steps had poses in between, and how often part of the
     swept area was outside the capsules with the old chord and along the arc.
  3. With `vr.swordDebug=1`: `[vr] sword motion (1 s)` should show about 90 samples about 11.1 ms apart.
  4. Report the average fps and the % of frames at 90 against the saved base.

## 5. Open issues

- The hit's place along the blade uses the blade as written to the game in the last step. A hit position the game
  leaves stale would read as the root. Shown in the log; check it in the first headset test.
- `kHapticFullSpeed` (6 m/s) and `vr.swordStrongHitSpeed` need values from real swings: the first test's log gives
  them.
- The arc sweep's gain is only for very fast swings. In the offline measure (a 100-unit blade, capsule radius 20,
  3 headset poses a step), none of the swept area was outside the old capsules up to 45 degrees a step
  (1350 degrees/s). At 60 degrees a step, 4.6 units were outside with the old chord and 1.7 along the arc. At 90
  degrees a step, 24.9 and 18.3. A small target inside a 90-degree arc (radius 5, 40 units out) is missed by the old
  chord and hit along the arc. The headset log's `[vr] sword sweep (10 s)` line counts how often real swings get
  there.
- The arc sweep costs 3.4 microseconds a logic step with 2 poses between steps, and 20 at most with 4 (desktop, -O2).
- The in-between blades follow the controller's motion relative to the latest pose. Link's own movement over the
  step is shared out by time.
- Stages 4 to 6 are not built (resistance, sword on sword, recognition, enemy reactions).

## 6. The hit pipeline (2026-11-20, "sword hits no longer register")

### The game's own sword attack, call chain

1. **The attack starts.** B starts Link's cut procedure. For example, `procCutA_init` calls `setNormalCutAtParam`
   (023E5B0C) or `setFinishCutAtParam`, which call `setAtParam`. That sets each of the 3 capsules' attack type
   (`AT_TYPE_SWORD`, cps + 0x10), power (cps + 0x14), hit mark, sound and radius (cps + 0x134). It also turns on the
   capsules' attack bit (cps + 0x00, bit 0).
2. **Registration.** In `daPy_Execute`, Link's armed capsules are entered into this step's collision with
   `cCcS::Set` (0200E240). They also go into the mass collision (02516C14, for grass and bushes).
3. **The check.** The game's collision runs once a logic step, after every actor has run. Each attack (At) and
   target (Tg) pair whose shapes touch, and whose type masks match, is marked on both sides:
   - on the attack: hit bit cps + 0x04, the target's collider at cps + 0x08, the hit position at cps + 0x70, and the
     shield-hit flag at cps + 0x54 (`d_cc_s.cpp:394,403`);
   - on the target: its Tg hit bit (collider + 0x1C) and our capsule as its attacker (collider + 0x20).
4. **The target reacts in its own next execute.**
   - **Pot** (`d_a_tsubo_dmg.cpp`): if `mCyl.ChkTgHit()` and `GetTgHitObj()->GetAtType() & AT_TYPE_SWORD`, it calls
     `damaged(1)`, which breaks it, drops items, and plays its effect and sound.
   - **Enemies:** their own hit handlers read the attack's type and power (`cc_at_check`), then do damage, knockback
     and their reaction animation.
   - **Grass** (`d_a_grass.cpp`): it is cut through the mass collision.

### The VR sword, call chain

1. The pose is sampled each headset frame (`sync_input_locked` feeds `SwingDetector` and `SwordMotion`).
2. In `link_executed`, after `daPy_Execute`:
   - The physical sword arms on a swing: the hand's speed, or (since 2026-11-20) the blade's. On a new swing it calls
     the game's own `setNormalCutAtParam` and `ResetAtHit`, which give the same type and power as the game's slash.
   - The capsules follow the tracked blade (`sweep` / `sweep_path`).
   - They are entered with the game's `cCcS::Set` and the mass collision.
3. The game's collision check (unchanged) marks the hit on both sides.
4. In `link_executing`, before Link's own logic, the hits are read (haptics, the hit log) and the capsules are switched
   off, so Link's logic never sees an attack it did not start.
5. The target reacts in its own execute, through the game's own code. Nothing in VR damages or removes anything
   itself.

### What was found

- **The first test with the new build hit nothing.** The capsules were armed for only about 10 logic steps in the
  whole test, because a swing armed only when the hand passed 1.6 m/s, and elbow and wrist swings never did. Fixed by
  arming on the blade's speed (`vr.physicalSwordSpeed`).
- **The next test** recorded 9 hits on the attack side.
- **The trace** shows, for each hit:
  - what we attacked with;
  - which actor's collider the game matched it with;
  - whether that collider took the hit by our capsule;
  - over the next 30 steps, whether the target lost health or was removed.

  It writes `[vr hit] ...` lines in the log, so a test shows exactly where a hit stops.

## 7. Feeling like a real sword (research and plan, 2026-11-20)

The goal, in the owner's words: in motion controls, all swings and hits are done by the player, like a real sword.
Keep Wind Waker's look and its gameplay foundations.

### What VR melee games do (research)

- **The blade at the hand, 1:1.**
  - Broken Edge's director rejects drag-based weight: it "breaks coherency", because "the faster you move, the further
    your virtual hand is from your real hand".
  - Blade & Sorcery's spring and damper lag reads as weight to some players and as too slow to others. It is a tunable
    setting there.
  - For Link's light sword: no lag in free air.
- **A touch is not a hit.** In Blade & Sorcery, a light tap does nothing, while a hard swing or thrust does. The
  blade's speed at the striking point decides.
- **Contact must show.** Several reviews name the sword passing through enemies as the core failure of VR melee.
  - Skydance calls the answer "visual haptics": physics and animation that make the hand's effect believable.
  - Broken Edge shows the clash itself, with a backlash that pushes the blades apart, instead of simulating it.
- **Anti-waggle.** Broken Edge designs out "hyper-speed movements such as wiggling" and rewards deliberate motion.
- **Zelda precedent.** BotW BetterVR's swing analysis decides whether a controller motion "counts as a swing" (it was
  reworked in 0.9.15). Its guide tells players to commit to full motions. That is the gesture approach, which this
  plan moves away from.

### What in our code goes against the rule today

| Today | What the player feels | Change |
|---|---|---|
| A full swing presses B: Link's canned cut (procCut), its animation and sound | Link stops and plants his feet; the cut is the game's, not the player's | Motion controls: no swing presses anything. The physical sword does every cut |
| Locked on: the physical sword is off; each swing plays the game's move (side cut, vertical slash, thrust) | Canned locked-on combat | The physical sword armed locked on too. Lock-on keeps its camera and strafing only |
| Jump attack from an overhead swing (A), combo resets, queued swings | Canned moves | Off in motion controls |
| A parry is the game's A move (leap or roll) and its finishing cut (`parry_move_proc`: the game's capsules) | The cut is the game's | Keep the game's parry move (the dodge, a foundation of the fights). The finishing cut becomes the player's blade, with the game's own parry-cut attack parameters, so enemies take it as a parry cut |
| One hit per target per swing; a new swing only from rest | A fast back-and-forth on one enemy counts once | A reversal of the blade's direction starts a new swing. The enemies' own hit-stun still limits damage |
| The power is the normal cut's for every hit | A light and a hard hit do the same | Already built and off by default: `vr.swordStrongHitSpeed`. From the first test's hit speeds (2.3 to 22.7 m/s), a value of about 10 m/s gives a hard swing a finishing cut's power |

### Risks to the game's foundations (to check before it ships)

- **Orca's training** asks for specific moves (and the parry). With no swing-pressed moves, a lesson may not count.
  It needs testing; the B button can still do the game's moves.
- **Darknuts** lose their armour to parries and to specific cuts. The parry stays, but the plain cuts need checking.
- **Spin attack and Hurricane Spin** are the game's moves. They stay on their buttons; they are not swings.
- **The Skull Hammer:** this plan covers the sword first.

### Built (2026-11-20): the player-only sword (`vr.swordPlayerOnly`, on)

- **No swing presses anything** in first person with the sword. It was a full swing that pressed B; the owner
  reported that moving the arm into position "will set at least 2 of Link's swing animations off" and that it "can
  feel disconnected". Each full swing now logs `your blade cuts, no game attack`.
- **The tracked blade cuts locked on too.**
- **A fast back-and-forth is a new swing** each time the blade goes back the other way (`blade_reversed`: more than
  about 107 degrees, at arming speed, at least 0.1 s after the swing began). Its hits start afresh; the enemies'
  own hit-stun still applies.
- **Hard hits:** `vr.swordStrongHitSpeed` is now 10 m/s by default.
- **Kept on their buttons**, as asked ("parry and spin and b attacks should stay"): B attacks, the spin attack, and
  A's parry. The parry's finishing cut is the game's own, started by your swing; the blade's speed now counts as
  that swing.
- **Link's voice with each swing** (asked for: "make sure links voice plays with the swings too"): at each physical
  swing's start the game's own `daPy_lk_c::voiceStart` (02443880) plays. It uses 0, a normal cut's voice, or 1, a
  finishing cut's, when the swing starts at `vr.swordStrongHitSpeed`. Two are at least 0.27 s apart, so a flurry does
  not stack them. Logged as `Link's voice`. The swing's swoosh is not played: in the game it comes with the cut's
  animation.
- **Only real swings count** (asked for: "I just move my hand very lightly ... Link will yell ... attacks that
  register should be ones that resemble a swing"). `BladeSwing` (`vr_sword_motion.h`) runs every headset frame:
  - the blade's point three quarters of the way to its tip must move at `vr.physicalSwordSpeed` (now 4.5 m/s);
  - it must keep going, never slower than 2 m/s, for `vr.swordSwingDistance` (0.30 m, about 27 degrees of arc);
  - only then is it a swing: its hits armed and Link's voice played (`[vr] swing: a real swing`);
  - a back-swing must build up again;
  - the hand's swing and the blade's speed alone no longer arm the player-only sword.

  In `vr_test`, a real slash counts in about 0.05 s and a real back-and-forth counts twice. A fast but short wrist
  flick, a light hand move, moving the sword into position, and twitching do not count. A slow 90-degree swing over
  0.25 s (4 m/s) does not count either; that is the tuning to check in the headset.
- **Thrusts still count** (asked for: "make sure thrust attacks still work"). A thrust is its own kind of real swing:
  - the blade pushed along its length, tip first (at least 0.8 of its motion toward the tip, and 0.6 while it goes
    on), at 1.8 m/s or more, for 0.15 m;
  - stabs are shorter and slower than slashes (play tests: 1.8 to 3.4 m/s of the hand, 0.1 to 0.3 m);
  - a real thrust hits with the game's forward thrust's cut (`procCutF`'s `CUT_TYPE_CUT_F`, 2);
  - pulling the sword back toward the hilt, even fast, is neither a thrust nor a slash.

  In `vr_test`, stabs at 2 to 6 m/s count as thrusts, and a stab with its pull back is one thrust. A light poke
  (0.06 m), a slow push (1 m/s), a sideways shove and a pull back do not count.

## 8. Upward swings (2026-12-03)

Asked for: "the upward sword swing (from down to up) if the blade is flat, it shouldn't be a hit just pushed the enemy
backwards. Also, create a toggle in sword settings VR to turn off upward swings".
- An upward swing: the blade's motion (its measuring point's, else the hand's) more up than across and forward
  (`g_physicalRising`). The blade flat: the sword's X axis (the blade's face normal: the controller's palm axis)
  within 45 degrees of up or down (`g_physicalFlat`), so the flat leads rather than the edge.
- An upward swing with the blade flat arms the physical sword as a cut, then its power is set to 0
  (`g_physicalPush`): the game's hit reaction and push without damage. `[vr] physical sword: an upward swing with the
  blade flat: a push` logs each. Whether each enemy is pushed back by a hit of no power is the game's own reaction:
  to be checked in the headset.
- `vr.swordUpwardSwings` ("Upward swings" in the VR menu's Sword and items, on by default): off, an upward swing
  neither cuts nor pushes (the physical sword is not armed while the blade rises).
- (2026-12-03, asked for: "if the upward swing is slow then it should just push the enemy away but if its fast it should
  register as a hit, but the swing must hit with the sharp side of the sword not the dull side") an upward swing cuts
  only when its peak so far reaches `vr.swordUpwardHitSpeed` (7 m/s by default, the yell's: a hard swing; "Upward swing
  cuts from" in the VR menu) with the edge leading: the blade turned from edge-on to its motion by at most `vr.swordEdgeDegrees`, 45 by default, "Edge leads within" (the
  usual grip swung up leads with the edge; the wrist turned flat does not). Slower, or the flat leading: a push (no
  power). A push that turns fast with the edge leading cuts from that step on. `[vr] physical sword: an upward swing,
  a push / a cut` logs each, with the speed and why.
- (2026-12-03, the owner after a test: the push looked like a hit, "dont make they fly out far away make it suttle") the
  push was the sword's hit at no power, and the game still played the sword hit's reaction, spark and sound. It is now
  the Deku Leaf gust's attack: the attack type read from Link's own gust collider (daPy_lk_c +0x7EC4, entered into the
  collision and the grass check by the fan swing, 02409D88..02409DA4), no power, its direction the swing's times
  `vr.swordPushStrength` (0.3 by default, "Push strength" in the VR menu). The sword's type is put back when a push
  turns into a cut. `[vr] physical sword: the push as the Deku Leaf's gust (attack type ...)` logs the types used.
- (2026-12-03, the owner: "remove your push mechanic it doesn't work i will come back to you with a better way to do
  it") the upward push is removed: the speed rule, the edge rule, the Deku Leaf gust and their three settings
  (`vr.swordUpwardHitSpeed`, `vr.swordEdgeDegrees`, `vr.swordPushStrength`). Upward swings cut like any other swing;
  "Upward swings" (`vr.swordUpwardSwings`) still turns them off.

## The blade is solid (2026-12-03, `vr_blade_push.h`; the owner's spec "Implement Physical Sword-to-Enemy Interaction and Blade-Driven Displacement")

**Audit: why the sword passed through enemies.** The game's collision bodies have an attack part (At), a target part
(Tg) and a push part (Co), entered each step with cCcS::Set (0200E240: attacks at +0, targets at +0x400, push bodies at
+0x1000, their counts at +0x2800..+0x280C). Bodies only move each other through their push parts. The physical sword used
Link's attack capsules, attack only, and they are entered only while a swing is armed: the blade could hit, never push,
and between swings it was in no collision at all. The game has no rigid bodies, ragdolls or per-bone physics: enemies
are scripted actors with a position, a speed, an angle and round collision bodies (cylinders, spheres, capsules), and
their animation owns their bones.

**How the game moves bodies (confirmed in its code).** cCcS::SetPosCorrect (0200D84C) splits a push between two bodies by
their status's weight (cCcD_Stts +0x14: 255 immovable, 254 the heaviest) and adds it with cCcD_Stts::PlusCcMove
(0200BE28: +0x0..+0x8). Each actor moves by it in its next execute (fopAcM_posMove 025D6800: position + speed + the push)
and then checks walls and floors itself.

**The first attempt (04a0162c) failed** (the owner's test): the blade was only placed while a swing was armed (the same
early return as the attack capsules), it tested only push bodies (often small, at the feet or torso: 4 contacts in 134
steps), and it scaled the push linearly by the game's weight (a weight-250 enemy got 5%: 0.3-0.8 units a step).

**Now:**
- *Apart from damage (Phase 2):* the blade is placed every step the sword is in the hand in first person, armed or not
  (held still, pressed, dragged, a swing that misses), as it is drawn: Link's posed sword hand along the controller,
  with the game's own hilt and length. Damage is untouched.
- *Contact (Phase 3):* dCcS::Move (02518798, hooked) runs once a step after every actor's execute with every body of the
  step entered. Before it, the blade (16 points root to tip, 3 cm half-thickness, and 5 blades swept between the step's
  two, so a fast swing cannot tunnel) is tested against every target body (the enemy's shape, the bodies sword hits use)
  and push body of the step: cylinders, spheres and capsules (by the vtable's GetShapeAttr: 025166E8, 0251684C,
  02516504; geometry at +0x118). One contact an enemy, its deepest: the point, the depth, the push direction, the
  blade's own motion there (a point of the segment moves as its two ends do: linear and angular together).
- *Displacement (Phase 4):* a compliant contact: the overlap's share (stiffness) plus the blade's speed into the body
  relative to the body's own motion, plus the slide's drag (friction), over the enemy's mass and resistance, through a
  damper carried between steps (sustained pressure keeps pushing; it settles without bouncing), at most 12 cm a step (no
  teleporting). After the game's own pass it is added to the enemy's status as the game adds its own. A push off the
  enemy's centre line turns it (its angle and its shape's angle), the most at a shoulder.
- *Each enemy kind (Phase 5):* mass, resistance, stiffness, damping, friction, balance, stagger threshold and recovery,
  by its profile name in `<config dir>/vr_enemy_physics.ini` (one line a kind: `0x00D8 mass=2.5 resistance=1
  stiffness=0.6 damping=0.45 friction=0.25 balance=1.5 stagger=30 recovery=1.2`, or `0x01C5 immovable`). Kinds not
  listed take defaults from the game's own weight: mass 1 (light) to 5 (250) to 12 (254, the heaviest); 255 immovable.
  The kind of each enemy touched is in the log. A staggered enemy is twice as easy to push.
- *Where it touches (Phase 6):* its height on the enemy and how far off centre: legs (moved less, cost twice the
  balance), chest (pushed back), shoulder (turned), head (recoils: leans most). A body the game marks as a shield
  (target settings +0x94 bit 1, as dCcS::ChkShield reads) resists three times as hard, turns little and lets the blade
  slide off. Arms have no bodies of their own in this game, so no arm reaction.
- *Animation (Phase 7):* the enemy leans with the push (its shape's angle about x and z, a spring back to upright by its
  recovery) and, pushed hard enough within its recovery time, staggers: a stumble back, a deeper lean, easier to push
  for 0.6 s. The lean is drawn only: added after the step's logic and put back at the next step's start, so the enemy's
  own logic and animation are never overridden; an actor that draws without its shape's angle simply does not lean.
- *VR (Phase 8):* the controller is never held or moved, and the sword drawn is always the tracked one: rigid, whatever
  the blade touches. (Until 2026-12-04 a body turned the drawn sword out about the grip, up to 34 degrees, its axis new
  each step from the deepest contact and eased once a draw: the owner saw the sword wobble and jerk left and right, also
  inside a floating immovable body one cannot see, kind 01D6, for 27 s in a row. Removed: "a sword is a solid object.
  Doesn't matter what it touches it never should wobble.") The blade's collision, every contact, the pushes, the blocks
  and the hands are unchanged; one way only: controller, blade, then the body. The 10 s summary checks it: "the sword
  drawn against the push's blade" (turned must be 0; the tip's offset is the controller's newer sample since the step).
  Fixed 30 Hz logic steps: the same result at any frame rate. The scan is a few hundred distance checks a step.
- *Debug (Phase 9):* "Show blade contacts" draws a beam at the deepest contact along its push (its length the push;
  bright when the enemy was moved, dim when not). The log has each enemy's first contact (its kind, weight, mass,
  resistance, depth, region, push, turn, lean), each stagger, and a 10 s summary (contacts by region, swings through,
  shields, immovable, the biggest push, the turn, staggers, and the proof: how far the game actually moved them against
  the push asked).

**Settings** (VR menu, Sword and items): "Blade pushes" (`vr.swordPush`), "Push strength" (`vr.swordPushStrength`, every
kind's push times 0.1 to 3), "Push softness" (`vr.swordPushSoftness`, extra damping), "Show blade contacts"
(`vr.swordPushDebug`).

**Tests:** a standalone harness of `vr_blade_push.h` checks the spec's list: a slow contact pushes, a still blade keeps
pushing until clear without overshoot or a step over the limit, a fast swing does not tunnel, the push takes no damage
input, a slide drags a little, light > heavy > the heaviest (12.5 / 3.3 / 1.4 units in 3 steps) and the immovable never
moves, head leans more than chest, a shoulder turns, legs cost more balance and move less, it rights itself within
1.5 s with no drift, a slow continuous press moves it steadily without jitter or a burst, repeated shoves stagger it,
the drawn blade is turned out to the body's surface, capsules and spheres.

**Not possible in this engine:** active ragdolls, per-bone physics, separate arm, head or leg bodies where the enemy has
none, and knocked-down enemies (no generic way to tell them).

- (2026-12-03, asked for again: "add back in the setting the Upward swing for speed and angles") an upward swing cuts
  only when its peak reaches `vr.swordUpwardHitSpeed` (7 m/s, "Upward swing cuts from") with the edge leading (the
  blade within `vr.swordEdgeDegrees`, 45, of edge-on to its motion: "Edge leads within"). Otherwise it does not cut;
  the blade's push (above) is all it does. `[vr] physical sword: an upward swing cuts / does not cut: slow / the flat
  leading (speed, angle)` logs each verdict.
- (2026-12-03, the owner's test of 7fe87488: "the blade doesn't go through the enemy anymore ... but pushing doesn't
  work at all it just keeps landing as hits ... i wasn't even swinging") Three causes in that log: every body of the
  common enemy (kind 00D8, weight 250) was taken for a shield (bit value 2 read; the game's shield is value 1, and its
  front range only), which tripled its resistance; the default mass of weight 250 was 5; together 1/15 of the push
  (0.1-0.8 units a step). The game did move them by what was asked (24 of 25 units in a quiet window). Fixed: the shield
  is value 1 with the blade within 90 degrees of the enemy's front; the enemies' masses stay as the game's weights give them (1 light .. 2.3 at 200 .. 5 at 250 .. 12 at 254; the owner:
  "dont change the enemies weight change our push strength"), and the push's own strength is 2.5 by default
  (`vr.swordPushStrength`, 0.1 to 5): the share an enemy takes is 1 - e^(-strength / mass) (the owner: "make our push
  account for the weight of what the enemies in the game weight"): every weight moves differently and none more than
  the push. A 30-unit press's first step: weight 0 about 9 units, 200 about 6.5, 250 about 4, 254 about 2, 255 none. The hits were the physical sword's attack armed by the press's small moves (2-4 m/s at the blade, a "real
  swing"), deflected by the enemy's shield: a swing that starts with the blade pressed into a movable enemy (within the
  last 3 steps) now arms only from `vr.swordPressCutSpeed` (6 m/s, "Pressed blade cuts from"); slower, it pushes.
- (2026-12-03, the owner: "small slow wrist flicks were registering as hits", fix approved) the 23:09 log: flicks were
  "real swings" at 4.5-5.9 m/s over 0.30-0.33 m (the hand 0.4-1.2 m/s) and hit at 2.2-4.5 m/s; deliberate swings
  peaked at 6.3-11.9 m/s. `vr.physicalSwordSpeed` 4.5 -> 6.0, with a slider: "Swing counts from" (2 to 15 m/s).
- (2026-12-03, the owner: "i think push strenght of 50 works, but i want to feel a small vibration when i push, and i
  want the toggle for push strength to go from 0 to 100") "Push strength" 0 (no push) to 100, 50 by default; "Push
  vibration" (`vr.swordPushHaptic`, 0.2): a light buzz in the sword hand each step the blade pushes an enemy, 0.4 to 1
  of it by how hard (0 turns it off).
- (2026-12-03, the owner: "the push can only push the enemy on the cross the floor they are on, not down into the floor
  ... the push needs to go the same way as the swing for example if i swing from left to right then the enemy is pushed
  to the right, if i push forward the enemy moves away from me") the push's way is the blade's own motion at the
  contact, along the floor (a swing left to right pushes right, a thrust pushes away); a blade held still or barely
  moving (under 0.5 units a step, full from 3: 0.9 m/s) pushes straight out of itself, turning over smoothly between.
  Its speed counts the way of the push against the body's own motion (a body already moving away takes less); across
  the body by the friction. Always along the floor: the push has no up or down (tested: a blade pressing down pushes
  out along the floor). The lean and the stumble go the push's way. (A first try took the way from the blade's motion
  relative to the body: a held blade then read as going backwards once the body moved, and pulled it back; caught by
  the harness.)
- (2026-12-03, the owner: "audit your code and make sure all of what you said it actually functional") Audit, item by
  item against the code: the blade every step (only "no Link", a bad position or VR not running return before it; the
  owner's 23:09 log: 900 steps a 10 s, the game moved them 24 of 25 units asked in a quiet window), both body lists
  (target +0x400, push +0x1000, their settings bits as cCcS::Set reads them), the push into the status, the lean and
  its putting back (logic_step_starting runs at fpcEx_Handler's start, logic steps only), the stagger, the drawn
  blade's stop (Quat's default is the identity: no turn when none), the vibration, the press guard, the settings, the
  debug beam (the renderer draws the second beam on its own). Three faults found and fixed: (1) the lever was measured
  across the contact's normal, where the point always lies, so nothing ever turned ("turned 0.0 degrees, 0.00 off
  centre" in every log line) and no shoulder was found; it is now the contact's offset across the push's way (r x F),
  so a swing across a side turns it and a push through the middle does not; (2) and (3) the log and the debug beam
  still showed the contact's normal after the push began following the swing: both show the push's actual way now.
- (2026-12-04, the owner: "the enemy gets pushed into the air and stays in the air ... pushing up isnt bad but they need
  to fall back down after") The push has no vertical part (the code and the log: "vertical 0"), so the lift is the
  game's: its ground check moving the body onto what it is pushed against, or a state of the enemy's own that holds it up
  while our push keeps moving it. The log had no heights to tell which. Added `[vr push watch]`: for each enemy pushed,
  its floor (the lowest it stood while touched); 15 units above it a "lifted" line, then every half second "still up"
  (watched up to 20 s), then "down again", each with its height, vertical speed (+0x340), gravity (+0x374) and fall cap
  (+0x378) as fopAcM_calcSpeed (025D67A8) reads them, whether the blade touches it now, our push, the game's push on its
  status (all three parts), the lean, and its shape's and own angles. At most 40 lines an enemy.
- (2026-12-04, the owner: "you should have seen two cases 1 enemy stuck in air 2 enemy pushed under the floor") The
  00:10 log's watch lines: both enemies (kind 00D8) were lifted by a jump of their own (vertical speed +23, gravity -3
  throughout) and landed within 0.6-1.2 s, 19-45 units below where first touched; once one rose 17 -> 41 units at a
  vertical speed of -1 (held up by something other than its speed). Against where it was first touched the log could
  not tell lower ground from a fall through the floor. The watch now takes the real floor under each pushed enemy (the
  game's line check, 1.5 m above it to 6 m below) and reports its height over that floor; "under the floor" when it is
  more than 10 units below it, and lifted / still up / down again against the floor.

### Audit and fix: direction, strength, vertical stability (2026-12-04, the owner's spec "Audit and Fix Physical Sword Pushing")

**Traced from the blade to the enemy's move** (the blade placed in `link_executed` each step from Link's posed sword
hand; the contact and response in dCcS::Move's hook, 02518798, after every actor's execute; our push added to the
enemy's ccMove after the game's pass; the actor moves by it in its next execute, fopAcM_posMove 025D6800, then its own
wall and floor checks). The causes found:

1. **The push ran away and drifted on (strength, floors, walls).** cCcS::Move (0200E558) calls cCcS::ChkCo (0200D684),
   which first calls cCcS::ClrCoHitInf (0200D3B8): it zeroes ccMove (+0..+8) only for the bodies in the push list. An
   enemy touched through its target bodies with its push body off (hurt or frozen states) never had ours cleared: each
   step's push was added on top, and the actor moved by the whole total every step (after 10 steps of 5 units: 275 units
   instead of 50), on into walls and floors, and kept drifting after the blade left. Fixed: for an actor outside the
   push list, our last step's part is taken back out before the new one is added (`push_base`), and when its slot is
   dropped.
2. **The direction flipped (a held blade pulled the enemy back).** The push direction was the deepest blade point's
   way to the body's axis: past the middle it turns round. A swing's contact took the deepest swept point (near the
   axis: an unreliable normal). Fixed: the contact's normal is its entry face's, found at the time of impact (the first
   swept blade that touches, refined by halving), and kept while the blade stays in (past the middle: kept; otherwise
   halfway to the geometric one each step, so it follows the body round without jitter); the depth along it grows past
   the middle instead of falling.
3. **Pressing and sliding were mixed.** The push's way blended the normal and the blade's motion by speed alone: a blade
   sliding across a body pushed it along the slide at full strength. Fixed: the contact point's velocity (the blade's
   root velocity plus its angular velocity across the offset to the point, `contact_velocity`: V = V_root + w x r),
   relative to the enemy's own velocity, is split into the press (along the normal: only ever pushes, never pulls) and
   the slide (across it: drags by Coulomb friction, at most mu x the press).
4. **Swings barely moved anything, and weight hardly mattered.** A swing through touched for one step: its whole effect
   was about half its speed for that step, through a damper: a 3 m/s swing moved a light enemy about 5 units. The share
   1 - e^(-50/m) was about 1 for every weight at strength 50. Fixed with a force model in physical units (below).
5. **No floor constraint.** Nothing held a pushed enemy on the floor: one left in a state without gravity stayed up, one
   below the floor stayed there. Fixed (below).

**The model now** (`vr_blade_push.h`, units a second: the step's length changes nothing; tested at 30 and 60 steps a
second within 3%):
- *A strike* (the blade arriving or passing through, pressing in at vn): an impulse of the two masses' reduced mass
  (the sword arm's effective mass, `vr.swordPushImpact` 1.5 times a light enemy's, against the enemy's) times vn with a
  little bounce (0.15), capped at the player's force for 0.1 s; the slide adds friction's share across.
- *A press* (the blade staying in): a contact at the velocity level, as rigid-body solvers do: the enemy is made to
  move out along the normal at the blade's pressing speed plus the overlap over 0.15 s, by the force that takes it there
  (its ground friction included), never pulling, at most the player's force (50 mass x m/s^2 at strength 50). It cannot
  overshoot (a spring by the depth launched a still enemy 16 units out of a 6-unit overlap: the harness). Heavy enemies
  lag and the blade sinks in (the drawn blade stops at the surface). Sub-stepped 4 times a step.
- *The ground*: a pushed enemy's slide is slowed by `vr.swordPushSlide` (5 m/s^2) and held still until the press beats
  it: the heaviest class (mass 12) needs 60, so a press at strength 50 does not move it (60 and up does); a strike still
  nudges it. Push speed at most 3 m/s.
- *Turning*: the force at the contact point about the body's axis, torque over a cylinder's inertia (M R^2 / 2, half of
  it turning: feet planted), damped, at most 6 degrees a step.
- *Lean and stagger*: the lean by the shove and the press's acceleration; the stagger by the speed gained (the strike's,
  and the press's beyond holding a speed: a steady press does not stagger).
- *Vertical* (`vertical_step`, each step for an enemy pushed lately, from the game's line check of the floor under it):
  the push itself is along the floor. An upward strike over 3 m/s lifts a grounded enemy (`vr.swordPushLift` 1: a 5 m/s
  upward swing lifts a light one about 16 units), and our own gravity (the actor's own, -3 units a step a step) brings
  it back down to the floor, never below; once its own vertical motion takes over on the way down, ours stops (no double
  gravity). A ground enemy (on the floor or under gravity when first touched) left 4+ units over the floor and over where
  it stood when first touched, without moving for 6 steps (its own state froze it there), is brought down the same way
  (not one at a ledge's edge with its centre over the drop: that is where it stood); one whose own logic puts it back up
  three times is left to it. One more than 2 units under the floor is put back on it (20 units a step). The floor is the
  game's line check from 40 units above its feet down 6 m (from higher, an overhang above it would be taken for its
  floor; a sink deeper than 40 units is not found). Fliers (off the
  floor, no gravity of their own when first touched) and the game's own jumps are never moved up or down. The vertical
  is written to its position directly (a frozen enemy does not move by its push field at all), never below the floor.
- *Animation and movement overriding the push*: each push asked is checked against the enemy's move next step (along
  the way asked). After 10 pushed steps with less than a quarter of it moved, the enemy is moved directly (its position,
  stopped short of walls by the game's line check at its knees, its radius ahead); moved directly and still put back,
  its own logic wins and it is left to it. Both logged.
- *Per kind* (`<config dir>/vr_enemy_physics.ini`): mass, resistance, stiffness (how fast the overlap is pushed out),
  damping (the share of the blade's pressing speed it follows), friction (the blade on it), slide (times the ground's
  friction), balance, stagger (m/s), recovery, or immovable. Only the keys given change; the rest stay the kind's
  defaults from the game's weight.

**Debug** ("Show blade contacts"): at the deepest contact, the applied force on the blue beam (longer with more force;
bright when the enemy moved) and the contact point's velocity against the enemy on the red one (the aiming laser, free
while the sword is out). `[vr push debug]` each touched enemy every 3rd step: the blade's velocity at the contact and its
turn rate, the enemy's own and our push velocity, the relative velocity (press and slide), the normal (arrived / swept /
past its middle), the depth, the force (press, slide) and its way, the impulse, the move and how it was applied (the
game's push, its push body off, directly), the floor (above / below by), its vertical, grounded or not, and whether its
own logic overrides the push. `[vr push floor]` each vertical action (lifted, falling, landed, put back from under the
floor, brought down from hovering, held up by its own logic, its own jump). The 10 s summary adds strikes, blades past
the middle, the most force and impulse, the moved-directly and left-to-their-own-logic counts and the floor actions.

**New settings** (Sword and items): "Push slide (ground friction)" (`vr.swordPushSlide`, 0.5-15, 5), "Swing impact"
(`vr.swordPushImpact`, 0.2-5, 1.5), "Upward swing lift" (`vr.swordPushLift`, 0-2, 1). "Push strength" now scales the
player's press force and the sword arm's mass (50: as before the default); "Push softness" lets the blade sink in more.

**Tests** (standalone, the scratchpad; the project's suite not run): `vr_blade_push.h` against a simulated enemy, 40
checks (41) — the spec's matrix: a slow forward press (61 units forward in 2 s, none sideways or vertical), a strong thrust
(169), left-to-right and right-to-left swings (109 right / left, none forward), a diagonal press (45 degrees exactly),
a side press (moves and turns the right way), a still blade 6 units in (eases out 5.8 units, no overshoot), an enemy
walking into a still blade (held off), a drag across while pressing (1.2 units sideways for the blade's 100), a fast
slide (1.4 units: not a strike), no vertical from horizontal pushes, an upward swing (lifted 16.5 units, back on the
floor, never below), a downward swing (never below the floor), weight 0 / 200 / 254 from the same swing 98 / 43 / 3
units and the immovable none, a slow press (the heaviest held), repeated swings (bounded at the cap, no runaway), an
enemy walking towards the player while pressed (goes back), 30 vs 60 steps a second, a held blade past the middle
(pushes on, not back), the swing's normal the entry face's at the exact time of impact, w x r at the contact point,
hovering frozen after its own jump (brought down to the floor), at a ledge's edge (not pulled down), held up by its own
logic (left to it), sunk 20 units (put back), a flier
(untouched vertically), its own jump (left to it), a slow arrival (no force spike), the push field outside the push list
(moves exactly what is asked: 50 of 50, the old way 1275), strength 0 / 50 / 100, a staggered enemy moves more. And the
real glue text of `vr_game.cpp` compiled against a fake guest memory, 5 checks: the same swing with the push body on and
off moves it alike and leaves nothing in its field, an enemy ignoring its push field is moved directly, frozen in the air
it is brought down, sunk it is put back, moved directly it stops short of a wall.

**Needs the headset:** which enemies take their push field (the "moved directly" lines), whether the stuck-in-air case
is a frozen state (`[vr push floor] ... hovering`), the strength and friction values to taste, and the lean on enemies
that draw with their shape's angle.

### Immovable objects stay put; push blocks move the game's way (2026-12-04)

- (the owner: "make sure objects that are meant to be unmoveable can't be pushed ... like large rocks, statues and
  objects the game puts in your path to stop progress") The game's say is final. An object it marks immovable (its
  status weight 255, or `immovable` in `vr_enemy_physics.ini`) is never moved, turned, leaned, lifted or put on the
  floor; the blade only stops at it. Anything else is turned, leaned or moved up and down only once the game itself has
  moved it by our push (it took 40% or more of a push asked). An object whose own logic never takes the push (a fixed
  pot: daObj::PrmAbstract's fixed bit makes the pot's wait mode, 024CEF30, skip fopAcM_posMoveF; push blocks; blocking
  boulders and statues, which are collision geometry or never move by a push) is left where it is: the "moved directly"
  fallback is removed. `[vr push] ... the game never moves it by a push ... left where it is` logs it.
- (the owner: "pushable objects like blocks that are meant to be pushed should also be able to be pushed by the sword,
  but only in the direction the game allows for them to move in") The blade pushes them as Link does. Link's push
  (0243CEE0) calls dBgS::PushPullCallBack (024EFC54) with the polygon he pushes, his facing and a label: push 1, the
  heavy bit 8 when the Power Bracelets (0x28) are in the save's bracelet slot (+0x30 of *0x101F84DC). The polygon's
  owner decides: a push block (daObjMovebox::Act_c::PPCallBack, 023775DC) counts pushes along the face's axis (its four
  directions about its own angle), refuses a heavy block without the bit, and its wait mode checks walls, its path and
  its allowed directions before sliding one step. Each step the blade's tip is pressed 3 cm or more into a face and points
  into it along the floor (not laid on top or down onto it), the game's line check along the blade gives the face and the
  callback is called with the blade's way along the floor and Link's label. Objects without a push callback are
  untouched. `[vr push block]` logs the first press of each block and when the game moved it (after how long).
- Tests (scratchpad, the real glue text against a fake guest memory): a fixed object is not moved, turned or lifted by a
  press or an upward strike; a weight-255 object struck at 4 m/s does not move, and one set 10 units into the floor is not
  put up on it; a push block's face pressed 5 units in calls the game's callback every step with the blade's way (+x:
  16384) and label 1, with the bracelets label 9; touching only 1 unit in, pointing down onto it, or short of it: never.

### Link's hands push too (2026-12-04)

(the owner: "lets allow links hands to allow physically push things like the sword does, we can use the same force
metrics there") Each hand is a pusher as Link's posed hand is drawn: from the hand's joint along the controller's
pointing way, 12 cm of palm and fingers, 4 cm thick (`g_pushHands`, filled in `link_executed` each step the hand is
tracked and the arm follows it in first person, not while Link carries something; the sword's hand while it holds the
sword is the blade's). `blade_push_before` tests every pusher against every body and keeps each enemy's deepest contact
and its pusher; the contact point's velocity is that pusher's; everything after is the blade's (the strike, the press,
the floor, the immovable and refusing rules, the settings). A hand pressed 3 cm into a push block's face pushes it the
game's way, as the blade does. The drawn sword's stop and the press guard (a swing from a pressed blade cuts only from
`vr.swordPressCutSpeed`) are the blade's alone; each hand vibrates for its own pushes. "Hands push" (`vr.handPush`, on)
in Sword and items. Tests (the real glue text): the left hand pressing at 0.6 m/s moves a light enemy 64 units its way,
none across, its contact the left hand's, the press guard untouched; the right hand pressed into a block's face calls the
game's push callback each step with label 1.

- (2026-12-04, the owner: "make my current settings for pushing (sword and hand) the defaults") The defaults are now
  the owner's: "Push strength" 100 (the player's press 100 mass x m/s^2, the sword arm's strike mass 3: the heaviest
  class moves under a press), "Push softness" 0.9 (the blade sinks in further before the enemy follows), "Push slide"
  3 m/s^2 (longer slides); "Swing impact" 1.5, "Upward swing lift" 1 and "Push vibration" 0.2 were already the defaults.
  The hands share them. Settings format 39 (vr_config.h migrate_config) moves every player whose saved values are
  still an earlier default (strength 50 or 2.5, softness 0, slide 5) to these; values a player chose stay.

### A hand on a pot or bomb flower lifts it (2026-12-04)

(the owner: "if a player reaches to grab a bomb flower or pot with their hands and that object touches their hand in VR,
make the user pick up that item like they normally would") Each step `blade_push_before` reads what A would lift: Link's
A attention entry (daPy_lk_c +0x6898, dAttList_c: type +0x08 = 4, carry; the actor's process id +0x0C) while A reads Lift
(0x04) or Pick Up (0x1B). A hand pusher (vr.handPush) whose contact is that actor (its process id, +0x04), with that hand's
grip closed (the owner: "use the left and right grip to confirm ... if they press or hold it they should lift the item":
squeezed while touching, or held while reaching), requests the lift instead of pushing it (with the grip open the hand
pushes it as before); that grip is then the lift's, not its own binding (R on the sword hand's throws what Link carries),
until it is let go (the blade still pushes; other pots are pushed as before). The pad then presses A for two
logic steps, once, if A still reads Lift or Pick Up for that same actor: the game lifts it its own way (its animation,
its checks; nothing lifted that A would not lift). At most one request every half second. `[vr lift]` logs the touch,
the press, or why not (A reading something else, or another thing). Needs the headset: whether the bomb flower's bomb has
a collision body the hand touches (a pot's has: its cylinder).

### The empty bottle: held out, swung by the hand (2026-12-04)

(the owner: "when the player has the empty bottle out and swings their hand it performs the bottle's action ... copying
deku leaf is good but use the sword swings set as the blueprint for swings with the bottle") The game swings the empty
bottle (item 0x50) as it is taken out: daPy_lk_c::checkNewItemChange (023EF7CC) calls procBottleSwing_init (023EDD9C) with
1 for a bottle not yet in his hand, which puts it there (deleteEquipItem 023DC7AC, setBottleModel 023DF0FC with 0x50) and
starts the swing (procedure 0xA5). With the bottle in his hand, its button swings it (checkNextActionFromButton:
procBottleSwing_init with 0). In first person the take-out now only puts it in his hand (hook_023EDD9C: the same two
calls, no swing), as the Deku Leaf is taken out without its fan swing. A full swing of the hand that holds the game's
items (aim_side: the sword side) by the sword's swing detection (a SwingDetector of its own, its thresholds and full-swing
rule, as the boomerang's) presses the bottle's button for two logic steps: the game's own swing and catch. Third person,
the other bottles and a swing of the bottle already in hand are the game's. `WWHD_VR_BOTTLE_TAKEOUT_SWING=1` swings it on
taking it out, as the game does. `[vr] empty bottle:` logs the take-out (held item and model) and each swing.

### Upward swings recognised by the hand's path (2026-12-04)

(the owner's log and video: "With Upward Swings turned off the upward swings still hit ... played with the sliders and
noticed no difference") The log had no upward-swing verdict at all: of its 42 upward swings only 2 were taken for one.
The rule was the blade's motion at one moment "more up than across and forward together"; an upward swing is an arc about
the wrist, the hand rising and coming back toward the body about as much (0.49 to 0.66 m up, 0.57 to 0.84 m back in the
swings that hit), so it never was, and every one armed as an ordinary cut; 4 of the enemy's 5 wounds (including the last)
came from them, the rest were deflected by its guard. And the check ran after the step's arming (one step late). Now:
`upward_path` (vr_swing.h): the hand's path since the swing began (g_swing's path, or the sword's last 0.2 s for a swing
of the blade alone) rising more than twice as much as it goes across and not forward more than 0.10 m, from 5 cm up,
decided before the step's `allowed` and again every step (false disarms at once). On the log's 91 swings (their whole
paths): all 42 upward ones, none of the 41 down, the side cut, the rising stab or the 6 small ones. With Upward swings
off an upward swing never cuts (`[vr] physical sword: an upward swing does not cut (Upward swings off; the hand ...)`); on,
it cuts from "Upward swing cuts from" with the edge within "Edge leads within" (its verdict line now with the hand's path).

### The end of an upward swing (2026-12-04)

(the owner: "why is the upward swings still hitting", two logs at 95643ce) Every upward swing was caught (99 "does not
cut" lines), but right after each a cut armed: in one log 21 of 24 upward swings (the tip 0.5 m and more up) had "a swing
cuts" within 2 steps of their end, at 1.6 to 2.7 m/s, and 8 of those hit ("armed 3 to 4 steps, 1 targets hit"); in the
other 8 of 10 (none hit). Judged every step alone, the hand slowing at the top no longer looked like rising, while the
blade still turning over the top (125 to 157 degrees) began a new real swing, not judged upward, which armed. Now
`UpwardLatch` (vr_swing.h): a swing once judged upward stays upward to its end (the same blade swing, or the same hand
swing, until the hand's path turns 8 cm down), and for 8 steps (about a quarter second) after it a swing counts as its
end unless the hand's path goes clearly down (8 cm) or across (10 cm): a wind-up then a chop still cuts once the chop
goes down. With Upward swings on the same steps take the upward speed and edge rule. Log: `[vr] physical sword: the end
of an upward swing does not cut (...)`. Test: vr_test `test_upward_latch`.

### Friendly characters and extras are not pushed (2026-12-04)

(the owner, with a video: "When you push Medli around she starts floating off the ground and moves into the wall";
"only enemies and objects that can be pushed get pushed, NPCs that are friendly or we can talk to or are extras should
be left alone") The log: Medli (kind 016F, the game's weight 254) pushed up to 9.3 units a step, 1,729 units in 10 s;
her "floating" was falling off ledges she was pushed over (46 units above the floor below, then her own gravity, down in
0.1 s). Now `push_allowed` (vr_game.cpp): the blade and the hands push only an enemy (attention flags +0x39C bit 0x4,
its lock-on), a thing Link can carry (0x10: pots, bomb flowers) or one of the game's throwables by kind (pots 0x1C5,
rocks 0x1C6 and 0x1C7, barrels 0x1C8), and never anything he can talk to (0x2 or 0x8, a carry too). The flags' meanings
as the project's own actors set them (mod_actor.cpp: 0xA a character with a prompt, 4 combat, 0x10 carry; lock_on.cpp
picks enemies by 0x4). Extras have none of these: left alone. Push blocks keep the game's own push.
`[vr push] actor ... left alone by the push: ...` logs each kind once with its flags.

### Diagonal upward swings counted as upward (2026-12-05)

The owner, with a video and a Windows log (c0d6cd5): "all my diagonal North East, and North west angled upward hits are
all getting false hits": with Upward swings off, retracting the hand up and to the side still cut. The log's swing ends
of those cuts: the blade's tip 0.36-0.71 m across for 0.53-0.82 m up (backward 0.12-0.82 m), 19 cuts; the straight
upward swings caught had hand ratios of only 2.2-2.3 against the rule's 2. `upward_path` (vr_swing.h) asked up > 2 x
|across| (within 27 degrees of straight up), so a diagonal was not upward and cut. Now up >= 0.7 x |across|
(`kUpwardSlope`: rising at 35 degrees or steeper; a 45 degree diagonal is 1.0), the rest unchanged (at least 5 cm up, at
most 10 cm forward). Upward swings on/off now decides the diagonals too. The cut line now logs the hand's path
(`... ; the hand's path N m up, N across, N forward`), so the next log shows the path the rule judged for every cut.

### The bat keeps its orientation when pushed (2026-12-05)

The owner: pushing the bat enemy turns it upside down; for this enemy the push should not change its orientation. The
log (c0d6cd5): kind 00D7, the only enemy pushed, staggered 104 times. Each stagger kicks the push's lean (up to
`staggerLeanDeg`, 26 degrees), drawn into the actor's shape angle about x and z for the step and taken off at the next
step's start only where the angle is still ours (`blade_push_step_start`); the bat's own code sets its body's tilt as it
flies, so the lean stayed and each stagger added to it. Now kind 00D7 gets no turn and no lean from the push (it is
still moved).

### Medli never pushed (2026-12-05)

The owner, with a log: "our do not push NPC logic isnt working, Medli still gets pushed". `push_allowed` lets in enemies,
things Link can carry and throwables, unless the game lets him talk to them. Medli (kind 016F) was left alone at first
(attention flags 0), then pushed (force 180, the game's weight 254) and lifted once Link could carry her in the Earth
Temple: her carry flag let her in, with no talk flag then. A companion Link carries is now never pushed (kind 016F),
whatever her flags; logged once as "a companion (Medli)". Makar too (asked for the same day): both are read from the game's own object name table at the first push step
(dStage_searchName: Medli "Md1", Makar "Cb1"; logged as "companions never pushed: Medli (Md1) kind N, Makar (Cb1) kind N"),
Medli also by the kind seen in the log.

### Poes never pushed (2026-12-05)

The owner, with a log: "ghost enemies like the poes can be pushed too, they are ghosts so we should put them on the
ignore list". The Earth Temple log had 104 push lines on kind 00D4, the Poe (daPw_c, profile 0xD4, as aspect.cpp's
possession code knows it). `push_allowed` now leaves it alone, whatever its flags; logged once as "a ghost (a Poe)".
The sword's hits on it are the game's own and unchanged.

### Flying enemies keep their orientation (2026-12-05)

The owner: "the Kargaroc, Keese, Peahat, are all flying enemies, and we should make sure they don't rotate when we push
them, see what we did for bats". The bat was the Keese (00D7). The push's turn and lean are now skipped for the Keese
00D7 (normal and fire), the Peahat 00D1 (the Seahat is the same class) and the Kargaroc 00B5, the game's profiles from
story_enemy_ownership.cpp's descriptors and story_enemies_more.h's Kargaroc row, and the Bubble 00CF (asked for: the Red
Bubble; the Blue Bubble is the same class). The push still moves them.

### Wizzrobes never pushed (2026-12-05)

Asked for "like the ghost Poes": the Wizzrobe (profile 0xD0, story_enemies_more.h's Wizzrobe row) is left alone by the
push, whatever its flags; its fireballs are the same class and are left alone with it. Logged once as "a Wizzrobe (or
its fireball)". The sword's hits on it are the game's own and unchanged.

### Frozen enemies pushed along the floor only (2026-12-06)

A player's video and log: a Moblin frozen by an ice arrow (the game's "Pick Up" on it) was lifted by the push (9.4 units
a step), given back to its own code mid-air, and its frozen self moved it down 10 units a step with no floor stop, three
times; with four staggers and 27 degrees turned it tipped over and lay half under the floor. The push let it in by its
carry flag, which freezing turns on. A frozen enemy (the carry flag with the enemy flag, or its kind seen as an enemy)
is still pushed, along the floor only: never lifted, put back onto the floor when off it either way (up to 20 units a
step), and never turned or tilted. Logged once per actor: "frozen (the game lets Link carry it) ... (attention flags N)",
which shows the flags the next log has for it.
