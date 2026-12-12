# The VR view's UI

What of the game's 2D UI the VR view shows, and where, is decided in one place: `runtime/src/vr/vr_ui.h` (pure:
`classify`, `action`) and `vr_ui.cpp` (the live `state`). `aspect.cpp` carries the decisions out while
it calculates the layouts' panes. The renderer applies the layout mode, the smaller drawing in events and menus and
the telescope's eyepiece (`gx2_core.cpp`, `vulkan/draw.cpp`, `vulkan/vr_vulkan.cpp`).

## What the VR view shows

| UI | Where | Code |
|---|---|---|
| Hearts, item buttons, rupees | The wrist HUD: three panels on the wrists | `vr_wrist_hud.h`, [VR_WRIST_HUD.md](VR_WRIST_HUD.md) |
| The action prompt ("Speak", "Open", "Climb") | The game's, drawn `vr.hudInset` of the way to the view's edges | `vr_ui.h` (`ActionPrompt`), `vr_game.cpp` `hud_layout` |
| Dialogue and cutscene text | Smaller, near the middle of the view (`vr.textZoomOut`, `vr.textHeight`) | `vr_game.cpp` (layout mode), `vr_ui.h` (`MessageAnchor`) |
| The telescope's eyepiece | Full size, covering the eye | `vr_game.cpp` (layout mode) |
| The GamePad's menus | A panel in front of you (`vr.gamepadScreen`) | an OpenXR quad layer |
| The item wheel | Over the shield hand's shoulder | an OpenXR quad layer |

## Not shown

**The game's gameplay HUD**, in VR, first and third person, in play and in events: every pane with an aspect HUD
rule, and everything inside one (`vr_ui.h` `classify`, by the pane and its parents). That covers the hearts and
magic, the rupees, the item buttons and their prompts, keys, the compass and clock, arrows, timers, gauges and the
place name.
- The wrist HUD shows the hearts, items and rupees instead.
- The action prompt and the dialogue's box are kept.
- The boat's views, the Red Lion's and the Free Roam Camera (docs/VR_SAILING_VIEWS.md), show none of the game's HUD
  and not the action prompt either (`State::boatView`); the Free Roam Camera has no label any more (its "Free Roam"
  label, `vr_wrist_hud.h` `kWristLabel`, off since 2026-11-06: `vr_sail_view.h` `kFreeRoamLabel`) and Link is not drawn there.
- Hidden panes are calculated with alpha 0 (the game's alpha again after), so nothing else of theirs changes.
- `[vr] HUD: <element> not shown in VR` names each one the first time.
- Without VR, the game's HUD is untouched.

**The telescope's overlay** (Telescope_00: its round mask, zoom gauge and stick prompts) only while you look through
it. Putting the telescope away, the game fades the overlay out while its camera returns (about 2.6 s), and it showed
shrunk in the middle of the view meanwhile (seen in the headset). It was still seen after the first fix, as a small
frame in the middle. The game draws the overlay again while it fades without calculating it, so it kept its last look.
So what the VR view does not show is not drawn either (`aspect.cpp`, the `Pane::Draw` hook): for the HUD and the
overlay alike.

**The 2D particles** (`dPa_control_c::draw` groups 2Dfore 7 and 2Dback 8: the HUD's sparkles, a rupee's or a button's
twinkle, screen-space flashes), in VR. Drawn in the picture's 2D space, they floated in the view as stars where the
HUD was. The world's particles and the menus' are drawn (`vr_ui.h` `draws_particle_group`, `mods/vr_hooks.cpp`).

**Third person** shows the game's own HUD, as on the TV (drawn `vr.hudInset` of the way to the edges), without its
sparkles (they flashed in the view as stars there too, seen in the headset), and no wrist HUD. First person shows the wrist HUD and not the game's HUD.

## The view toggle

A short click of the right stick toggles first and third person in normal play. A click while the stick is pushed,
or while Link climbs, is ignored: a click while turning or moving had switched the view by accident.
`[vr] view: the right stick's click ignored (...)` logs it.

## Tests

`vr_test`:
- `test_vr_ui`: the areas from a pane and its parents (including look-alikes), and the actions with no VR session,
  in play and in events;
- `test_wrist_hud`: the wrist HUD.

## The Auction's A meter (2026-12-06)

A player's log from the Windfall auction (stage Orichh): the auctioneer's messages ran 7410 to 7416. Then "a bid
accepted" (7417, `0x1CF9`) came again and again, and the B presses each opened "quit?" (7420, `0x1CFC`), the last
one ending the auction (7455, `0x1D1F`, back to the sea). The player's own bid prompt (7418, `0x1CFA`) never came.

From the game's code (decomp `daAuction_c::eventMainKai`):
- **The bid round.** Each round is a meter that A presses fill (2 to 2.1 a press, to 100). Only a full meter brings
  the bid prompt, where the left stick sets the number (the message window's number entry, starting at the current
  bid + 1) and A bids.
- **Why it was invisible.** In HD the meter is `Auction_00`'s `N_Meter_00`. `aspect_panes.h` gives it a HUD rule for
  its place at the bottom edge, so VR hid it with the gameplay HUD in first person. The meter, and its "A" prompt, were
  never seen.

`vr_ui.h` `classify`: `N_Meter_00` is `Area::Other`, shown in first person too (`vr_test` checks it). The bid box
(`N_AuctionRupy_00`, a slide rule, not a HUD one) was already shown.

In the middle of the view (asked for the same day): `aspect.cpp` `calculate_auction` draws `Auction_00`'s meter
just below the view's centre and its bid box just above it, at 0.6 of their TV size whatever the layouts are drawn at
(first person; as the wind compass is). At the edges (the meter at the bottom, the bid box sliding to the top-left
corner while bidding) they were outside what the lenses show. Logged once as `[vr] auction: its meter and bid box
drawn in the middle of the view`.

## The mini-games' displays (2026-12-09)

An audit of the mini-games' 2D layouts (the 2D pack) against VR's rules found displays hidden as gameplay HUD in
first person, or placed at the TV picture's edges, outside what the lenses show (as the Auction's meter was):

| Mini-game (`mMiniGameType`) | Display | Before |
|---|---|---|
| Boat race (1) | the green timer `L_Time_00`; the result's time `BoatRaceResult_00` `N_Time_00` | hidden (HUD) |
| Cannon game (3) | `CannonGame_00`: cannonballs left, targets, the cannon's angle | far corners |
| Orca (6) | the hit counter `L_RupySwordCounter_00` | hidden (HUD) |
| Mail sorting (7) | the green timer `L_Time_00` | hidden (HUD) |
| Salvatore's, Sploosh Kaboom (8) | `BattleshipGame_00`: shots left, squids, score | near the edges |

The game marks its own mini-games: `dComIfG_play_c::mMiniGameType` (gameInfo + `0x5CEA`), written only by them (the
boat race's `Goal_Create` 1, `canon_wait` 3, `Auction_eventOrder` 5, `daNpc_Ji1_c::evn_game_mode_init` 6,
`daNpc_Bmsw_c` / `daNpc_Btsw_c::shiwake_game_action` 7, `daNpc_So_c::cutMiniGameStart` 8), 0 everywhere else.

- **Shown only during them** (`vr_ui.h` `minigame_display_shown`, `vr_test` checks it): the main HUD's timer and hit
  counter are always loaded with the HUD, so they are shown only while `mMiniGameType` is not 0, and stay hidden as
  before everywhere else (the timer's "0:00" at load-in among them). The other displays are the mini-games' own
  layouts (no other layout has those panes), which the game shows only in them.
- **In view** (`aspect.cpp` `calculate_minigame_ui`): each drawn as the edge HUD is, at `vr.hudInset` of the way from
  the view's centre and `vr.hudSize` of its size, whatever the layouts are drawn at. Logged once each as
  `[vr] mini-game: ... drawn in view`.
