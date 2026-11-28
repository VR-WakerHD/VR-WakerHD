# God Hands: architecture audit and plan

God Hands are two translucent floating hands that belong to the VR player, not to Link, and exist only in the boat's
**Free Roam Camera**. They take the handheld GamePad from either shoulder, grab and move the King of Red Lions and Link,
and pick up and throw objects. This page is the audit asked for before any code (2026-11-22), the architecture that
follows from it, and the open decisions. **All five stages are built** (2026-11-22): the hands, the boat, the tablet from the
shoulders, Link and objects. None of it has been tried in the headset yet.

## What the audit found

| Area | Where | What it means for God Hands |
|---|---|---|
| Free Roam Camera | `vr_sail_view.h` `FreeRoamCamera`, `vr_game.cpp` (`g_freeRoam`, `g_view.mode == ViewMode::FreeRoam`) | A game-world camera that starts 300 units behind and 250 above the boat (about 3.9 m at the default world scale of about 100 units per metre), zooms from 120 to 2,000 units, and slides. Only while sailing. Not yet tried in the headset (`docs/VR_SAILING_VIEWS.md`). |
| Link in Free Roam | `free_roam_hides_link`, `g_ghLinkHidden` (his draw's hook, `link_hidden`) | Shown while the God Hands are on, hidden while they are off (since 2026-11-22: they turn on and off together, below). |
| Tracking space | OpenXR tracking space; `g_input.hand[h].grip` (each controller), `xr::Views::head` | The stable physical reference. It never moves with the game camera. |
| Body frame | `g_bodyYaw`, `body_from_tracking` (`vr_handheld.h`) | Already used by the sword's draw, the item wheel and the handheld GamePad: from the head, turned by the body's yaw. The shoulder zones belong here. |
| Drawing our own 3D objects | `gfx/vulkan/vr_handheld_draw.cpp` | A pass that draws a mesh **in tracking space** into both eye pictures after the game's frame. Anything drawn this way is untouched by the game camera's zoom, turn or slide, by construction. God Hands can be drawn the same way, with alpha blending. |
| Handheld GamePad | `vr_handheld.h` `Holster`, `update_handheld` | Its holster gesture, rigid hold, touch screen and drawing can be reused, so there's no second tablet. Only the grab zone changes: the shoulders in Free Roam. |
| The boat | `vr_game.cpp` "the boat": `riding_ship()` (play's ship pointer), `daShip_c` fields (`kShipCurMode`) | A scripted actor, `daShip_c`, with its own movement and water logic. **The game has no rigid-body physics engine.** Grabbing it means taking over its position and turn each logic step while held, holding back its own movement, then handing a speed back on release. |
| Link | `g_link`, `daPy_lk_c` | Also scripted, by his action procedures. While sailing he is in the boat's riding state, attached to the boat. Lifting him off it means leaving that state cleanly and entering a held one; "thrown" means a fall or jump state he recovers from. This needs the most reverse engineering. |
| Throwable objects | the game's carry system (`daPy` carry procs, actors such as barrels and pots) | Each kind of object has its own carry and throw code. At sea, while sailing, there are few: floating barrels and the like. A whitelist, one object kind at a time. |
| Link's hand model | `runtime/src/gcmodel` (reads GameCube player models) | There is code that reads Link's model files. Reading his hand's mesh from the player's own game files at start is possible but is real work; nothing can ship the game's model. |

## Architecture

```
controller grip pose (tracking space)
  -> God Hand pose (tracking space; offset, light smoothing)                 [drawn here: camera-independent]
  -> body frame (from the head, body yaw)     -> shoulder zones (the tablet)
  -> game world (the Free Roam mapping)       -> grab targets (boat, Link, objects)
```

- **The hands live in tracking space**, from the controllers' poses, and are drawn by a pass like the handheld
  GamePad's. The camera's zoom, turn, slide and focus never enter their transform, so camera independence holds by
  construction, not by compensating afterwards.
- **Shoulder zones live in the body frame** (from the head, the body's yaw: the existing estimate). Looking around
  doesn't turn them, and the boat camera can't move them.
- **Grabbing needs one conversion**, tracking space to game world, through the Free Roam view's own mapping, applied
  exactly once per update to find what a hand touches and where a held thing goes.
- **Each hand has its own state machine:** Idle, Hovering, ShoulderReach, TabletHeld, BoatHeld, LinkHeld, ObjectHeld,
  Releasing, TrackingLost. A hand holding one thing can't take another; losing tracking lets go.
- **Only in Free Roam:** leaving it (the view changes, sailing ends, a cutscene, a menu) lets everything go safely:
  the boat and Link get their own logic back, the tablet goes back to its holster.

## The owner's direction (2026-11-22)

"Free roam camera [should] look and work the same, and god hands is just another layer on top of the world, not part of
the world." So:

- **The Free Roam Camera is unchanged**: same place, zoom, slide and scale.
- **God Hands are an overlay**, drawn in tracking space over the world's picture (as the handheld GamePad is). They
  never collide with or occlude in the world.

## Reaching things from the overlay

In Free Roam the boat is 3.9 m to 20 m from your eyes, and your hands reach about 0.7 m. With the hands as an overlay,
they grab **what they cover in your view**: a line from your eye through the hand picks the boat or Link under it.
While held, the thing stays under your hand as you see it. Moving the hand across your view moves it across the world
at its own distance, scaled by how far away it is. Pushing the hand away or pulling it in moves it further or nearer.
Release hands back a speed in the same scaled terms.

## Plan, in stages (each built and tested before the next)

1. **The hands:** two translucent hands in tracking space, shown in Free Roam only, following the controllers.
   Camera independence is tested by moving the camera while the hands stay put.
2. **The tablet from the shoulders:** the handheld GamePad's holster at either shoulder in Free Roam, with the same
   tablet, touch screen and rigid hold.
3. **The boat:** grab, move, turn and release with the hand's speed (its own sailing logic held back while held, and
   given back after).
4. **Link:** shown while God Hands are active; lifted off the boat into a held state, released into a fall he
   recovers from. This needs the most reverse engineering, and testing in the game.
5. **Objects at sea:** a whitelist, one object kind at a time, thrown with the hand's averaged release speed.

## Decisions needed

Decided: the Free Roam Camera unchanged, God Hands an overlay that grabs what it covers in your view. Open: what the
hands look like, and which stage comes first.

## Stage 1: the hands (built 2026-11-22)

- **The model:** Link's own hand shapes from the player's game files at start (`gcmodel::shape_mesh`: Link.bfres,
  model `hands`): the wide-open hand (`Polygon5`) and the fist (`Polygon1`). That geometry is a right hand's (the game
  mirrors it into his left with the hand bones' negative scale), so the right God Hand uses it as it is and the left
  its mirror image. Simplified on a 0.6-unit grid with one smoothing pass (`vr_god_hands.h` `simplify`): about 360
  triangles each, rounded, the fingers kept apart. Nothing of the game's model is in the repository or the downloads.
- **Placed** from each controller's real grip pose: fingers forward, thumb up, palm towards the handle, the palm's
  centre at the grip, at 1.3 times a real hand's size (`vr.godHands.scale`). Never from Link, his arms or the camera.
- **Drawn** by `gfx/vulkan/vr_god_hands_draw.cpp`, after the world and the handheld GamePad in each eye's picture, with
  that eye's tracking-space pose: translucent (`vr.godHands.opacity`, 0.45), brighter and more opaque at the
  silhouette, back faces culled, no depth (a layer over the world). The fist shows while that hand's grip is held.
- **Only** in the Free Roam Camera in play (not in menus, the VR menu, or any other view); `vr.godHands` turns them
  off. Settings in the VR menu (God Hands).
- **On and off with both grips** (asked for 2026-11-22): they are **off** each time you enter the Free Roam Camera:
  no hands, and Link isn't drawn. Press **both grips together** (the second within 0.25 s of the first) to turn the
  God Hands on: they appear, and so does Link. Both grips together again turn them off, and Link with them; anything
  held is let go. Both controllers buzz on each toggle. One grip alone stays a God Hand's grab (and the left grip's
  boat D-pad), so it never toggles; nor does a toggle happen in a menu or while the handheld GamePad is out, and grips
  still held as a menu closes or the view is entered must be let go first (`vr_god_hands.h` `Toggle`, tested in
  `vr_test`). While a thrown Link is in the air he stays drawn. The log says each toggle ("[vr god hands] on with both
  grips ...") and when Link is hidden or shown.
- **Checked offline:** the hand mesh read and simplified from the real game files, posed on stand-in controllers and
  rendered from three views (thumbs up, palms in, fingers forward), and the generated shaders compiled.

## Character capture, pull and safe release (2026-11-22, the owner's spec, audited and completed)

Asked for: capture a character with the grip, pull it into the God Hand, hold it, release it with physics, and "God
Mode must NEVER deactivate immediately when the player releases a character ... until the character has completed its
release sequence and physically landed on a valid surface". "Reach" is the grab distance (the owner: "reach meant ...
the grab distance it can grab link from", not how far the hands push forward): the hands stay at the controllers.
Link is the character supported (the only one in the boat's Free Roam Camera).

- **Targeting**: each palm's ray (the yellow glow; both hands at once: the laser's second pair) within its grab
  distance (`vr.godHands.reachLeft`/`reachRight`, 25 m). Link is hit by his actual body collider (`daPy_lk_c::mCyl`,
  its cM3dGCyl at +0x118: base, radius +0xC, height +0x10, read each frame; widened 15 units plus 3% of the distance),
  with a round fallback if the values aren't believable. Not through the world: the game's line check, once a step,
  from the palm to him; a result counts only for the target it was made for, and a grip pressed before it came back is
  kept 0.2 s (taken once checked clear). The highlight: a glowing yellow ring round him (the ray's dot, at his size),
  gone when the ray leaves him; a light buzz as a hand comes onto him. Only Link, the boat and the whitelisted things
  are targets (no scenery).
- **Capture and pull**: the grip on a target only, one capture at a time (both hands can't take him). The pull eases
  from where he is to the hold in a time set by the distance (1,800 units/s, 0.3 s to 1 s), its path arcing 150 units
  up at once (out of the water his jump off the boat would put him in) with no instant lift; it follows the hand. Each
  step before his logic the game's line check runs from where he is to his next place: something solid in the way,
  he stops 20 units short of it until the line clears. His place, old place and speed are set before and after each
  of his steps and each frame: his own logic and AI can't move him. The game's flash effect (criticalhitflash 0x0010)
  marks the capture.
- **Holding**: out from the hand away from the eyes (`vr.godHands.holdOut`, 150 units) and under it
  (`vr.godHands.holdDrop`, 40): he is the game's size, and at the hand itself he filled the view and went through the
  hand. He turns with the hand, and tilts with it (his shape angle's pitch and roll, at most 0.6 rad each way; upright
  again when let go). The tether runs from the hand to him with the ring round him while held.
- **Release**: the grip let go, or a throwing motion (as the bombs'); his speed the hand's times
  `vr.godHands.throwScale`, at most 2,500 units/s; a flash (sibouflash 0x0016). The hand holding him losing tracking
  for 0.5 s lets him go the same way (never frozen in the air).
- **Landing** (once a step): his ground collider's own flags (dBgS_Acch m_flags, Link + 0x834: GROUND_HIT 0x20 for
  ground, a platform or terrain, whatever he is doing; WATER_HIT 0x800 / WATER_IN 0x1000 for water, his swimming
  actions 0x34-0x38 as a second word) and the boat's riding flag. The first touch is GOD_LANDING; landed after 8 steady
  steps (vertical speed under 2 units a step, moving under 6, the boat's own move taken off), 4 in water. A bounce goes
  back to falling. Touching 6 s without settling: landed (still in contact). A puff (siboupofu 0x0014) or a ripple
  (wp hamon01 0x003D) marks the landing, and both hands buzz.
- **The lifecycle** (`CaptureLifecycle`, tested): GOD_IDLE .. GOD_EXITING, each change logged. No early exit: while he
  is captured, pulled, held, falling or landing the both-grips toggle doesn't turn the God Hands off and the view's
  click doesn't change the view (both logged); a menu or an event that leaves the Free Roam Camera meanwhile doesn't
  turn them off either: they come back on with it ("kept on: Link is still in their care"). Sailing's views are kept by
  his session until his landing. Recovery: still falling after 12 s, or 3,000 units under the boat, put back 150 units
  over it to land there; never moved while on the ground (contact is his collider's flag).

After the headset run of 2b21c10 (2026-11-22):

- **Link not coming to the hand**: his execute starts with `current.pos = l_debug_keep_pos` and his angles from
  `l_debug_shape_angle` / `l_debug_current_angle` (decomp d_a_player_main_04.cpp 4084, saved at its end 4625), so a
  place written before his logic was thrown away and he went on falling (action 0x27, FALL) from the saved one; the log
  showed him 547 to 1,281 units from the hold. The held place and angles are written there too (`gh_hold_link_place`).
- **The boat never selected**: its centre is inside its own collision, so the line check to it always met the hull
  first. A hit within the target's own size of its centre is reaching it.
- **The freeze at the first turn-on**: the hands' vertex shader holds the four hand shapes as constants and took about
  a second to compile on the render thread (a 1,096 ms frame in the log). It is compiled on a worker thread now
  (`vr_god_hands_draw::prewarm`, started on entering the Free Roam Camera; 1,042 ms there), and the hands are drawn once
  it is ready.
- **The rays look like sunbeams** (asked for, with a picture): 7 cm wide, see-through warm white-gold, soft at the
  edges, with fine light streaks along them.

After the headset run of 18b0a26 (2026-11-22, the owner: the rays "should cast from your finger and only cast out
when you rotate your hand forward and point towards Link or an object ... if the arrow is anywhere on link it should
select him"; the halo "doesn't look like light"):

- **The finger's ray**: from the God Hand's index fingertip along the pointing finger (the controller's forward), cast
  only while the hand is turned forward (within about 75 degrees of where the head faces, not more than about 49
  degrees down) and only when it is on something it can take (Link, the boat; a whitelisted thing is looked for on a
  press). At rest, no ray.
- **What it is on, as seen**: the ray is drawn over the world, so what it covers in view is what it is on: some point of
  the ray within the grab distance inside the target's outline from the eye (Link: his body collider's height and
  width; the boat: 220 units), and the target itself within the grab distance. Link before the boat.
- **Light**: the ray and the halo are drawn as light added to the picture (their colour above their alpha), not as a
  painted see-through layer; the halo is a soft aura with faint rays round him.

Later the same day:

- **The throw** (the headset: "he just get dropped ... there is no velocity in the throw"; logged at 2,500 units/s and
  dropped all the same): his fall moves him across by his own `mNormalSpeed` (daPy_lk_c +0x6A14) along current.angle.y,
  and his execute takes his angles back from `l_debug_current_angle` at its start. A release now sets mNormalSpeed, his
  heading and its saved copy, and speed.y. The peak speed is taken over spans of three hand places (about 33 ms: one
  frame's span counted the hand's jitter, and every release went at the cap), times 1.5 and `throwScale`.
- **The camera audit, the swell**: the log line added for it showed the camera's height moving up to 183 units a second
  "following the boat": the boat rides the sea's swell (-140 to 141 in a run). With the God Hands on, the Free Roam
  Camera's height follows the boat slowly (4 s); its place across as before. The triggers' zoom and the stick's slide wait
  while the God Hands are on (a full hand on the grip pressed the trigger: "zoomed in as far as it goes" twice).
- **Third person** (asked for: "add god hands to 3rd person view too, same L + R grip and when it happens the God hand
  control over rides the players controls for the Dpad only"): the same both-grips toggle, off on entering third person,
  the same finger rays, capture, hold, throw and landing; the boat only while Link rides it (on land, Link and the
  whitelisted things). The hands are placed from the game's camera as the view is (`GhView`: its turn on the headset's
  space, the head's place not moving it). While Link is in their care the third-person camera stays where it was (it
  follows him otherwise). With the God Hands on, the right grip's D-pad is off (only it: every other control stays the
  player's). Link is never hidden in third person.

Not done: other characters; a tint on the character himself (the ring stands in); whether the four effects look right
in the headset; the 15 gameplay scenarios.

## The palm's ray and Link in the palm (2026-11-22, after the headset run)

- **The palm's ray** (asked for: "have a ray come out of the palm ... so the player can see if they are about to select
  the boat or link"): each palm points a ray along its facing (the left grip's +X, the right's -X: the inward palms).
  Open your palm toward what you want. **What the ray is on is what the grip takes**: Link first, then the boat; the
  whitelisted things are looked for along it on a grip's press. Before, the target was judged from the eye through
  the hand, which no one could see. The ray is drawn with the aiming laser (one beam): snapped to the centre of what it
  is on (Link or the boat) with the bright dot, or straight out 20 m with the dim dot. It shows a free hand's ray, the
  one on a target first, the right hand's if both or neither. The log says what each ray is on ("[vr god hands] the
  right palm's ray on Link"). Slapping the boat is unchanged (a swing through it as seen).
- **Link drawn into the palm** (asked for: "lets have the hand draw link into their palms when you hold down grip"):
  held, he moves from where he was taken to the palm in 0.3 s, then stays at the palm and turns with the hand. Let go,
  he leaves the hand at the hand's own speed. Before, he was held "as seen" at his distance, and seemed not to be
  picked up. He is at the game's scale there (about 1.4 m tall at the default world scale), close to your eyes.
- **Fixed after the next run (2026-11-22): he still wasn't held.** His place was written only after his own logic and
  in the camera's pass, so his model was placed by his own logic first (his jump off the boat) and drawn there; the
  palm's ray still found him by the boat while "held", and to the player he was thrown. Now his place (and old place)
  is also set before his logic each step (`god_hands_link_before`, from `link_executing`). Logged once a second while
  held: how far his own logic moved him from the palm ("Link held: his own logic moved him N units ...").
- **The ray is a yellow glow** (asked for: "a yellow glowing light ray cast not a red laser"): the laser's picture has
  a second set of parts, a warm yellow beam with a soft falloff round a white core and soft yellow dots, four times the
  laser's width (`vr_laser.h` `kGlow*`, `LaserView::glow`). The items' aiming laser stays red.
- **The tablet's touch with the God Hands** (asked for: "the god hands don't work with the tablet touch screen"): the
  touch used the controller's fingertip estimate, a normal hand's, where the larger God Hand's finger isn't. While the
  God Hands are shown, the touch uses the God Hand's own index fingertip (`index_tip`, model (12.0, 2.6, -6.6), measured
  from the game's hand shape). Logged when it switches ("touched with the God Hand's index fingertip").

## Stage 2: pushing and grabbing the boat (built 2026-11-22)

Judged as seen (the eye through the hand, `vr_god_hands.h`), through the Free Roam view's own mapping of the tracking
space into the world (`vr_head.h` `boat_view_mapping`), once per frame in the view's pass (`vr_game.cpp`
`god_hands_boat`):

- **Push:** a hand swung through the boat as seen, without the grip, at 0.8 m/s or more, gives it a drift the way the
  hand went, scaled by how much further the boat is than the hand (up to 2,500 units/s); the drift fades over about
  a second. A hand can push again after 0.3 s.
- **Grab:** the grip pressed with the hand over the boat as seen (its outline, about 220 units across its middle, plus
  0.06 radians) takes it. It stays under the hand as seen at its own distance; pushing the hand away or pulling it in
  moves it further or nearer (the distance goes with the hand's to the power 2.5); it turns with the hand's turn; it
  can be lifted up to 300 units off the water, never below it.
- **Throw:** let go, it goes with the hand's speed averaged over its last six frames (never one frame), scaled as for
  a push, and settles back onto the water.
- **The boat's own logic runs as always.** Its position (and its turn while held) is written over each frame only
  while it is held or drifting; Link rides along on it. Its sailing resumes as it was.
- **The camera stays still.** The Free Roam Camera follows the boat, so while the boat is held or drifts the camera
  holds its place (otherwise it would drag the view with the boat), then eases back to following over a second.
- **No conflicts:** the boat's grip D-pad is off while a God Hand holds the boat; a hand holding or taking the tablet
  doesn't grab; leaving the Free Roam view (or a menu, an event) lets go at once.

## Stage 3: the tablet from the shoulders (built 2026-11-22)

In the Free Roam Camera with God Hands on, the handheld GamePad is taken from **behind either shoulder** (a sphere of
26 cm behind and below each shoulder, `vr_handheld.h` `HandheldConfig::shoulders`) instead of the sides, which are
left to the God Hands' boat grab. The same tablet, touch screen and rigid hold; put away at the hips or with the
holding hand's trigger as always. The empty-hands rule doesn't apply there (no fighting, and Link holds the sail).

## Stage 4: Link (built 2026-11-22)

- **Grab:** the grip with a hand over Link as seen (about 70 units across his middle, plus 0.06 radians; he is
  checked before the boat, the smaller target) takes him. In his next execute the game's own jump off the boat is
  called (`daPy_lk_c::procShipGetOff_init`, `GC(0x02430EC0)`, in `vr_game.cpp` `god_hands_link_step`), so his riding
  state ends as the game ends it.
- **Held:** under the hand as seen, anywhere (no water floor), turned with the hand. His position is written each
  frame and after each of his steps, with his speed zeroed, so his own fall doesn't build up while held.
- **Let go:** he gets the hand's averaged speed, in the game's units per step (forward speed, heading and vertical
  speed), and his own fall carries it: dropped onto the boat, the game's landing check puts him back in his seat;
  into the sea, he swims.
- **The view carries on:** while he is held, and for 2.5 s after he is let go (or until he is back on the boat), the
  Free Roam Camera and sailing's views treat him as riding (`g_ghLinkSession`: `riding_ship`, `sail_state`). If he
  lands in the sea, sailing's views then end as always (third person) and he swims back.

## Stage 5: objects at sea (built 2026-11-22)

- **The whitelist** (`vr_god_hands.h` `kGrabbables`, the game's process names): bombs (`0x126`), pots (`0x1C5`),
  small rocks (`0x1C6`, `0x1C7`), barrels (`0x1C8`). Nothing else is taken.
- **Found** in the game's actor list (`g_fopAcTg_Queue`) only when a grip is pressed: the nearest whitelisted thing
  under the hand as seen, within 4,000 units. Things are checked first, then Link, then the boat (smallest targets
  first).
- **Held** under the hand as seen, its speed zeroed each frame.
- **Thrown** with a flight of the mod's own (`Flight`): the hand's averaged speed, scaled as seen, under gravity,
  until it is back at the height it was picked up from; then its own logic again. Most of these things don't move
  themselves at rest, so this keeps any from hanging in the air. A thing can be caught in flight.
- **Checked each frame** against the actor list while held or flying: gone (a bomb burst), it is let go. Leaving the
  view mid-flight puts it straight down where it would land.

## Testing in the headset

1. **Free Roam Camera:** both hands translucent and following the controllers; a fist on the grip; the camera's zoom
   and slide never move them.
2. **The boat:** swing through it (it drifts), grab it, move, push away, pull in, turn and lift it, throw it; the
   camera stays still meanwhile and eases back after; the boat sails on as before.
3. **The tablet:** behind either shoulder, grip and pull forward.
4. **Link:** grab him off the boat, hold him, drop him back onto the boat (he sits again), throw him into the sea
   (he swims; the view goes to third person after 2.5 s).
5. **Objects:** a barrel or a bomb near the boat: grab and throw.
6. Leave Free Roam while holding each of them: everything let go safely.

Logs: every grab, throw and release is in `wwhd.log` as `[vr god hands] ...`.

## Third person turned off (2026-11-22)

A headset run (build fc79752) crashed right after `GOD_CAPTURED` / `GOD_PULLING` on Link in third person: an access
violation reading guest address 0x32A (a null pointer plus 0x32A) inside the game's own drawing, under `dScnPly_Draw`
(025AF8A0), in game functions 025DA3C4, 025DF2C8 and 025DE2CC (`captures/crash-20261122-234253.log`). On the owner's word
("disable god mod in 3rd person view for now on all 3rd person views ... we need to fix it later on"), God Hands are off
in every third-person view (`kGhThirdPerson = false` in `vr_game.cpp`). The boat's Free Roam Camera keeps them. To
pick this up later: find what 025DA3C4 reads at +0x32A, and which of Link's fields the third-person hold writes (his
place, his angles, `l_debug_keep_pos`) leaves a pointer that drawing uses unset.

**Cause found (2026-11-23).** The crashing build (fc79752) was rebuilt exactly and its host frames symbolized
(`llvm-symbolizer`). The crash was not in the game: `vr::game::god_hands_boat`, called from the camera override
(`hook_024FFC40`, under `fopCam_Draw` 025DA3C4). At the faulting instruction, taking Link saved the boat's turn to hold
the boat still while he is held: `ld16(ship + kShipShapeAngle + 2)`. On foot there is no boat, `ship` is 0, and
0 + 0x328 + 2 = 0x32A, the crash's address. Fixed: the read only with a boat (`haveShip`), as every other boat read and
write in God Hands already is. Third person stays off (`kGhThirdPerson`) until the owner turns it back on.

**A shield in the God Hand (2026-11-23).** The God Hands draw only their own hand shapes. The shield was Link's own,
raised by the game: in third person the left grip is also the block (ZR held). The log shows "the left grip held: the
block (ZR held)" right after the God Hands turned on and as the left hand went for Link, so he raised his shield while
in or near the hand. With the God Hands on, the grips are now theirs alone in third person: no block, and the right
grip alone no longer presses D-pad up (the Wind Waker). The boat's grip D-pad was already left out
(`ghOnNow`).
The full audit of the grip controls against "the God Hand control overrides the D-pad controls while active": with
the God Hands on, all of these are now off: the right grip's D-pad (with the left stick, on foot and on the boat), the
left grip's D-pad (with the right stick, on the boat: it had been left on), the right grip alone as D-pad up, and the
left grip's block. They come back when the God Hands are turned off.

## Zoom while the God Hands are on (2026-11-23)

Asked for: "When God hands are on in 3rd person views let the triggers zoom in and out the camera, when you turn off
God hands the zoom resets." While the God Hands are on, the left trigger zooms in and the right zooms out, at the Free
Roam Camera's own pace (600 units a second at a full pull), on top of where the camera would be. It also works while a
hold keeps the camera still.

- **Free Roam Camera:** along its own diagonal, behind and above the boat, within its nearest and farthest (120 and
  2000 units from the boat).
- **Third person:** along the camera's line to Link, no nearer than 60 units and at most 2000 farther out. The triggers
  don't reach the game meanwhile (no R).

A trigger whose hand's grip is closed doesn't zoom (a full hand on the grip presses the trigger too). When the God
Hands turn off, or the view changes, the zoom goes back to 0 and the camera is where it would be without it (logged:
"zoom reset"). Third person needs the God Hands turned back on there (`kGhThirdPerson`).
When the God Hands go off, the triggers go back to their old mapping (asked for: "When God mode turns off the
triggers go back to their old mapping"): R in third person, the Free Roam Camera's own zoom on the boat, their bindings
elsewhere. Each trigger switches back once it has been let go, so a trigger still pulled as they turn off doesn't use
the item on R or zoom mid-pull (`g_ghTriggerWait`).

## The handheld GamePad in the God Hands' views (2026-11-23)

Asked for: "In God mode for all God modes let the players grab the tablet if they reach in on their own physical body
too," then "Use the same 1 grab zone for both grips." In the Free Roam Camera, and in third person with the God Hands
on, the tablet uses the one grab zone of every other view: the whole body but the back of the shoulders, the same for
both hands, the first grip pulled in it taking it. The behind-the-shoulder spot these views used is gone. Two guards
keep it from getting in the God Hands' way:

- A God Hand on Link or the boat, or holding one, doesn't take the tablet: its grip is the God Hand's.
- Both grips together are the God Hands' toggle. A grab not yet pulled out is let go when the other grip closes, so
  toggling with your hands at your sides doesn't pull the tablet out.

## Gate audit: views, God Hands, the grips, triggers and the tablet (2026-11-23)

Rule (the owner): a view's own controller mapping takes precedence; the God Hands take over only while they are on, and
everything goes back when they're off. "Third person" below means third person and the boat's Neck and Free Roam
views (`g_thirdPerson` is set in all of them). "Boat" means riding the boat in any view.

| Control | First person on foot | Third person / boat, God Hands off | God Hands on (Free Roam; third person when re-enabled) |
|---|---|---|---|
| Right grip + left stick: D-pad | the grip closes Link's hand | D-pad | off |
| Left grip + right stick: D-pad (boat) | n/a | D-pad | off (fixed 2026-11-23) |
| Right grip alone: D-pad up (Wind Waker) | n/a | on (third person, outside play) | off (fixed 2026-11-23) |
| Left grip: block, ZR (third person) | n/a | block | off (fixed 2026-11-23) |
| Both grips together | nothing | God Hands toggle (Free Roam only) | God Hands toggle |
| Triggers | their bindings | R in third person; zoom in Free Roam | God Hands' zoom (reset when off); each trigger back to its old mapping once let go |
| Right stick (Free Roam) | n/a | slides the camera | waits |
| Tablet (handheld GamePad) | taken on a reach | **not taken** (fixed 2026-11-23: it came out with the grip) | taken on a reach; not by a God Hand on or holding something; the toggle wins over an unpulled grab |
| Tablet already out | stays | put away | stays |
| Sword draw, item wheel | as before | sword draw never (`sword_gates`); wheel only in the Neck view (asked for, 2026-11-06) | as off |

Code: `taken_in_view` (vr_handheld.h) and `update_handheld` for the tablet; `ghOnNow` in the pad mapping for the grips
and triggers; `update_god_hands` for the zoom and the triggers' hand-back.

## The boat picked up and thrown as Link is, Link riding on it (2026-11-23)

Asked for: "the boat when we pick it up in God mode It doesn't get picked up the same way link does and it doesn't get
thrown either. Also when we pick up the boat and link, link should stay on the boat not fall off."

**Before:** the boat held stayed at its own distance under the hand as seen, kept within 300 units over the water. Let
go, it only drifted across the water with the hand's averaged speed, with nothing up or down. Link on it was not moved
with it.

**Now:**
- **Taken:** the boat is pulled into the hand's hold over the same time as Link's pull, arcing up 120 units at once.
- **Held:** at the hold as Link is, 180 units further out (it is larger), never under the water, turned with the hand.
- **Thrown or let go:** the hand's peak speed, as seen at its distance, times Link's throw boost and `throwScale`, capped
  as his. It flies under gravity (700 units/s²) down to the water it was on, then glides on with its speed across (the
  drift), with the game's water-landing effect.
- **Link on it when it is taken:** his place on the deck, in the boat's frame, is taken then. He is kept there, turned
  with the boat, every frame and before and after each of his steps, until the boat is down on the water again. The log
  says once a second whether the game still has him riding it.
- **God Hands turned off mid-carry or mid-flight:** the boat is put down on the water where it is, Link with it.

**Not known until a headset run:**
- whether the game's own riding keeps him on the boat once it is down;
- whether the boat's own logic fights the held place;
- a throw ignores islands: it comes down at the water's height.

**The boat stuck at sea level (headset, 049530e).** "The boats height never changed it's locked to the sea level and
can't get higher that it's jump distance." The cause is in the boat's own logic step (decomp `d_a_ship.cpp`,
`daShip_c::setYPos` at 024754D8, called from its execute): unless its flying state flag is set (`daSFLG_FLY_e`, bit 1 of
`mStateFlag` at +0x644), it holds the boat's height between 60 below and 40 above the sea surface every step. God
Hands wrote the height in the camera's pass only, and the next step put it back; its place across was left alone, so it
moved across but never up. Now, while held or thrown, the boat is in its own flying state (the one its hop uses), its
landing flag cleared and its own speed zeroed, so that step leaves its height alone. Once the flight is down at the
water, the boat lands by itself as after a hop (the step clears the flag). The log says so once per carry and gives
the boat's height over the water once a second.

## Gate check: God Hands changes only in God Hands (2026-11-23)

Asked for: "Make sure any changes we make are gated to God mode, other wise it could break gameplay."

| Change | What gates it |
|---|---|
| Grabs, slaps, throws, the boat's carry and flight, Link's ride | `god_hands_boat` returns at once while the God Hands are off; their states only start from a God Hand's grip |
| The boat's flying flag (its sea-level hold off) | only while a God Hand holds it or it is in a God Hands throw |
| Link's place written before and after his step | only while a God Hand holds him or he rides a carried boat |
| Turned off, hidden, a menu, an event, the view changed | `god_hands_reset`: the boat put down on the water (the game lands it, clearing the flag), Link let go, the camera freed |
| Grip D-pads, block, D-pad up | off only while `ghOnNow` |
| Triggers' zoom, the Free Roam Camera's zoom and slide paused | `g_ghOn`; the zoom back to 0 when off |
| Triggers back to their mapping | `g_ghTriggerWait` set only while on, cleared once let go |
| The camera held and its height smoothed | `g_ghOn` / `g_ghCamHold` (God actions only) |
| Tablet: a busy God Hand, the both-grips toggle | `g_ghOn` (the toggle's cancel tightened to it in this check) |
| Third person | `kGhThirdPerson = false` |

Not God Hands changes, and gated to the handheld GamePad being out: the tablet at Link's hands, its depth and his drawn
hand, the pointers, the reach and the body-shaped grab box. The tablet in third person and the boat's views only with
the God Hands on was asked for separately.

**Third person on again (2026-11-23).** Asked for: "god hands don't turn on on 3rd person view L + R grip should toggle
them on but it doesnt." They had been off since the crash (`kGhThirdPerson`); its cause was found and fixed (the boat's
turn read only with a boat). `kGhThirdPerson = true`: both grips toggle them in third person, on foot and on the boat.
Not yet headset-tested there since the fix.

## The freeze at the turn-on (2026-11-24)

The owner: "god hands froze my game again". The log: at the turn-on with both grips the render thread made the God
Hands' pipeline (`[vr god hands] pipeline made (format 43, 6594 vertices)`), its longest batch 1898 ms. Their shaders
were made ahead on a worker thread, the pipeline not: the driver builds its vertex shader, which holds every hand
shape as constants (Link's own open hands added 2026-11-23 for the tablet's touching hand made it larger), at its
first draw. The game went on afterwards (grabs and throws logged), so the freeze was this wait, not a hang.

Now `vr_god_hands_draw::prewarm_pipeline` makes it on a worker thread once a session, from the first VR frame (the eyes'
format), whether or not the handheld GamePad is on. Until it is ready the God Hands are not drawn (never waited for).
The log says where and how long: `pipeline made (...) in N ms on a worker thread ahead of the first turn-on`, or `on
the render thread (the game waited)` for any other format.

## Link stuck in the air after a quick let-go; the sun and moon thrown with the boat (2026-11-24)

The owner's log (a Windows tester build, f9a24c7): "I threw Link off somewhere away from the boat and he never came
back or I never took control of him again and I was just stuck with the boat". Link was taken off the boat and let go
0.2 s later, still in his own jump off it (SHIP_GET_OFF 0x90): "released Link: action 0x90 (in the air), vertical
speed 0.0". That procedure has no fall of its own, so he hung there: GOD_FALLING for good, the 12 s recovery putting
him back over the boat each time (still in 0x90), and meanwhile the God Hands, the view and the right stick's click all
waited for a landing that never came ("not turned off: Link is still in their care"). Throws held longer landed: his
jump off had ended by then.

Now, let go (or at the recovery) in a boat procedure (0x86 to 0x91) while not riding the boat, he is put in the game's
fall (`gh_fall_from_ship_proc`, procFall_init, as a swimming Link is while held) and lands as any fall: in the water
he swims, the boat's views end and he is the player's again. Logged: `Link let go in a boat action off the boat (0x90):
put in his fall (...)`.

"When you throw the boat the Moon and the Sun get thrown along with it": the sky's logic places the sun, the moon and
the lens flare 8000 units from the game camera's eye, and the VR drawing aimed them from the head's eye. In the Free Roam
Camera (the God Hands holding it still while the game's camera flew on with the boat and Link) the whole gap between the
two moved the sun's direction. While drawn, they are now moved by that gap (interp.cpp `sky_gap`, `SkyShift`), so they
lie from the head as they do from the sky's eye, and put back after. In first person the gap is small; the sun and moon
now sit exactly in the sky's direction there too.

## In the desktop window (2026-11-26)

The owner: "Can't see God Hands when recording in the Game Preview window". The hands were drawn only into the headset's
images (`vr_vulkan.cpp` `record_eyes`); the desktop window composes its picture from the eye pictures itself
(`present.cpp` `desktop_view_quads`), before the hands go on, so a recording of the window never had them (the handheld
GamePad had the same gap until 2026-11-21, docs/VR_HANDHELD_GAMEPAD.md "In the desktop window").

Now `vrvk::handheld_into_window` draws them too, after the window's picture is composed: for each part of the window
showing an eye's picture, as that eye saw them (`vr_god_hands_draw::draw_in`: the eye picture's box as the viewport, the
part shown as the scissor), in the headset's order (with the tablet out, the hand holding it before the device, the other
after). One small pass per part, on the render thread (the owner's OK: "Yes, add it"), only while the hands are shown;
not in HDR output, nor over the other eye's blended overlap (as the tablet).

**No freeze:** the window's picture has its own format, so it needs its own pipeline (1.9 s to make on the render
thread, the turn-on freeze of 2026-11-24). It is made on a worker thread the first time the hands are shown, and they
are left out of the window until it is ready (a moment); the render thread never makes it. The log says once
"pipeline for the desktop window (format N) being made on a worker thread", then "drawn into the desktop window too".

**Tested:** the renderer smoke (`WWHD_TEST_GAME_DIR=<game> wwhd --renderer-smoke`) checks the hands drawn into a part of
a larger picture are the same, pixel for pixel, as drawn alone at that size, with nothing outside the part or the
scissor. Not yet seen in the headset's desktop window.

## Slapping and selecting made easier (2026-11-26)

A player's feedback: "slapping the boat around is too hard now", and "it's a bit hard to select the boat and or Link. You
have to angle your hand slightly down to highlight them". Built from the code and the controller's logged measurement;
**not tested in the headset yet**.

**Slaps.** Since 2026-11-25 a slap was refused for any hand "pointing" (facing forward within about 75 degrees either
side and up to 49 degrees down) or with its ray on a target, to stop a reach out to select from throwing the boat. An
open hand swung at the boat faces forward, so nearly every slap was refused. Now a slap is told from a reach by the
motion (`god_hands::slap_swing`): the hand moving at least `vr.godHands.slapSpeed` (1.2 m/s) sideways, down or up, and at
least `vr.godHands.slapAcross` (1) times its speed forward or back along where the head faces. A reach forward to point
never slaps; a swing does, pointing or not, its ray on the boat or not. Still never the tablet's hand or one in the
tablet's grab zones, still the open hand only, through the boat as seen, 0.3 s apart. Forward is judged flat from the
head, not along the eye's line through the hand: a reach out from the chest, the hand starting well below the eyes,
moves mostly across that line and would have passed for a slap.

**Selecting.** The finger's ray ran along the line through the fist (the grip pose's forward). The PS VR2 log measures
the controller's own pointer (OpenXR's aim pose, what menus, the bow and the sword aim with) 60 degrees below that line,
so players aiming the way they aim a controller had the ray above what they meant. Now:

- the ray is tilted down by `vr.godHands.rayPitch` (30 degrees, half way to the controller's pointer; F1 "Cyclos Hands
  pointing angle", 0 to 60): the pointing test, the candidates and the drawn ray all use it;
- pointing reaches 65 degrees down (49 before: from the Free Roam Camera the boat is often well below);
- the near miss still selecting is 5 degrees past a target's outline (`vr.godHands.targetTolerance`, 3 before; F1
  "Selection forgiveness").

The hands as drawn are unchanged (their fingers still along the fist's line); the ray shows only on a locked target.

**The log** (a test run): "the boat pushed by ... (the hand N m/s across, N forward/back; its ray on the boat)" for each
slap; "the left/right hand crossed the boat without pushing it: <why> (across, forward/back, the limits)" at most twice
a second a hand for a swing through the boat that didn't slap; with `WWHD_GH_TARGET_LOG=1`, each lock, switch and loss
with how far the ray was on the target (its share of the outline, the tier).

## The right stick turns about the head while the hands are on (2026-11-26)

The owner: "when the god hands are out in free roam boat view ... the R-stick camera control should go around the players
head similar to how first person VR mode works and not the boat any more. When hands turn off then the R-stick control
camera goes back to rotation around the boat". Before, with the hands on the right stick did nothing (the camera's slide
waits while they are on).

Now, in the Free Roam Camera with the Cyclos Hands on (`vr_game.cpp` `free_roam_head_turn`), the right stick turns the
view about the head as the neck view does (`HeadController::boat_turn`; smooth at `vr.smoothDegreesPerSecond` or snap by
`vr.snapDegrees`, as `vr.turn` says). The hands' mapping turns with it (`boat_view_mapping`), so what they point at and
hold stays under them as seen. When the hands go off, the view faces the bow again (`boat_turn_reset`, the owner's
choice) and the stick slides the camera as before. A new or resumed Free Roam Camera begins unturned. The log says
"the Cyclos Hands on: the right stick turns the view about your head" and "... off: the view faces the bow again".
Built and unit-tested; **not tested in the headset yet**.

## A thrust pushes the boat forward (2026-11-26)

The owner: "in and out motion (reference sword thrusting) with god hands should push the boat forward, similar to how
slapping hits it side to side". Built and unit-tested; **not tested in the headset yet**.

A thrust (`god_hands::thrust_push`): the open hand moving forward from the head (flat) at `vr.godHands.thrustSpeed` (1.6
m/s, the sword's swing start speed) or more, at least `vr.godHands.thrustForward` (0.8, the sword's stab share,
vr_swing.h kStabForward) of its whole speed forward. The hand must be over the boat as seen (its outline and the grab's
margin) or its ray locked on it: a thrust moves along the line of sight and hardly crosses the boat, so the slap's
sweep test doesn't see it. The boat is pushed along the hand's push (`seen_velocity`, capped at 2,500 units/s, 0.3 s
apart, as a slap). Never the tablet's hand, one in the tablet's grab zones, or a closed grip.

Faster than the sword's stab (about 0.7 m/s there): at that speed a calm reach out to point at the boat would push it,
the fling of 2026-11-25. If a quick reach to select still pushes, raise F1 "Thrust speed". The log: "the boat thrust
away by ... (the hand N m/s forward of N)" for each thrust; "moved forward over the boat without thrusting it: <why>"
(at most twice a second a hand) for a forward move of 0.8 m/s or more that didn't push, so a run shows the speeds of
real reaches and thrusts.

## The camera's height while the hands are on (2026-11-26)

The owner: "god hand camera keeps going up and down with the waves, how do we fix it but still keep it tracking the
boat?" (asked what moved: "the horizon and sea"). Three tries that day added rules on top of the 4 s height follow of
2026-11-22: a 20 s average with a catch-up past 400 units (8531e863: a +-300 swell's crest set the catch-up off, "it
actually goes up and down more now"), the height held at that average (d7ebbd00), the thrown boat left out (759bad8a:
"the camera just sinks under the boat when we turn it on and even when its back in place its bobs up and down ...
they are just a patch work of rules but doesn't really address the core issue"; "remove all your rules"). All removed.

**What the last run's log showed:** with the height held, the camera's height moves left in it were the hands' own
trigger zoom (-149, +608: along the camera's diagonal, so up and down) and one core bug: **the zoom went on twice while
the camera was held still**. A take, slap or thrust holds the camera (`g_ghCamAt`); the point held already had the zoom
in it, and the zoom was added again after, so at a take with the zoom at +608 the camera jumped up 389 units in a second,
and zoomed in it dropped towards and under the boat; letting go eased it back. Now the point held is the one before the
zoom (`god_hands_boat`'s `camAt`), and the zoom is added once.

**The height** (the owner's choice, "Height locked when on"): while the hands are on, the camera's height is locked where
it was the frame they came on (no jump), with no exceptions; the camera follows the boat across the water and turns with
it, and the sea and the boat rise and fall in front of it. With the hands off it follows the boat's height exactly. The
log: "the camera's height locked at N while the hands are on" and "... follows the boat again (the hands off)".

**Measured in the headset** (the owner: "its still moving on its own ... did you even look at the code in aggregate";
a run with a per-frame trace, since removed): with the hands on and no input, every second, the camera's anchor held at
its locked height (0 units of change), and so did every view the game drew with: j3dSys's at each pass's start and
after the head-tracked camera_draw, and the view the sky dome is placed from (d_a_vrbox.cpp: the view's inverse view
matrix), within 1-3 units of the head's own movement. The interpolation's exact pre-run (camera_draw without the head,
interp.cpp exact_prerun) never ran in VR and its view was never put back; no frame was drawn by another view's code. The
boat meanwhile rose and fell 29 to 212 units within single seconds (-271 to 193). What moves is the boat and the sea on
the swell; the camera is still.

**Then, the same day: as the Free Roam Camera.** The owner: "god hand camera is worse then the free roam camera for
tracking the height of the boat, just made god hand camera for boat height tracking the same as in free roam". The lock
is removed: with the hands on the camera's height follows the boat's exactly, as without them (`boat_level_to_world`,
the boat's turn and place, no pitch or roll). What stays: the zoom applied once (the held point before the zoom), and
the camera held still, as before, while a hand holds or pushes the boat, easing back after.

## Slaps and thrusts easier (2026-11-26)

The owner: "its too hard to push the boat forward or slap it around". The logs of that run and the one before: slaps
refused as too slow at 0.78, 0.80, 0.80, 0.93 and 1.04 m/s across (1.2 needed; the ones that slapped were 1.66 to 11.36),
thrusts at 0.82, 1.15 and 1.16 m/s forward (1.6 needed; 1.64 and 1.79 thrust). A reach in them (0.41 across, 0.95 forward)
was refused by the across-over-forward share, not the speed. Now `vr.godHands.slapSpeed` 0.75, the sweep through the boat
judged from 0.75 m/s (`kGhPushSpeed`, 0.8 before, so the 0.78 swing is judged at all), `vr.godHands.thrustSpeed` 1.1.
The shares are unchanged: a slap more across than forward, a thrust 80% forward and aimed at the boat. **Not tested in
the headset yet.**

## The rays in the desktop window (2026-11-26)

The owner: "the god hands appear on vr view port now but the rays they cast don't appear on vr view port". The rays
(each hand's beam and its dot, the ring round a targeted Link, and the bow's aiming laser: vr/vr_laser.h) are OpenXR quad
layers: the compositor lays them over the eyes' pictures, so the desktop window, which composes the eyes' pictures
itself (present.cpp), never had them. Now `vrvk::handheld_into_window` draws the same quads into the window after the
hands, for each eye part it shows (`vr_laser_draw::draw_in`: each quad two triangles sampling the laser's own picture,
uploaded once, blended premultiplied as the compositor does). The quads come from one function for both,
`vrvk::laser_quads`, from the rays as they are now (the window is drawn before the headset's layers are set up for the
frame). Its pipeline is made on a worker thread, never on the render thread: until it is there (the first moments) the
rays are left out of the window. One small pass per eye part, only while a ray is shown; not in HDR output. The log
says once "the rays drawn into the desktop window too". Renderer smoke: a dot and a beam into a part of a larger
picture the same, pixel for pixel, as drawn alone, nothing outside the part or the scissor. **Not tested in the
headset yet.**

## Link easier to pick over the boat (2026-11-26)

The owner: "make it easier to the player to select link, right now its hard to alternate between selecting link and the
boat, see what other fixes we have done for this in the past". Those: Link tried first with a widened outline
(fa819319: he covered most of the boat), Link only on his body, else the boat (c32eb643), the targeting states with a
smaller target over a larger one (d23bdbb8), a near miss just off him over the boat picks him, within the inner half of
the tolerance (7d5b8aca), the ray tilted down and the tolerance 5 degrees (3a305a65), and that near miss kept at a fixed
1.5 degrees so the hull beside him stays the boat's (the same day). The run's log: rays on Link 7 times, on the boat 26.

Now (`god_hands::near_over`) the band past Link's outline where he wins over the boat under him is 0.6 of his outline as
seen, never under 1.5 degrees: from the Free Roam Camera he is a few degrees across (about 6.7 at the nearest zoom), so
the fixed 1.5 degrees was a thin ring to hit coming from the boat. The hull 130 units from the boat's middle (2.5 of his
outlines from his centre, past the band's 1.6) stays the boat's at every zoom; once Link is locked his outline is kept
1.15 wide as before, so leaving him for the hull is as quick as reaching him. vr_test: a ray 1.4 of his outline from his
centre picks Link from idle and from the boat locked, the hull the boat, ten times back and forth, at 400, 800 and 1500
units. Built from the rules, without a targeting capture run (the owner: "Fix it now"); **not tested in the headset yet**.

## The owner's settings as the defaults (2026-11-28)

Settings format 37: grab distance 60 m each hand (25), selection forgiveness 10 degrees (5), throw strength 1.96 (1), slap
speed 0.5 m/s (0.75), thrust speed 0.8 m/s (1.1), thrust forward share 0.72 (0.8). Saved settings still at an earlier
default take them (a value chosen stays). At these a hand moving forward over the boat at 0.8 m/s, a brisk reach to
select included, thrusts it. `kGhPushSpeed` (0.75 m/s, the hand's whole speed) is unchanged: a slap below it isn't judged.
