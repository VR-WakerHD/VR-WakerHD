# VR: the item wheel

## How it works

**The shield hand's shoulder: your last used item** (since 2026-11-22, `vr.shoulderItemWheel=0`, the default). Reach
over the shoulder of your **shield hand** (the off hand: the left one, or the right one with `vr.leftHanded=1`) and
**hold its grip** for a moment (0.12 s; passing through does nothing). The last item Link held out comes out again:
its item button (X, Y or R, wherever it is) is pressed for two game steps, as the wheel's choice is, and the
controller buzzes. Once per reach: the hand leaves the shoulder before it works again.
- Taken off its button since: it goes back on `vr.itemWheelButton` first (if it is still in the inventory).
- Nothing used yet: the item on `vr.itemWheelButton` comes out.
- Not for what a press would use up (a filled bottle, bait, spoils, delivery items), nor when Link holds it already.
- The log says each time what came out, or why nothing did ("[vr] shoulder: ...").
- **Off the cameras (fixed 2026-11-24):** behind the shoulder the headset's cameras lose the controller, and its pose is
  held through the gap. The sword's draw counts a held pose; this reach didn't (`!hand.held`). That made no difference
  until 019c45db (2026-11-22) put the shoulder behind the head's plane, where the controller is almost always out of
  view, and from then on the pull never started (a PS VR2 log: no "[vr] shoulder" line, the left hand held for 65 to 418
  reads in each window its grip was pressed). The shoulder now takes the hand as the sword's draw does. Choosing on the
  open wheel by hand still needs a seen position. The last used item also never records item 00.

**Choosing by hand** (`vr.itemWheelHand`, the default since 2026-11-22):

1. **Open** it with **the sword hand's trigger:** while Link holds nothing or only the sword (no other weapon, item or carried pot out; with the sword out, its swings are off while the hand chooses, and the item taken out puts the sword away), **hold
   the trigger**. (With `vr.shoulderItemWheel=1`, also by reaching over the shield hand's shoulder and holding its
   grip, as before 2026-11-22.)

   The wheel opens in front of you, close (`vr.itemWheelDistance`, 0.35 m ahead of the eyes, about 0.1 m below them,
   a little to the choosing hand's side), facing you. It then **stays where it opened**, like something in the room,
   so the hand can reach into it.
2. **Choose:** **move the hand that opened it** (the trigger's hand, or the shield hand) **onto the item**.
   - The item under the hand lights up at once: it grows, warms and gets a gold ring and glow. The controller ticks
     once.
   - Moving onto another item moves the light there. Moving towards an item is enough: its slice reaches past the gold
     ring, and the hand counts as soon as it is 4 cm out in front of the eyes. In the very middle of the wheel, or well
     away from it (a hand resting low), nothing is chosen.
   - **Right stick up / down** changes the page: Items, Spoils Bag, Bait Bag, Delivery Bag. Left / right does nothing.
3. **Take it out:** **let go of the trigger** (or the grip). The lit item goes on the item button `vr.itemWheelButton`
   (X by default), and that button is pressed for you, so Link takes it out at once, as if you had pressed X. The item
   flashes and the wheel shrinks away.
   - **Only put on the button, not pressed:** what a press would use up or start, namely a filled bottle (drunk, let
     out), bait (thrown), the Tingle Bottle (its event), and the bags' spoils and delivery items.
   - Iron Boots and Magic Armor are put on, as a press does.

Passing the hand over an item never takes it: only letting go does.

**Cancel** by letting go with the hand in the middle of the wheel or away from it (nothing is equipped), or by
clicking the right stick. It also closes, without a choice, when:
- the choosing hand loses tracking (with the shoulder, the shield hand);
- the controllers stop sending input;
- play stops allowing it (an event or cutscene, a GamePad menu, the telescope, third person, Link falls);
- you take the headset off and the session stops.

**With the right stick** (`vr.itemWheelHand=0`, as before 2026-11-22): it opens the same two ways. The wheel shows
0.65 m ahead and follows the head. The **right stick** chooses: left / right around the ring, up / down the page;
holding repeats. Let go of the trigger, or (from the shoulder) **pull the arm forward**, to take it out; letting go of
the grip at the shoulder cancels.

It works in first-person play only (and in the Red Lion's view on the boat). In third person the controllers play as
on the GamePad, and the game's own item menu (on the GamePad panel) works as usual everywhere.

## What it offers

What the save has, read from the save each time it opens and every 0.25 s while it is open (`wheel_pages`,
`vr_item_wheel.h`). These are the keys the game's item buttons can hold (`dComIfGs_getItem`):

| Page | What | Shown with it |
|---|---|---|
| Items | the inventory's 21 places, except the three bags | the bow: arrows left and which arrows it has; bombs: how many (dimmed at 0); Deku Leaf, Magic Armor: magic |
| Spoils Bag | its spoils (only with the bag) | how many of each |
| Bait Bag | its baits (only with the bag) | how many |
| Delivery Bag | its letters, statues, flags and other trading items (only with the bag) | |

**The Items page:** Telescope, Sail (Swift Sail in HD), Wind Waker, Grappling Hook, Boomerang, Deku Leaf, Tingle
Bottle, Picto Box / Deluxe Picto Box, Iron Boots, Magic Armor, Hero's Bow, Bombs, Hookshot, Skull Hammer, and the
four bottles.

**Bottles** show as what they hold: an empty bottle, Red, Green or Blue Potion, Elixir Soup (whole or half), Water,
Forest Water, Fairy, Forest Firefly. Pressing the button afterwards does what the game does with that bottle:
- drink a potion or soup;
- let a fairy out;
- swing an empty bottle.

**Not offered** (the game does not put them on item buttons):
- swords: the physical sword owns them;
- shields;
- the Power Bracelets;
- the bags themselves (their contents are offered instead);
- songs, charts, pearls, Triforce pieces and other quest items.

**Icons:** the game's own icons (`BtnItemIcon_00`'s `Icon128_nn`), read from your own 2D pack when the wheel first
opens (`item_icons::game_icons`, on a worker thread). Each item's icon frame comes from the game's own table
(hdMenuItem `itemForSlot`, 57 entries at 100E7AB8). The Wind Waker is not in that table, and none of the button
icons is it. Its picture is the Quest screen's (`BtnCollectIcon_00`'s `CollectIcon118_07`), kept after the game's frames
([VR_WIND_WAKER.md](VR_WIND_WAKER.md)). The sails are not in the table either; they show their name in the circle
instead.

The names are English (`item_name`). The game's own names are in its message archives, which the port does not read
for this.

## Putting the item on the button: the game's assignment

`wheel_assign` (`vr_game.cpp`) does what the game's item menu does (`hdIngameUi_c::assignItemSlot`, as
`story_item_buttons_test.cpp` records it):
- The save key goes on the button (`dSv_player_status_a_c::mSelectItem`, save + 0x29).
- A button that held that key already takes the button's old key (a swap).
- The play's item numbers follow (`dComIfGp_setSelectItem`, play + 0x5BBB): the item for the key, or none. A key
  that holds nothing is cleared.
- A mod item or the story notebook on that button comes off it, as after the game's own menu
  (`story_item_buttons::game_assigned`).

The HUD's X / Y / R icons read the save key, so they follow at once, on the wrist and on the screen.

## The gesture (`ItemWheel`, `vr_item_wheel.h`)

| Phase | Enters when | Leaves |
|---|---|---|
| Idle | | the off hand comes within 0.28 m of its shoulder point, behind the head's centre and above the armpit (the front of the neck is the handheld GamePad's), with its grip held, play allows it, and the hand has left the shoulder since the last time |
| Reaching | | 0.12 s there with the grip held: Selecting (opened). Out again or the grip let go sooner: Idle (passing through opens nothing) |
| Selecting | opened | the grip let go at the shoulder: cancelled. The hand leaves the shoulder (beyond 0.34 m): Committing (from here the grip no longer matters) |
| Committing | | in front (0.18 m ahead of the head, above the waist, within 0.5 m to the side): committed. Back at the shoulder: Selecting. Not in front within 0.8 s: cancelled |
| Cooldown | committed or cancelled | 0.4 s, and it opens again only once the hand has left the shoulder |

**The shoulder point** is the sword draw's (`ShoulderReach`, `vr_sword.h`), on the off hand's side. It is 0.15 m to
the side, 0.08 m below and 0.12 m behind the head. It is measured in the body's frame: the head's yaw, followed
slowly as for the shoulders. So turning, room-scale walking and seated play move it with you, and no fixed spot in
the room is used. The 0.06 m between entering and leaving keeps tracking jitter from opening and closing it.

**Arbitration with the sword:**
- The wheel does not open while the sword hand is at its own shoulder (the draw).
- The draw is not taken while the wheel is open.
- The two hands' shoulders are on opposite sides.

**While the wheel is open:**
- The right stick neither turns nor reaches the game.
- The shield hand's X and Y and the crouch (right stick down) are held back, so nothing is used by accident while
  choosing.
- The click that cancels it never also toggles the camera view.

**The stick:**
- A push beyond 0.55 along one axis is one step.
- It must come back within 0.3 before the same push counts again.
- Held, it repeats after 0.4 s, then every 0.16 s.
- Light haptics on the right controller mark each step. The off hand gets a pulse when the wheel opens and a firmer
  one on a choice.

## Choosing by hand (`wheel_hover`, `vr_item_wheel.h`)

**The hand's point:** the controller-estimated fingertip of the choosing hand (`vr.gamepad.touch.fingertip`, the
same point that touches the handheld GamePad), from the controller's grip pose. Only the hand's own tracked position
counts: not the stick, not the head's direction, and no laser.

**As seen** (since 2026-11-23): what counts is the item your fingertip covers from your eyes: the line from your eyes
through your fingertip, onto the wheel's face (`wheel_seen_point`, as the God Hands pick). Your hand doesn't have to
reach the wheel. A small move near your body sweeps across it: 4 cm across at 20 cm out moves 10 cm on the wheel.
- The fingertip counts once it's at least 8 cm out in front of your eyes towards the wheel, up to 25 cm through its
  face.
- **Why:** at first the point was where the fingertip itself was, so nothing counted until the hand was within 20 cm of
  the wheel's face, 30 cm or more out from the eyes ("I had to push my hand too far forward to use it", the headset).
- The wheel is still while it is open, so only your hand and head move the point.

**Which item:** each item owns its slice of the ring, around its icon, from 45 % of the icons' circle out to just past
the gold ring. So the hand needn't be exactly on the icon. No item is chosen:
- in the middle (the name and the hints);
- off the picture;
- with the fingertip not out in front of your eyes, or far through the wheel (above).

**No flicker:** the chosen item stays chosen while the hand stays within a margin past its slice: 18 % of a slice
around it, 2 cm further in and out. A hand on the line between two items keeps the one it came
from. Every item on the page can be chosen (tested for 1 to 16 items).

**The phases:**

| Opened by | While open | Let go of the trigger / grip |
|---|---|---|
| the sword hand's trigger | that hand chooses; the right stick's up / down change the page (the choice cleared on the new page) | over an item: committed with it. Over none: cancelled |
| the shield hand's grip at the shoulder | that hand chooses; no forward pull and no commit window | the same |

The cancels above (the stick's click, lost tracking, play stopping it) are unchanged.

**Diagnostics:** when it closes, the log has `[vr] item wheel: by hand while open: ...`: how many reads the fingertip
was over an item, over none, not out in front of the eyes, through the wheel or untracked, how often the item
changed, and how far out the fingertip came.

**Haptics:**
- A light tick (0.15, 20 ms) on the choosing hand when the light moves onto an item; none for leaving one.
- Never twice within 0.06 s, so a hand at an edge doesn't buzz.
- A firmer pulse (0.6, 60 ms) on the choice, and a soft one (0.35, 40 ms) when it opens.

## Closer, and chosen sooner (2026-11-23)

Asked for: "bring the item wheel closer ... right now they need to reach too far to get there, so make it not just
closer but let the interaction happen sooner."

- **Closer:** by hand it opens 0.35 m ahead of the eyes (0.5 before). Its size and offsets scale with the distance, so
  it looks the same size, only nearer, and the same hand movement sweeps across it. A nearer wheel at the old size
  would have been 0.42 m wide at 0.35 m: a larger sweep, not an easier one.
- **The hand counts sooner:** 4 cm out in front of the eyes towards the wheel (`kWheelSeenAhead`, 8 cm before).
- **A smaller move chooses:** the no-item middle is 30 % of the icons' circle (`kWheelInner`, 45 % before), and each
  item's slice reaches 1.6 times the gold ring's outer edge (`kWheelOuter`; it stopped at the ring before), so moving
  towards an item chooses it without reaching its icon. Well off the wheel (a hand resting low) still chooses nothing.
- Saved settings at the old 0.5 m take 0.35 m (settings format 32); a distance chosen since stays. The range is now
  0.25 to 0.8 m in the launcher and the overlay.

**Tested:** `vr_test`: the size and offsets at 0.5 and 0.35 m; every item of 5, 8 and 16 chosen by a fingertip 5 cm out
from the eyes, at 35 % of the icons' circle and past the ring; none far off the picture, in the middle or with a hand
resting low; the migration. Not tested in the headset yet.

## Easier grabs over the shoulder (2026-11-24)

The owner's headset run: grabs of the sword and of the last used item over the shoulder missed a couple of times (the
draw worked once, the pull once; the rest came from B and the wheel). Since 019c45db the shoulder counted only behind
the head's plane (`behind_shoulders`), so a hand on top of the shoulder, short of that plane, grabbed nothing. Both
grabs now:

- **Begin on the shoulder's top**: over each shoulder (8 cm or more out to its side, above 15 cm below the eyes) the
  reach starts 10 cm in front of the head's plane (`kShoulderFrontStrip`), for every hand. The owner chose the shoulder
  grabs over the GamePad there: the GamePad's zone leaves the same strip out (`at_back_of_shoulders`); the front of the
  neck, the collarbone, the chest and the rest of the body still take it out.
- **The sword's grip a moment early**: a press up to 0.35 s before the hand reaches the shoulder, the grip still closed,
  draws (once a press; not while the GamePad is out of its holster). The item's pull already took a held grip.
- **Misses logged**: a grip closed within 0.5 m of the shoulder's point that drew or pulled nothing logs where the hand
  was and why (`[vr] sword: grip pressed ...`, `[vr] shoulder: the off hand's grip closed ...`), with the runtime's
  word on whether the controller was tracked.

## The picture

**Placement:**
- **By hand:** `vr.itemWheelDistance` (0.35 m) ahead of the eyes. Its size and its offsets go with the distance, so it
  covers the same part of the view at any distance: at 0.5 m it is 0.42 m wide, 0.14 m below the eyes and 0.06 m to the
  choosing hand's side; at 0.35 m, 0.29 m wide, 0.10 m below and 0.04 m aside (`wheel_size_by_hand`,
  `wheel_offset_by_hand`). Turned to the body's yaw at opening and facing the head. Then still where it opened.
- **With the stick:** a 0.42 m square, 0.65 m ahead, 0.04 m to the off hand's side and 0.06 m below the eyes. It follows the head's
  position smoothly (10/s) and keeps its turn, so you can look away from it.

**Animation:**
- It grows in from 85 % over 0.12 s when it opens.
- An item's highlight rises over 0.1 s (and the one left falls back), in 4 steps.
- With a choice, the item flashes white, then the wheel shrinks to 65 % and goes (0.24 s). Cancelled, it just shrinks
  away (0.14 s).
- The item is taken out at once: the animation is only the picture's.

**Drawing:**
- An OpenXR quad layer of its own (`Session::kWheel`, `end_frame`), blended by its alpha. One picture is seen by both
  eyes at its place in the room, so it is in stereo by construction and drawn once.
- The picture (768 x 768) is drawn on the CPU (`vr_item_wheel_draw.cpp`). It is copied into the swapchain image
  each frame it is shown.
- It is drawn whole only when the page or the inventory changes; that takes about 14 ms on a desktop CPU, too long
  per frame. A highlight step or a change of the middle's text draws again only its own rectangle: the
  base under it (disc, ring, title) is kept, and every item and text reaching into the rectangle is drawn again there,
  clipped to it.
- The captions use a system font (Segoe UI or Arial on Windows, DejaVu or Noto on Linux) through stb_truetype (the
  copy bundled with Dear ImGui).

The game's HUD and the wrist displays are untouched: the wheel is a layer of its own.

## Settings

| Key | Default | Meaning |
|---|---|---|
| `vr.itemWheel` | 1 | the item wheel on or off |
| `vr.itemWheelButton` | x | the button the choice goes on: `x`, `y` or `r` |
| `vr.itemWheelHand` | 1 | choose by moving the hand onto the item, take it by letting go; 0: the right stick |
| `vr.itemWheelDistance` | 0.35 | choosing by hand: metres ahead of the eyes (0.25 to 0.8); saved settings at the old 0.5 take 0.35 (format 32) |

All are in the launcher (Controls > Sword and arms) and in the game's settings overlay (F1 > VR headset).

## Tests

- **`vr_test` `test_item_wheel`:**
  - **Inventory:** only owned items; no swords; bags as pages, and only with the bag; bottles as their contents;
    arrow and bomb counts (empty bombs dimmed); which button an item is on.
  - **Assignment:** the swap between buttons.
  - **Gesture:**
    - passing through the shoulder does not open it, holding there does;
    - stick steps, repeats and the dead zone;
    - commit in front;
    - cancels: by timeout, by lost tracking, when play no longer allows it, by the stick click;
    - the cooldown, and re-arming once the hand has left the shoulder;
    - no opening while the sword hand reaches;
    - the left-handed shoulder.
  - **By hand** (`wheel_hover` and the gesture):
    - every item chosen on its icon for 1, 2, 5, 8 and 16 items;
    - none in the middle, off the picture, too far in front or behind, or for a point that isn't a number;
    - the line between two items keeps the item the hand came from, either way; past the margin, the other; across the
      top's wrap;
    - by the trigger: nothing chosen at first; the hand chooses; the stick's left / right change nothing; let go over
      an item: committed with it; let go in the middle: cancelled; the page by up / down, nothing chosen there until the
      hand is on an item; lost tracking chooses nothing;
    - by the grip at the shoulder: the hand in front over an item doesn't take it by itself; letting go does; letting
      go at the shoulder cancels.
- **`item_icons_test`:**
  - **Decoding:** RGBA8 untiling round trip in every tile mode and swizzle, the .bflim reader, the icon archive's
    reader.
  - **The real pack:** with `WWHD_TEST_2D_PACK` set to the player's pack, all 55 game icons decode
    (`permanent_2d_UsEnglish.pack`: 55 of 55).
- **Picture preview:** drawn offline with the game's real icons and the item → icon table read from the game's RPX.
  The ring, the highlight, counts, button badges, page captions and the no-icon names were checked.
- **In the game, without a headset** (desktop, `--no-vr`, a copy of the player's last session):
  - `WWHD_VR_TEST_WHEEL=step[:page:index[:button]]` logs the wheel's pages as read from the save, then runs
    `wheel_assign` at that step.
  - **The save read:** the Telescope, save key 00, icon frame 10.
  - **The assignment:** before, Telescope on Y (play item Y 0x20). After, keys X 00 / Y FF, play items X 0x20 / Y
    none. That is the game's swap, and it held for the next 10 s.
  - **The HUD:** it showed the Telescope on X.
  - **Using it:** a scripted X press brought up the Telescope's view.

**Not yet checked in the headset:**
- choosing by hand (2026-11-22): the wheel's distance and height, the slices' size, the depth window, the margin
  against flicker, the ticks, the animation;
- the gesture's feel and thresholds;
- the picture's size, place and readability;
- the right stick's feel;
- the quad layer on the runtime (SteamVR).

## Limits

- **Arrows:** the arrow type is chosen as in the game (the bow's own arrow switching). The wheel puts the bow on a
  button, not a particular arrow.
- **Captions:** English names, in a system font, not the game's.
- **A held item:** not checked: what Link does with an item already in his hands when the wheel changes its button.
  The HD game changes buttons live from the GamePad as well.
- **The Swift Sail:** item number 0x77 is named the Swift Sail because the game treats 0x77 with the sail (0x78) in
  checkNewItemChange; it was not seen in a save.
