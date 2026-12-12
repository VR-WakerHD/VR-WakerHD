// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The VR view's UI (docs/VR_UI.md): the one place that decides what of the game's 2D UI the VR view shows, and where.
// In first-person VR the game's gameplay HUD is not shown; the VR view's own wrist HUD (vr_wrist_hud.h: hearts, item
// buttons, rupees on the wrists) takes its place. Third person shows the game's HUD and no wrist HUD. Of the game's TV layouts the VR view keeps only the action prompt and the
// dialogue (its box at its 16:9 place while the layouts are drawn shrunk), and everything that is not gameplay HUD
// (menus, the title, the telescope's eyepiece, text). aspect.cpp calculates the layouts' panes and carries out the
// decision for each one; the layout mode (drawn smaller in events and menus, the telescope's eyepiece) is chosen in
// vr_game.cpp's frame update and applied by the renderer (gx2_core.cpp, vulkan/draw.cpp).
//
// classify and action are pure (vr_test.cpp); state reads the live conditions.
#pragma once
#include <cstdint>
#include <string_view>

namespace vr::ui {

// what a pane is to the VR view, from itself and its parents up to the layout's root
enum class Area {
    Other,          // not the gameplay HUD: menus, the title, dialogue text, the telescope's eyepiece
    Hud,            // the gameplay HUD: a pane with an aspect HUD rule (aspect_panes.h: the elements at the screen's
                    // edges, hearts, rupees, item buttons, keys, timers, gauges, the place name) or one inside such a pane
    ActionPrompt,   // the action prompt at the bottom ("Speak", "Open", "Climb": CommandGuide_00's L_CommandA_00), or
                    // inside it
    MessageAnchor,  // the dialogue windows' N_Position_00 (MsgWindowMain_00, MsgWindowEvent_00), or inside it
    Telescope,      // the telescope's overlay (Telescope_00: its round mask W_Wipe_00, the zoom gauge, the stick prompts;
                    // N_All_00 with N_Mode_00 in it, a child of the root)
};
// one pane on the way from a pane up to its layout's root: its name, whether its parent is the root, and whether it
// has an aspect HUD rule
struct Link { std::string_view name; bool parentIsRoot = false, hudRule = false; };
// the pane's area from it and its parents (`chain[0]` the pane itself): the telescope's overlay (`telescope`: the
// layout's child of the root is Telescope_00's N_All_00), then the nearest kept pane (the action prompt, the
// dialogue's anchor), then any HUD pane
inline Area classify(const Link* chain, int count, bool telescope = false) {
    if (telescope) return Area::Telescope;
    bool hud = false;
    for (int i = 0; i < count; ++i) {
        const Link& l = chain[i];
        if (l.parentIsRoot && l.name == "L_CommandA_00") return Area::ActionPrompt;
        if (l.parentIsRoot && l.name == "N_Position_00") return Area::MessageAnchor;
        // the Auction's A meter (Auction_00's N_Meter_00, an aspect HUD rule for its place at the bottom edge): the
        // bid round's own display, which the wrist HUD has nothing of. Hidden as HUD, the meter that A presses fill
        // before the game asks for a bid (daAuction_c::eventMainKai) was never seen, and no bid could be made (a
        // player's log, 2026-12-06: the others' bids accepted, message 7417, again and again, never the bid's 7418)
        if (l.name == "N_Meter_00") return Area::Other;
        hud = hud || l.hudRule;
    }
    return hud ? Area::Hud : Area::Other;
}

// (2026-12-09, the owner: the mini-games' displays seen in first person, "only during these mini games not in other
// areas") which of the gameplay HUD's mini-game displays are shown, by the layout's child of the root (`top`):
// - the main HUD's (Main_00) green timer L_Time_00 and the hit counter L_RupySwordCounter_00: always loaded with the
//   HUD, so shown only while the game runs a mini-game (`minigameType`: dComIfG_play_c::mMiniGameType, set by the
//   games themselves: 1 the boat race's goal, 3 the cannon, 5 the Auction, 6 Orca, 7 the mail sorting, 8 Salvatore's;
//   0 elsewhere, where they stay hidden as before, the timer's "0:00" at load-in among them);
// - the boat race's final time (BoatRaceResult_00's N_Time_00, an aspect HUD rule): only in that layout
//   (`inRaceResult`), which the game shows only at the race's end
inline bool minigame_display_shown(std::string_view top, uint8_t minigameType, bool inRaceResult) {
    if (minigameType != 0 && (top == "L_Time_00" || top == "L_RupySwordCounter_00")) return true;
    return inRaceResult && top == "N_Time_00";
}

// the pad read sets the layouts' offsets, but not while a conversation in first person does (vr_game.cpp
// talk_text_anchor, every frame). That is asked of the conversation alone: a song's lesson (the Earth God's Lyric, the
// Command Melody) is one while Link's conducting also counts as play, and with both setting them the notes and the
// message dropped by vr.textHeight for a frame now and then (a player's video, 2026-11-29)
inline bool pad_sets_layout_offsets(bool talkFirstPerson) { return !talkFirstPerson; }

// the conditions the decisions depend on
struct State {
    bool vr = false;      // a VR session runs
    bool firstPerson = false;  // and its view is first person (third person shows the game's HUD)
    bool shrunk = false;  // the TV's layouts are drawn shrunk into the native screen (events, transitions, menu
                          // scenes; not the telescope): vr::layouts_shrunk
    bool telescope = false;  // Link looks through the telescope
    // not normal play: an event or cutscene runs (NPC conversations are events), a message or dialogue is open, or the
    // player does not control Link (aspect::gameplay_or_conducting: the game's own event, message and demo state, the
    // same the portable saves check). Conducting the Wind Waker counts as play. Independent of the text's zoom setting
    bool event = false;
    bool noHeatHaze = false;  // vr.heatHaze off: the heat haze's own emitters are not drawn in play (HazeEmitters)
    bool bombInHand = false;  // first person, a bomb in the hand (thrown with it: its "A Throw" prompt not shown)
    bool boatView = false;    // one of the boat's views, the Red Lion's or the Free Roam Camera: none of the game's HUD,
                              // not even the action prompt (asked for, 2026-11-06); the Free Roam Camera's label is the
                              // VR view's own (vr_wrist_hud.h)
};
enum class Action {
    Game,         // as the game calculates it (its place, its aspect rule)
    Transparent,  // calculated with alpha 0 (the game's alpha again after): not seen, nothing else changes
    NativePlace,  // without its aspect rule: at its 16:9 place
};
// what the VR view does with a pane of `area`. `self`: it is the chain's first pane (only the anchor itself is moved)
inline Action action(Area area, bool anchorItself, const State& s) {
    if (!s.vr) return Action::Game;
    switch (area) {
    // the wrist HUD replaces it in first person; third person shows the game's own HUD, as on the TV
    case Area::Hud: return s.firstPerson || s.boatView ? Action::Transparent : Action::Game;
    // the telescope's overlay only while looking through it: the game fades it out over its camera's return (about
    // 2.6 s), drawn shrunk in the middle of the view then (seen in the headset: the cut-out stayed after putting the
    // telescope away)
    case Area::Telescope: return s.telescope ? Action::Game : Action::Transparent;
    case Area::MessageAnchor:  // the dialogue's box stays inside what the shrunk layouts' clip keeps
        return s.shrunk && anchorItself ? Action::NativePlace : Action::Game;
    // the action prompt, except "A Throw" with a bomb in the hand: the hand throws it (asked for in the headset)
    case Area::ActionPrompt: return s.bombInHand || s.boatView ? Action::Transparent : Action::Game;
    case Area::Other: break;
    }
    return Action::Game;
}

// whether a particle group of the game's particle manager (dPa_control_c::draw) is drawn: not the 2D groups in VR
// (2Dfore 7, 2Dback 8: the HUD's sparkles, a rupee's or a button's twinkle, screen-space flashes). Drawn in the
// picture's 2D space, they floated in the view as stars where the game's HUD was (seen in the headset), in first
// person and in third person too, where the HUD itself is shown (seen in the headset: stars flashing in the UI). The
// world's particles and the menus' (2DmenuFore 9, 2DmenuBack 10, and HD's two after) are drawn.
// Nor, outside normal play (State::event: dialogue, cutscenes, events), the projection group (4): the particles that
// bend the picture behind them, the heat haze over lava and hot ground (o kagerou00, 0x4004, set in group 4 at
// 0239C464). The dialogue's box is drawn small in the middle of the view, where the haze is, and its text wavered with
// it (reported in the headset). Not drawn at all, rather than drawn weaker: nothing of it reaches the view. The
// particles keep running (only their draw is skipped), so the haze is back as it was the first frame play resumes.
// Normal play draws the whole group. Disable heat haze (vr.heatHaze off, docs/VR_SCREEN_EFFECTS.md) leaves out only the
// haze's own emitters (HazeEmitters, below). Until 2026-11-22 it skipped all of group 4, which holds every effect that
// bends the picture: the game puts every simple effect with id bit 0x4000 in it (dPa_control_c, 025A7BB8 and 025A7D24).
// (The invisible fire jets of the tester's video were not this: forced anisotropy, docs/VR_SCREEN_EFFECTS.md)
constexpr uint32_t kProjectionGroup = 4;
inline bool draws_particle_group(uint32_t group, const State& s) {
    if (!s.vr) return true;
    if (group == 7 || group == 8) return false;
    return !(s.event && group == kProjectionGroup);
}

// ---- the heat haze's emitters (Disable heat haze), by the game's effect id: o kagerou00 0x4004 (the shimmer over lava
// and hot ground: set in group 4 at 0239C464, and a simple effect), heatfloor00 0x8120 and heatfloor01 0x814C (the
// stages' hot floors; editor/demo_names.cpp). Not the fire hole's heat shimmer, ID_AK_SP_O_FIREHOLEKAGEROU 0xC06B: in
// the list from 2026-11-26, taken out 2026-11-28 (the owner: "thats not the effect we want so take it out"; it is not
// in Fire Mountain's particle file, Pscene201, at all).
// (2026-12-08, the owner: a clear blur in the view in GanonB when aiming the bow and grappling hook, and the heat waves
// on the face in Fire Mountain, 2026-11-26) the distortion effects those two rooms' particle files share (GanonB
// Pscene081, Fire Mountain Pscene201; the stage's particle file from its STAG record, field +0x0A >> 3), besides
// kagerou00: it_sp_magt_kagero 0xC06C and ak_sp_mtdragonkagerou 0xC06D, and the shared file's
// it_jp_kakomi_kagero00 0x445B (a haze around something, any stage). Names from the game's effect-name table (cking.rpx
// 101FB02C, one pointer per effect id's low 12 bits)
inline bool heat_haze_effect(uint16_t id) {
    return id == 0x4004 || id == 0x8120 || id == 0x814C || id == 0xC06C || id == 0xC06D || id == 0x445B;
}
inline bool hides_heat_haze(const State& s) { return s.vr && s.noHeatHaze; }
// the live haze emitters, by address: every emitter the game makes passes JPAEmitterManager::createSimpleEmitterID
// (02821448, game_hooks.cpp) with its effect id, so an address reused for another effect leaves the list as it's made
struct HazeEmitters {
    static constexpr int kMax = 64;
    uint32_t emitter[kMax] = {};
    int count = 0;
    void made(uint32_t e, uint16_t id) {
        forget(e);
        if (e && heat_haze_effect(id) && count < kMax) emitter[count++] = e;
    }
    void forget(uint32_t e) {
        for (int i = 0; i < count; ++i)
            if (emitter[i] == e) {
                emitter[i] = emitter[--count];
                return;
            }
    }
    bool has(uint32_t e) const {
        for (int i = 0; i < count; ++i)
            if (emitter[i] == e) return true;
        return false;
    }
};
// ---- the ghost ship's fire on the open sea (2026-12-08, a player's video: one of its blue flames drawn as a sharp
// orange teardrop, a different flame every few frames; the cause not found). Its fire is effect 0x8306 (Pscene
// particle files: the torch fire with the main flame's colour made blue, (0, 24, 150)); its child sparks keep the
// torch's yellow and red ((255, 200, 16), (200, 0, 0)), the only orange of that effect. On the sea stage ("sea") in VR,
// those emitters' children are left out of the draw (only the draw: they keep running). Not a root-cause fix
inline bool ghost_fire_effect(uint16_t id) { return id == 0x8306; }
struct GhostFireEmitters {
    static constexpr int kMax = 64;
    uint32_t emitter[kMax] = {};
    int count = 0;
    void made(uint32_t e, uint16_t id) {
        forget(e);
        if (e && ghost_fire_effect(id) && count < kMax) emitter[count++] = e;
    }
    void forget(uint32_t e) {
        for (int i = 0; i < count; ++i)
            if (emitter[i] == e) {
                emitter[i] = emitter[--count];
                return;
            }
    }
    bool has(uint32_t e) const {
        for (int i = 0; i < count; ++i)
            if (emitter[i] == e) return true;
        return false;
    }
};
// (game thread: at each emitter's creation; read in dPa_control_c::draw, mods/vr_hooks.cpp)
void particle_emitter_made(uint32_t emitter, uint16_t id);

// the live conditions (game thread)
State state();

}  // namespace vr::ui
