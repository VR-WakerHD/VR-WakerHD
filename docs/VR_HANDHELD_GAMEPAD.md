# Handheld GamePad

The **handheld GamePad** puts the Wii U GamePad's screen on a 3D handheld device you take from your hip. It shows the
game's own GamePad screen, and you touch that screen with your other hand's index finger: the game's own touch screen
works there (dragging items onto X, Y and R, the map, the bottles). It is the default GamePad screen setting
(`vr.gamepadScreen` handheld, from settings format 30).

The **menus opened with a button** (pause, items, map, bag) still show the floating GamePad panel exactly as before.
While the device is in your hand they show on its screen instead. The **VR settings menu** always keeps its floating
panel. The **item wheel** is a separate feature and is unchanged.

## Using it

1. **Take it out:** with empty hands (no sword, shield, bow or item out), reach either hand onto either side of your
   body, anywhere but the back of your shoulders: your chest, stomach, side, waist, hip or thigh. **Seated, your lap
   counts too** (your thighs in front of you, out to the knees); seated means `vr.posture=seated`, or your headset is
   under 1.35 m above the floor. The controller buzzes lightly when the hand is there. Press the **grip** and pull the
   hand away about 4 cm, any direction. A hand that was already resting there has to move (4 cm) first, so a stray
   grip doesn't take it. Let go of the grip before it is out and it stays put.
2. **Hold it:** once out it stays in that hand; you can relax the grip. It comes out facing your eyes squarely and
   upright, and from then on it is held rigidly in your hand like a real object: only your hand moves or turns it, and
   moving your head doesn't.
3. **Touch it:** with the other hand, put your index finger on the screen. The touch starts on contact, follows a drag
   and lets go when the finger lifts. A soft glow on the screen follows your fingertip as it nears, brighter on
   contact, and the game's own buttons show their pressed look as you touch them. The controller ticks on each touch,
   never during a drag.

The touch is the game's own: touching Map opens the map, touching an item selects it, dragging an item onto X, Y or R
sets it, as on the Wii U GamePad. Nothing of the menus is rebuilt for VR.
4. **Put it away:** bring the hand holding it back onto your body, anywhere you could take it out from: your side,
   hip, waist, stomach or chest. Your lap doesn't count, so you can read it in your lap. The controller gives a firm
   buzz there, then a light tick every 0.4 s while you stay, and the device shows it is ready. **Press the grip** and
   it goes away. Nothing happens by a timer. Or press the **trigger** of the hand holding it, from anywhere.
   (Just after taking it out your hand is still on your body: it gets ready only once the hand has left the body.)

Link's holding hand stays **open** on the device and is held to it as the sword is to his hand. His palm rests on the
outside of the near grip, facing the screen, with his fingers up the grip and his thumb on the front. The hand turns
with the device: its turn comes from the device, its place from your controller. As the device comes out of the holster
the hand turns onto it. (How far the fingers close round the grip is to be tuned later.)

While you hold it, that hand's grip and trigger belong to the device: they don't draw the sword, open the item wheel or
press the game's buttons on them. Neither the holding hand nor the touching finger counts as a sword swing.

## How it works

| Part | Where |
|---|---|
| Holster, held pose and touch (pure logic, tested in `vr_test`) | `runtime/src/vr/vr_handheld.h` |
| Each pad read: gestures, haptics, the holding hand's buttons held back, the touch | `runtime/src/vr/vr_game.cpp` `update_handheld`, `sync_input_locked`, `filter_pad` |
| The 3D device drawn into both eye pictures | `runtime/src/gfx/vulkan/vr_handheld_draw.cpp`, called from `vr_vulkan.cpp` `record_eyes` |
| The floating panel hidden while it is held | `vr_vulkan.cpp` (the GamePad panel's placement) |
| Settings | `vr_config.h` (`vr.gamepad.*`, [VR_SETTINGS.md](VR_SETTINGS.md)), the VR menu and the launcher |

- **The grab zone** is found as the item wheel's shoulder and the sword's draw are: from the head, turned by the body's
  yaw. It is the whole body except the back of the shoulders (since 2026-11-22; before, only each side below the
  armpit). Below the armpit it runs across the whole body, down past the hips, out about 48 cm to each side, and from
  55 cm in front of the head (a reclined seat puts the hips ahead of it) to 30 cm behind: the sides, the stomach, the
  hips, the thighs, the lower back. From the armpit up to just below the chin it covers the front only, up to 30 cm
  ahead of the head: the chest, the neck, the front of the shoulders. The back of the shoulders (behind the head's
  centre and above the armpit, near the shoulder) belongs to the sword's draw and the shield hand's item, and those
  two now only start there, not in front of the neck (`vr_sword.h` `behind_shoulders`). The side the hand is on picks
  the hip it comes out of. Each reach is logged ("[vr] handheld GamePad: ... hand in the whole-body grab zone"). It
  follows you as you turn, walk and lean. No hip trackers are needed. A hand moving faster than
  1.2 m/s doesn't take the device (an idea from BetterVR's Sheikah Slate), and neither does a hand while Link holds
  anything (the zone is large, so a block or the bow's string there must never take it out) or a hand busy with the
  item wheel. "Grab zone size" (`vr.gamepad.holster.zoneScale`) grows or shrinks it.
- **The gesture:** holstered, reaching (a hand in the zone), grabbed (the grip pressed there), drawing (pulled 3 cm or
  more from where it took hold), held, returning (held at a hip), holstered. The hand's grip and trigger become the
  device's only once the pull starts, so a grip held in the zone without pulling (the boat's grip D-pad) still works.
  Hysteresis keeps a hand at the zone's edge from flickering in and out. Putting it back stays at the hips (or the
  trigger), so holding it in front of you never puts it away.
- **Held rigidly:** its turn is taken once, facing the head, as it comes out; then it moves and turns only with the
  controller (`vr_handheld.h` `attached_pose`), so the head's movements never move it.
- **The touch** uses the controller's pose: the fingertip is a point ahead of the fist (`vr.gamepad.touch.fingertip`),
  a small sphere (`fingerRadius`). Its states are idle, hovering, touching, dragging and releasing. It touches when the
  finger's surface reaches the screen (6 mm from the fingertip's centre by default) and lets go 10 mm further out. Only a finger coming from in front touches; sliding off the edge, pushing
  through the device, losing tracking, putting it away or opening the VR menu always lets go. The touch reaches the
  game as `input::PadState` touch, tx and ty, the same way the GamePad window's mouse does. `VPADRead` turns it into
  the GamePad's touch panel values, and the calibration calls turn those into the game's screen pixels
  (`runtime/src/vpad_touch.h`). `vr_test` checks the whole path from the finger to those pixels, at the corners, the
  centre and the edges, with the device turned.
- **Hover highlighting** is a glow under the fingertip, not the menu button under it. The game only learns of a finger
  once it touches, because the Wii U GamePad couldn't sense a hovering finger. Lighting the exact button while
  hovering would need every GamePad screen's button layout read from the game.
- **Drawing:** a rounded slab with the screen set into a dark bezel, a camera dot, and a rounded grip at each end, after
  the owner's mockup. The mesh is about 4,000 vertices, built once and kept in the vertex shader, so there are no
  buffers. One small pass per eye draws into the headset's image after the eye picture: back faces culled, parts drawn
  far to near, no depth image. The screen samples the game's GamePad picture where the game drew it, with no copy. Link's
  hands' layer goes over it, so the holding hand and the touching finger show in front of it.

## Not yet tested in the headset

Everything above is built and unit-tested, but not yet tried on a headset:

- **The grip pose:** where the device sits in the hand (`vr.gamepad.gripOffset`, `vr.gamepad.gripRotation`) and how far
  ahead of the fist the fingertip is.
- **Culling:** if the device looks inside-out, `WWHD_VR_HANDHELD_CULL=ccw` (or `none`) is a test aid.
- **Behaviour:** the gestures' thresholds, and whether the touch lines up with what the finger sees.

## Limitations

- **Depth:** the device is drawn over the world's picture, so a wall closer than the device in your hand doesn't cover it.
- **Smooth turning at a capped frame rate:** the view's turn correction can make it lag the hand slightly.
- **Older GPUs:** it isn't drawn on devices without dynamic rendering (the log says so).
- **Hand tracking:** with hands instead of controllers, the fingertip is still estimated from the hand's grip pose.

## The GamePad's draws while it is held (2026-11-21)

A player: with the device out, the menu opened with the menu button did not appear on it.

- **Cause:** a performance shortcut leaves out the game's GamePad draws while the GamePad screen is seen nowhere
  (`unseen_gamepad_draw` in `gx2_core.cpp`; about 150 draws a frame).
  - "Seen" counted only the floating panel (`display_vr_gamepad_unseen(!want && ...)` in `vr_vulkan.cpp`).
  - The panel is hidden on purpose while the device is in the hand, so the menus and the item screen were never
    drawn into the picture the device shows. Only the GamePad picture's clears and copy ran.
- **The menu is on that picture:** a desktop run with Plus pressed has the Items, Map and Bottles menu on the GamePad
  picture, and "Pause. Look at the Wii U GamePad." on the TV.
- **Fix:** the screen counts as seen while the device shows it (in the hand, or coming out or going back). Logged as
  `[vr] GamePad screen on the handheld GamePad: drawn` and `seen nowhere: its draws left out`.
- **Cost:** the GamePad's own draws run only while the device or the panel shows them.

## Touches that never reached the game (2026-11-21)

The same player's logs (build `aec4c51`): every one of 17 touches let go on the next update, "the finger went through
the device".

- **Cause:** a touch let go once the finger was 5 cm behind the screen (`Touch::kThrough`). With nothing to stop it, a
  poke carries straight on: 5 cm in about 50 ms at 1 m/s. That is less than two of the game's touch reads (30 a
  second), so taps on the menu's tabs and items were lost.
- **Fix** (`vr_handheld.h` `Touch`):
  - a finger may go 15 cm through (the whole hand) before it lets go;
  - every touch lasts at least 0.1 s (`kMinHold`): one let go sooner stays down where it touched until then;
  - `vr_test` covers a poke at 1 m/s straight through, a two-frame tap, and a long touch lifted.
- The shortcut above was probably not this player's problem. Its counter line (`GamePad draws unseen`) is in none of
  their logs, nor in any earlier log: the buffer it watches seems never to be the one drawn, so the GamePad picture
  was drawn all along. Its fix stays, as it is right if it ever does skip.

## Its look (2026-11-21)

After the owner's mockup ("Tingle Tuner v.2"), updated 2026-11-23 to its v.2.0 (`examples/TT_2.0.webp`: "v.2.0" on
the plaque, the gears below the speaker and below the screen gone). The offline render of
the device as the game draws it:

![The handheld GamePad, front](images/handheld-gamepad-front.png)
![The handheld GamePad, turned](images/handheld-gamepad-angle.png)

- **Shape** (`vr_handheld.h` `build_mesh`, `DeviceSize`, `FaceLayout`):
  - a wooden slab, 27.2 x 14.5 x 1.8 cm, with no horns: the hands hold its ends, as in the mockup;
  - the screen, 16.4 cm across (about 61% of the width, as measured from the mockup), centred;
  - standing on the face: the brass bezel's four bars, the D-pad (two bars), X Y A B, START and SELECT.
- **The face's picture** (`vr_handheld_skin.h` `paint_skin`): painted once from shapes on a thread of its own, at
  1536 x 819, sRGB, with the brass marked in its alpha for the shine. No picture files. It has:
  - planks with grain, seams and joints;
  - the brass trim, corner caps and rivets;
  - the screen's dark band and the bezel;
  - the Triforce;
  - the plaque: Tingle's portrait over "TINGLE TUNER v.2.0". The portrait is the project's own art (cut from
    `examples/tingle.webp` into `runtime/assets/handheld/tingle_portrait.png`; `tools/handheld_portrait.py` turns it
    into `vr_handheld_portrait.h`), compiled into every build, so no file needs shipping. A picture at
    `handheld/plaque.png` beside `wwhd.exe`, if there is one, replaces the whole plaque: 4.0 cm wide, its outer edge faded into the wood. It is read once, on the painting thread; a missing or bad
    file leaves the painted plaque (the log says which). `handheld_render --plaque FILE.png` shows it offline;
  - the D-pad's well and arrows, and the speaker grille;
  - three gears at the top right;
  - the buttons' letters, and the START and SELECT labels.
- **Drawing** (`vr_handheld_draw.cpp`): every face that looks out of the front shows the picture where it lies, so the
  letters land on the buttons' tops. The sides and back are wood with a faint grain, the brass shines, and the screen
  shows the GamePad picture as before.
- **The holding hand:** the palm is on the slab's near end, half its depth behind the face (`vr.gamepad.gripOffset`
  0.142, 0, 0.009; 0.15, 0, 0.026 on the first design's horns).
- **Checked:**
  - `vr_test`: the mesh's winding, its parts on the face and off the screen, and the picture's brass, wood and band;
  - `wwhd.exe --renderer-smoke` with `WWHD_VK_HANDHELD_SMOKE=1`: the shaders compiled and the pipelines made through
    the game's own path;
  - `handheld_render SCREEN.png OUT.rgba [W H YAW PITCH]`: the render above, the same mesh, picture and lighting with
    a GamePad picture on the screen.


## After the 2026-11-23 headset run: the double hand, seated grabs, putting it away

From the run's log and video (a Windows build of `f9a24c7`):

- **"Weird double ghost hand", "harder to select things with the red dot."** The touching hand's cut-out in the device
  (`depth_shape`) always used the left hand's shape, and the touch used the left hand's index fingertip. For the right
  hand, the usual touching hand, both were its mirror image (his drawn hand joints aren't mirrored: the log shows
  determinant +1 for both). So the video showed a hand-shaped hole showing the room beside his real hand, and the touch
  (the red dot) followed the mirror hand's fingertip, not the finger you saw. Now each side uses its own shape and
  fingertip: left from the mirrored model, right as modelled, as the God Hands draw them.
  **This was not the cause** (the next run's video showed the same ghost hand; see "The ghost hand's real cause" below):
  the game's right hand is its left one mirrored, so mirroring changed nothing that mattered.
- **Taking it out seated.** The grab zone was the standing body: its front at most 15 cm ahead of the eyes, while a
  seated player's hands rest on the thighs, 15 to 50 cm ahead. Seated, the lap counts now (`kLap`). Standing it doesn't,
  so a hand held out in front at the waist is still off the body. Seated is `vr.posture=seated`, or the headset under
  1.35 m above the floor (STAGE space; up again past 1.45 m), logged when it changes. The reach is 4 cm of movement
  (it was 6 cm, while the log line said 4), plus the grip and a 4 cm pull, so a hand resting there takes nothing.
- **"I can't put it away at all ... not rumbling or being indicated."** It went back only with the holding hand within
  14 cm of a fixed hip point, held there 0.3 s. The log shows it twice reaching "returning" and sliding back to "held".
  Now the holding hand anywhere on the body (not the lap) is ready to put away: a firm buzz (0.5), a light tick every
  0.4 s while there, and the device's ready look. The grip pressed there puts it away. No timer, so resting it against
  the body never puts it away by itself. Just after it comes out the hand is still on the body: ready only once the
  hand has left the body since.
- **Refused grips in third person.** Three grips in that run were refused as "not allowed now": they were in a view
  whose grips are its own controls (third person, the boat), where it comes out only with the God Hands on. Unchanged.

**Tested:** `vr_test` covers putting it away from the hip, the side of the chest and the stomach on both sides; no buzz
right after the pull; nothing by a timer; the lap never putting it away; and the seated lap reach for both hands at
three places (taken seated, not standing, not by a resting hand). Not tested in the headset yet.

## Put away when Link takes something out (2026-11-24)

Asked for: "if the tablet is in the players hand and the player uses and item, weapon or sword, the tablet should
disappear out of the players hand."

- While the device is out of the holster (grabbed, coming out, held or going back), Link taking out an item, a weapon or
  the sword puts it away at once, as the fallback button does (`vr_handheld.h` `put_away_for_link_item`). The log names
  what came out: "put away (Link took out the sword)", "put away (Link took out Boomerang (item 2D))".
- Not in the Free Roam Camera: Link holds the sail there, and the God Hands use the device (the same exception as the grab
  zone's rule that takes it out with empty hands only).
- Nothing else changes: taking it out still needs empty hands, and its other ways back (the body, the trigger) are as
  before.

**Tested:** `vr_test` (put away with its reason; out of the hand only; empty hands and the Free Roam Camera keep it). Not
tested in the headset yet.

## Menu buttons easier to press: no "from in front" rule (2026-11-25)

The owner: "the touch screen still was too hard to use for pressing the save button ... make it easier to click menu
buttons". The next headset log had 23 tries: 18 refused "not taken ... from its side", the fingertip already 11 to 57 mm
into the device when it was over the screen, and one "near miss" 3.1 mm over it, inside the 10.2 mm press depth. The
rule that only a finger coming from in front touches (the last read over the screen and above the press depth) refused
most real presses, after the 2026-11-24 easing too.

Now a new touch begins whenever the fingertip is over the screen, or within 12 mm past its edge (the edge's buttons,
the Save plate at its top: held at the edge), between the press depth and 8 cm in (`Touch::kNewThrough`), whichever
way it came. A touch already down holds to 15 cm as before. After a touch ends (let go, tracking lost, put away), the
next one needs the finger to have left that zone once, so a tracking blink is not a double tap. The tap's 6 mm hold
(`kSlop`) and the pointer switch's carry stay. `[vr touch] not taken` now only says a finger deeper than 8 cm.

## Touches near the top refused (2026-11-24, the Save plate)

The Save plate at the screen's top did not take touches. In the headset log (18 touches), 10 more were refused as
"not taken: ... from its side", most of them over the screen's top rows, the fingertip 11 to 23 mm behind the
surface. Two defects in the touch, both fixed:

- **The lead switch.** Since the two pointers (the hand's point, the extended finger's tip up to 7 cm further along
  it), one point is fed into the touch, and it jumped from one to the other when the hand's turn changed the lead.
  The touch judged the new point's way in from the other point's last place: 9 of the 10 refusals came the read after
  the lead went to the hand's point. Now each point's last place is kept, and a switch while not touching rebases the
  touch on the new point's own (`handheld::Touch::rebase`); while touching, nothing changes.
- **A quick poke near an edge.** "From in front" was the last read over the screen (with a 12 mm margin) and above the
  press depth. At 30 reads a second a finger coming in fast near the top edge was beyond the margin at the last read,
  and refused. Now a finger that crossed the press depth over the screen since the last read touches (where it
  crossed). Entering from the side (already at the press depth off the screen, then sliding on), crossing it beyond the
  screen's edge, or coming from behind still don't.
- **Taps that drifted off the plate.** The touches that did reach the game there did nothing: taps of 133 to 200 ms
  slid 45 to 90 px and ended 10 to 31 px from where they went down (the tracking's shake, Link's hand space scaling it
  1.7 times, the finger lifting, and the point jumping when the lead switched mid-touch), where the GamePad's own
  finger stays within a few. A thin button at the top was left before the release. Now a touch stays where it went
  down until the finger has moved 6 mm across the screen (`Touch::kSlop`), then drags, following the finger; and a
  lead switch mid-touch offsets the new point onto the old one's place (no jump) until it is let go.

## The ghost hand's real cause (2026-11-23, the second video)

**Seen:** a hand-shaped hole through the device, showing the room behind it, joined to Link's real hand and reaching
past his fingertips; the red dot at the hole's fingertip, not at his finger ("the ghost hand is the one that works for
selection, not the real hand from Link's character model").

**Why there were two hands:** the cut-out and the touch used a different hand from the one the game draws.

- With empty hands the game draws his body's own open hands: the `cl` model's shapes `cl_LhandA__ear_5_` and
  `cl_RhandA__ear_6_`, on his hand joints 8 and 12. Their fingers are straight along +X.
- The cut-out (`depth_shape`) and the touch's fingertip (`kIndexTip`) came from the God Hands' shape instead: the
  separate `hands` model's G pose (`Polygon5`). Its fingers are bent 8 units to -Z and its thumb is spread.
- Both were placed on the same hand joint, so the cut-out was a second hand pointing another way, and the touch sat at
  that hand's fingertip: 6.7 units off his drawn finger, about 11 cm of the controller's travel at k 0.59.

This came from the game's own files: the two shapes, read in their joints' space (`gcmodel::shape_mesh` with
`boneLocal`), drawn over each other.

**Now:**
- The cut-out is the very shape the game draws on that joint, for each side, read from the player's game files with the
  God Hands' shapes and kept exact (no simplification grid, no smoothing): `vr_god_hands.h` `kDrawnOpenMesh`.
- The touch is at that hand's index fingertip (`kDrawnIndexTip`: left 11.6, 3.0, 0.1; right 11.6, -2.7, 0.1, measured from
  the two shapes), through his joint's matrix as drawn (`drawn_fingertip`). Without a drawn hand lately it is taken at
  the controller as before, with the same fingertip.
- The God Hands keep their own shape and fingertip: they are their own model.
- A closed touching hand still cuts the God Hands' fist out (unchanged).

**Tested:** `vr_test` checks the fingertip lies in his straight finger (not under it, 5+ units from the old one), on the
thumb's side for each hand, and goes through his joint's matrix exactly. Not tested in the headset yet.

### Touch audit after it (2026-11-23)

The whole touch path, from the fingertip to the GamePad's pixels, checked against his drawn hand:

- **True size, and before his arm's scale is known:** his drawn hand and the cut-out on it were used, but the touch was
  measured at the controller's fingertip estimate: the same mismatch as the ghost hand. Now his drawn fingertip is the
  touch whenever his hands are drawn in first person (k 1 with True size).
- **His arms' sides:** the shape and the fingertip follow the arm whose joint it is (`set_drawn_hand`'s `model`, from
  `g_jointSet`), as the game picks the mesh, not the controller's side. The two differ only when his arm sets are swapped.
- **Pointing at the screen:** the extended tip (`kPointReach` along the finger) went along the controller's forward. It
  now goes along his drawn finger (`drawn_finger_dir`, his joint's +X), so it stays on the finger you see.
- **The touch's sphere:** its centre one default finger radius (6 mm) back from his index finger's end, in the middle of
  the finger's thickness: a poke touches as his drawn finger meets the screen. At the very end, a poke touched 5 mm early.
- **Checked, unchanged:** the press and release depths, the minimum hold, the edge, the "from in front only" rule and the
  pixel mapping take the fingertip as given; their sizes are scaled into Link's hand space with the device (`hcLink`).
- **Not changed (known):** a touching hand with its grip pressed is drawn closed by the game, while the touch stays at the
  open hand's fingertip and the cut-out is the God Hands' fist. Touching is done with the grip released.

**Tested:** `vr_test` (the fingertip's place, the finger's way through his joint, the arm's shape kept with a swapped
side). Not tested in the headset yet.

## Made ahead (2026-11-23)

**The freeze:** the first pull-out froze the picture briefly (the owner, 2026-11-23). The log showed the device's
passes averaging 906 µs on the render thread in that 10 s window, against 6 µs afterwards. The first pass did all of
this on the render thread:
- compiled its shaders from GLSL (the vertex shader holds the whole mesh as constants);
- built the mesh;
- made its pipeline;
- started painting the face;
- made the touching hand's depth pipeline.

**Now** (`vr_handheld_draw.cpp` `want_prewarm` / `prewarm`):
- As soon as VR runs with the GamePad screen on Handheld, the game thread asks for it.
- The next eye frame starts it once:
  - the shaders, mesh and pipeline for the eyes' format on a worker thread (about 0.2 s on a desktop CPU);
  - the face's painting on its own thread;
  - the touching hand's depth pipeline on another worker, once the God Hands' shaders it shares are compiled.
- Starting it takes the render thread under a millisecond (`[vr handheld] made ahead on a worker thread in ... ms`).
- If the device is pulled out before it is done, it isn't drawn for those few frames; nothing waits.
- A format not made ahead (the desktop window's) is still made on first use, as before.

**Tested:** the renderer smoke (`WWHD_VK_HANDHELD_SMOKE=1 wwhd --renderer-smoke`) checks that the pipeline is made on
the worker and that `prewarm` returns at once.

## In the desktop window (2026-11-21)

A tester's video showed the device only in the headset: it was drawn into the headset's swapchain images, and the
desktop window composes the eye pictures itself (`present.cpp` `desktop_view_quads`). Now, after the window's picture
is composed, `vrvk::handheld_into_window` draws the same device into it: for each part of the window that shows an
eye's picture (whole, or the strips of the dominant views), as that eye saw it, the eye picture's box as the viewport
and the part shown as the scissor. One small pass per part, on the render thread (the owner's choice), only while the
device is out; not in HDR output, nor over the other eye's blended overlap. The log says once: "drawn into the desktop
window too".

The renderer smoke (`WWHD_VK_HANDHELD_SMOKE=1 wwhd --renderer-smoke`) checks it on the GPU: the device drawn into a
part of a larger picture is the same, pixel for pixel, as drawn alone at that size, and nothing is drawn outside the
part or the scissor. It also checks which side faces the eye (the screen from the front, the back from behind): the
device had been drawn inside-out until 2026-11-21.

## Hands in front of and behind it, and touches (2026-11-22)

Built from a code and log audit; **not tested in the headset yet**.

**What was wrong (from the code and a headset run's log):**

- **Two places for one hand.** With True size off, Link's hands are drawn at the controllers' offsets from your eyes times
  k, his arm over yours (0.59 in the logs). The device was drawn at the controllers themselves, so his holding hand was
  drawn 41% nearer your eyes than the device it held, and his touching finger far in front of the screen while the touch
  was measured at the controller's own fingertip estimate.
- **The order changed with the frame rate.** The device is drawn into the eye pictures after the game's picture, with
  no depth. At low frame rates Link's hands go into their own layer, sent over the eye pictures: both hands went over
  the device, the holding one too. At a real 90 they're in the eye picture: both went under it, the touching finger
  hidden.
- **Where a touch went down.** 11 of 27 touches in the run went down in the screen's top quarter, 4 in its top 12 pixel
  rows. A finger coming down onto the screen also moves across it, and the read after it reached the surface was taken
  as where it went down.
- **Nothing logged about misses.** The log had each touch's place and why it let go, nothing about a finger that hovered
  and never touched.

**What changed:**

- **Link's hand space** (`vr_handheld.h` `View::linkK`, `as_drawn`). The device, the touch and the touching hand are
  worked out at the controllers as before, then drawn scaled by k about the eyes' middle (the eyes the game drew his
  hands for), the device's size with them. The touch is measured at Link's own index fingertip, worked out the same way
  (`vr_god_hands.h` `link_index_tip`: his open hand's shape, his wrist at the controller). Drawn, his finger on the
  drawn screen is where the touch is (a unit test checks this). With True size, in third person and with the God Hands
  the device is drawn at the controllers, as before. Between the two it eases over 0.25 s.
- **Depth.** The device's pass has a depth image of its own (16-bit, one for every pass, cleared each time). Link's open
  hand is drawn into it first, depth only, where his touching hand is (`vr_god_hands_draw` `depth_shape`, 4% larger
  than his hand). The device is depth-tested against it: hidden where that hand is nearer the eye than the screen, drawn
  over everything else (his holding hand behind it). Each eye has its own projection, so the stereo matches. The GPU
  smoke test checks it: a hand 10 cm in front hides part of the device and changes nothing else; a hand 10 cm behind
  changes nothing.
- **Link's hands' layer.** On frames where his hands are in their own layer, the eye pictures get the whole device and
  the layer gets the device again, over his holding hand, with the touching hand's hole. The hole shows his finger
  from the layer, or the whole device under it, so there's no gap round his finger.
- **God Hands.** The hand holding the device is drawn before it, the other after it.
- **Touch down where the finger met the surface.** The down point lies between the read before and the read that
  reached the press depth, at the press depth (a unit test checks this). Straight-down touches are unchanged.
- **Diagnostics** (`[vr touch]` in the log): each touch's down and up places, how long it lasted, how far past the
  press depth, how far it slid, and how fast it came in. A near miss is a finger that hovered within 25 mm for more
  than 0.15 s and never touched. A finger that reached the screen from its side or from behind is logged as not taken.
  A summary goes out every 10 s, plus the device passes and their render-thread recording time (`[vr handheld] (10 s)`).

**Cost.** Steady recording on the render thread: 6.9 µs a pass with the hand (smoke test), two passes a frame, four
with Link's hands' layer. The GPU draws the hand's shape once per eye (about 1,000 triangles). The first touching hand
makes its pipeline once, on the render thread.

**Not known yet (the headset run will show):** how closely the hand shape lines up with Link's drawn hand. His hand's
turn is taken as the God Hands' (`model_to_grip`, headset-confirmed for them), not read from his joints. A shape off
his hand shows the world through a small rim beside his finger at a real 90, where his finger is in the eye picture.
Also not known: whether the near-miss thresholds catch the misses you notice.

### After the first headset run (2026-11-22, fc79752)

- **"The tablet's too small and hard to touch."** Its size had been scaled with its place (0.59). It is now drawn at
  its own size at Link's hands. Where the device and touch are worked out (at the controllers) it is 1/k as large, its
  touch sizes with it (`hcLink`), so drawn it is full size where his hands are.
- **"I can't see the pointer ... make it red."** The pointer was a faint light-blue glow added to the picture. It is
  now red and painted over the picture. Hovering shows a ring that closes in and fills as the finger nears; touching
  shows a solid red dot with a white core and a dark edge.
- **"A weird second hand layer when they pass through the tablet."** The hand's depth shape had been placed from the
  controller, off Link's drawn hand, so the hole showed the world in a hand's shape beside his real one. The shape now
  comes from his hand joint as the game drew it (`frame_correct` → `drawn_hands_out`: his joint's matrix, the game's
  turn and units undone, from that pass's head in the game to its head in the tracking space), and so does the touch's
  fingertip. If no drawn hand has come in the last 0.1 s, no hole is cut. The log records once per hand whether his
  joint's matrix is mirrored.
- **"I can't grab tablet with right hand."** The first hand to enter the grab zone claimed it, and only its grip
  counted. With the zone covering the whole body, the left hand resting at the side always held the claim. There is
  now one zone for both hands (the owner: "1 grip zone both hands can use, whichever one pulls grip first"): no hand
  claims it, and the first grip pulled in it, by either hand, takes the device (`Holster::update`). A unit test covers
  the left hand resting in the zone while the right grips.
- **"Tablet comes out all the time now and time grip is pressed ... there need to be a reach in motion"** (14b0a3e).
  My shared-zone rewrite let a grip take the tablet whenever its hand was in the zone. With the zone covering the
  whole body, a hand resting at the side always was, so every grip took it. Now only a reach takes it: the hand must
  come into the zone from outside and press its grip within 1 s (`Holster::kReachWindow`). A hand that has stayed in
  longer must leave (5 cm past the zone's bounds) and come back. Unit tests cover a resting grip (nothing happens), a
  reach in and grip (taken), and a grip too long after coming in (nothing happens).
- **Pointing at the screen** (asked for, 2026-11-23: "if the players rotate their hand towards the tablet like their
  pointing at it. It should use the finger as the pointer ... a similar logic [to God mode's] but don't make it actually
  ray cast"). The usual touch point stays. When the finger (the controller's forward, as the God Hands' `finger_dir`)
  points into the screen's face (within 60° to start, 70° to stop) and its line crosses the screen (within 4 cm of its
  edges, 7 cm to stop), with the hand at most 40 cm in front of the screen, the touch moves to the extended finger's
  tip: 4 cm further along the finger, at Link's size in his hand space (`finger_points_at`, `kPointReach`). Nothing is
  drawn along the line and nothing is picked by it. The touch still happens where the fingertip meets the screen. The
  mode doesn't switch mid-touch. Changes are logged (`[vr touch] the right finger points at the screen`).
  Then (asked for, 2026-11-23: "Current and second one need to work at the same time and switch when the players hand
  changes rotation"): both pointers are live, and the hand's turn picks the one that leads, switching the moment it
  changes, mid-touch too. A touch goes on by the other pointer while the leading one has left the screen, so a switch
  never lets go of it (`pick_pointer`). The log says which one leads after each turn, and which one carried a touch on.
- **"Now I can't grab the tablet at all"** (26005422). That reach rule counted only a hand coming into the zone from
  outside it. The zone reaches 55 cm in front of the body, so a hand in front of you is already in it and almost never
  "came in"; when it did, the grip came more than a second later. A unit test had only checked a hand jumping in from far
  outside. Now a reach is the hand's motion: it must have moved at least 4 cm (12 cm at first; "it needs to be less like 4cm") over the last 0.75 s, ending in the zone,
  when the grip is pressed (`kReachDistance`, `kReachWindow`, divided by the holster's sensitivity). Every grip pressed
  in the zone that doesn't take the device is logged with why: busy hand, moving too fast, no reach, not allowed
  (the view or a menu), or just put away. The log also shows how far the hand had moved. A unit test now covers this
  case: the hand resting in the zone in front, then reaching to the side and gripping.
- **The pull after the grip: 4 cm** (049530e headset run: 30 grabs, 9 out, 21 let go before the 12 cm pull, 8 next
  grips refused for the wait and many for "no reach"). The owner's "12cm move ... needs to be less like 4cm" was this
  pull; the reach had been changed instead. `vr.gamepad.holster.pullDistance` defaults to 0.04 (the saved settings too).
  A grab let go before it was out can be taken again at once by the same hand's next grip there: no wait, no new reach
  (`kReachCredit`, 1 s).
- **The grab zone is the body** (the owner, 2026-11-23: "just standing there and holding grip brings it out i think
  your grip area is too large ... the hit box need to be behind the hands enough to where the human's body would be",
  "have the grip box be placed in accordance to how it would be on a real human body"). The zone had reached 55 cm in
  front and 48 cm out to each side, where the hands are held, so a hand at rest was in it and moving 4 cm counted as a
  reach. It is now an adult's torso and hips by height below the eyes (`kBodyVolume`), plus 7 cm for the controller's
  grip point off the body with the palm on it (`kBodySkin`), scaled by `vr.gamepad.holster.zoneScale`:

  | Part | Below the eyes | Out from the middle | Front .. back |
  |---|---|---|---|
  | Collarbone to chest | 18 to 45 cm | 21 cm | 6 cm ahead .. 18 cm behind |
  | Waist | 45 to 65 cm | 18 cm | 8 cm ahead .. 15 cm behind |
  | Hips, upper thighs | 65 to 95 cm | 22 cm | 8 cm ahead .. 14 cm behind |

  The back of the shoulders is still excluded (the sword's draw, the item wheel). A reach is the hand coming onto the
  body from off it, with the grip within 1 s (out again 3 cm past the bounds). A hand resting on the body, at the side
  for example, must leave and come back. A hand gripping in front, off the body, is not the GamePad's at all. Unit tests
  cover body points in and out, a hand resting at the side (nothing), a hand brought from in front onto the side and
  gripping (taken), and a grip in front (nothing).
- **Missed grabs (third-person test run, 2026-11-23).** The owner: "i missed grabing the tablet a few times ... make it
  easier." All 8 misses in the log were "no reach": each hand had moved 7 to 21 cm just before the grip, but onto the
  body more than a second earlier (the doubled width puts the hands on it sooner). Hands at rest had moved 0 to 5 cm in
  earlier runs. Now a reach is also the hand moving 6 cm or more on the body over the window (`kReachMove`), and the
  window is 1.5 s (`kReachWindow`). Unit tests cover a hand moving 10 cm up the side after 2.5 s on the body (taken) and
  one moving 3 cm (not taken). The grab box is twice as wide as the body to each side (`kGrabWidthScale`, asked for:
  "double the width").

## In the boat's Free Roam Camera with the Cyclos Hands off (2026-11-25)

Asked for: "Let the tablet come out with waist grabs as well similar to how it works in 1st person VR. Tablet should
come out in both god hand and regular free roam boat modes. When player pulls out tablet in regular free roam boat
mode, god hands appear to use the tablet and when they put it away the hands disappear too."

- **Taken out** in the Free Roam Camera whether the Cyclos Hands are on or off, from the same whole-body grab zone as
  first person (waist, hips, sides, stomach, chest; the lap seated). Until now that view took it only with the hands
  on, as its grips are the boat's D-pad (`vr_handheld.h` `taken_in_view`, its `freeRoam` argument). A hand still has to
  reach in before its grip takes it, so a resting hand's grip stays the D-pad's, and the hand holding it gives its grip
  to the device (the D-pad doesn't see it). Third person and riding the boat outside Free Roam are unchanged.
- **The Cyclos Hands appear** while it is out of its holster there (taken, coming out, held, going back) and disappear
  once it is put away (`hands_for_tablet`). They're drawn only, for using it: the hands' toggle stays off, so they
  don't grab the boat or Link, the grip D-pad and triggers keep their mappings, and Link stays as the view had him. The
  touch is the drawn hand's index fingertip, as with the hands on.

**Tested:** `vr_test` (taken in Free Roam with the hands off; the hands shown for each out-of-holster phase, not when
holstered or reaching, not outside Free Roam, not doubled when already on). Not tested in the headset yet.

## Always comes out the same way up, in every view (2026-11-25)

Asked for: "sometimes when we pull out the tablet it comes out upside down, make sure it always comes out the same way
facing the player so its readble ... this should work in all views".

- **Why it flipped:** its turn against the controller is taken once, as the pull ends (`attach_rotation` of
  `held_pose`), and held rigidly after. At that moment it is still at the waist, nearly straight below the eyes, where
  "facing the eyes" is almost the head's up. Taken a little in front of the eyes, its top pointed forward and its face
  tilted back (readable); taken a little behind them (the hips and lower back are in the grab zone), its top pointed
  backward and its face forward, and lifted in front it was upside down. Where the hand was decided it, so it happened
  only sometimes, in every view (they all use this pose).
- **The fix** (`vr_handheld.h` `readable_point`): the turn is worked out as if the device were at least 15 cm in front of
  the eyes (`kReadableAhead`, along the head's level forward), at its own height and side. Its top is then always
  forward and up and its face towards the player, wherever it was taken. Held 15 cm or more ahead, it turns as before.

**Tested:** `vr_test`: taken in front of, below, behind and beside the eyes, for both hands, the head turned and looking
down: always top forward and face towards the player (the same test fails without the fix). Not tested in the headset yet.
