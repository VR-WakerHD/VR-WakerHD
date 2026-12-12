// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// VR mode, game thread: see vr_game.h and docs/VR_ARCHITECTURE.md.
//
// WWHD layouts used here (decomp/wwhd_src headers, offsets of the HD build):
//   camera_class (camera_draw 024FFC40): eye +0xDC, center +0xE8, up +0xF4 (cXyz), bank +0x100 (s16)
//   fopAc_ac_c: current.pos +0x314, current.angle.y +0x322 (Link's heading), eyePos +0x37C
//   daPy_lk_c: mpEquipItemModel +0x4440, mCameraInfoIdx +0x69BC, mSwordTopPos +0x3E4,
//     m36C4 (sword root) +0x72CC, m36D0 (previous tip) +0x72D8, m36DC (previous root) +0x72E4,
//     dCcD_Cps mAtCps[3] +0x7B1C (0x138 each): cCcD_ObjAt mSPrm +0x00 (bit 0: attack set), mRPrm +0x04
//     (bit 0: hit), mHitObj +0x08; dCcD_GObjAt mVec +0x7C; cM3dGCps +0x118: start +0, end +0xC
//   dComIfG_play_c (0x1046F0B0): mCameraInfo[1] +0x4858 (0x34 each), mCameraAttentionStatus +0x08
//   J3DModel: mpMtxBlock +0x2C -> world matrices (3x4 row-major) +0x10, count (u16) +0x2C; flags (u16) +4,
//     | 0x10 marks the matrices changed (J3DModel::setAnmMtx in HD: the skin is rebuilt from them)
//   daPy_lk_c::mpCLModel +0x448 (Link's body); arm joints 6/7/8 (left upper arm, forearm, hand), 10/11/12 (right)
//   dComIfG_play_c +0x5134: the stage name ("sea_T" title, "Name" file select)
// Movement: Link turns the stick into a world angle with dCam_getControledAngleY (024F8018), the camera's
// controlled angle (held while the stick is pushed so Link does not spiral as the follow camera swings round).
// In VR gameplay that angle is the head's heading (controlled_angle_hook), the stick itself is untouched.
// Arms: daPy_lk_c::jointCB1 (02403150) runs right after mpCLModel->calc() in Link's execute (the game's own foot
// IK writes joint matrices there); everything after it (hand positions, the sword and hands models) reads them,
// so the arms posed after it (link_arms) move the skin, the hands and what they hold.
// The sword's attack is the game's own (daPy_lk_c::setSwordAtCollision builds mAtCps from the blade's
// previous and current positions while a cut is active): a physical swing presses B, so the game chooses,
// animates and times the cut with its damage, cooldowns, combos, sounds and enemy reactions; while the
// game's attack is set, the three capsules are moved to the tracked blade's sweep before the collision
// check (dCcS::Move runs in the scene's draw, after every actor's execute).
#include "vr_game.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "aspect.h"
#include "interp.h"
#include "gfx/renderer.h"
#include "gfx/vulkan/motion_history.h"
#include "gfx/display_modes.h"
#include "overlay/overlay.h"
#include "overlay/text_entry.h"
#include "input_map.h"
#include "guest_addr.h"
#include "mods/camera_mouse.h"
#include "mods/item_icons.h"
#include "mods/story_item_buttons.h"
#include "runtime.h"
#include "screenshot.h"
#include "vr.h"
#include "vr_arm.h"
#include "vr_bindings.h"
#include "vr_camera.h"
#include "vr_chart_copy.h"
#include "vr_head.h"
#include "vr_ik.h"
#include "vr_locomotion.h"
#include "vr_swing.h"
#include "vr_sword_motion.h"
#include "vr_head_keep.h"
#include "vr_sword.h"
#include "vr_baton.h"
#include "vr_item_wheel.h"
#include "vr_item_wheel_draw.h"
#include "vr_wrist_hud.h"
#include "vr_laser.h"
#include "vr_handheld.h"
#include "vr_ui.h"
#include "vr_god_hands.h"
namespace gfxvk::vr_god_hands_draw { void prewarm(); }  // (the God Hands' shaders compiled ahead, on a worker thread)
namespace gfxvk::vr_handheld_draw { void want_prewarm(); }  // (the handheld GamePad made ahead of its first pull-out)
#include "vr_test_env.h"
#include "vr_bow.h"
#include "vr_sail_view.h"
#include "vr_bud_view.h"
#include "vr_blade_push.h"
#include "platform/host.h"

namespace interp { float pass_t(); uint64_t logic_steps(); int output_fps(); }
namespace gx2 { uint64_t swaps_in_flight(); uint64_t swaps_issued(); }  // (gx2_core.cpp: swaps queued, not yet executed; issued)

namespace vr::game {
namespace {
constexpr uint32_t kCamEye = 0xDC, kCamCenter = 0xE8, kCamUp = 0xF4, kCamBank = 0x100;
constexpr uint32_t kPos = 0x314, kHeading = 0x322, kShapeAngleY = 0x32A, kEyePos = 0x37C;
// Link's facing as the HD game keeps it: his current.angle.y and shape_angle.y, and the d_a_player statics' copies of
// both that the game restores into him at every update (0240D130; WWHD_LINK_WARP and the editor's fly camera move
// them too). Setting the actor's alone was undone at his next step.
const uint32_t kKeptAngleY = GD(0x1046CD12), kKeptShapeAngleY = GD(0x1046CD0A);
void set_link_facing(uint32_t link, int16_t facing) {
    st16(link + kHeading, uint16_t(facing));       // current.angle.y (the way he moves)
    st16(link + kShapeAngleY, uint16_t(facing));   // shape_angle.y (the way his model faces)
    st16(kKeptAngleY, uint16_t(facing));
    st16(kKeptShapeAngleY, uint16_t(facing));
}
// (VR fork) his position across his execute: daPy_lk_c::execute starts with current.pos = l_debug_keep_pos (kept from the
// end of the execute before), so a move written to current.pos alone before his logic was undone. Room scale's walk
// and the turn about his eyes (room_scale_move) never moved him; both are written to both now, as his facing is
const uint32_t kKeptPos = GD(0x1046CD48);  // l_debug_keep_pos (cXyz)
float g_vrXZMoved = 0;  // (the spring diagnostic: how far VR moved Link this step, set_link_xz's moves summed)
void set_link_xz(uint32_t link, float x, float z) {
    {
        const float ox = float(ldf32(link + kPos)), oz = float(ldf32(link + kPos + 8));
        if (std::isfinite(ox) && std::isfinite(oz)) g_vrXZMoved += std::hypot(x - ox, z - oz);
    }
    stf32(link + kPos, x);
    stf32(link + kPos + 8, z);
    stf32(kKeptPos, x);
    stf32(kKeptPos + 8, z);
}
constexpr uint32_t kEquipModel = 0x4440, kCameraInfoIdx = 0x69BC, kCurProc = 0x65F0;
// (carrying, standing: daPyProc_GRAB_WAIT_e, daPyProc_GRAB_HEAVY_WAIT_e; walking backwards moves him there too)
constexpr uint32_t kProcGrabWait = 0x73, kProcGrabHeavyWait = 0x74;
constexpr uint32_t kWaterY = 0x6A28;  // mWaterY: the water's surface height where he is (mods.cpp's swim effect)
constexpr uint32_t kKeptEquipActor = 0x6594;  // mActorKeepEquip.mActor (+0x6590 the keep, +4 the actor)
constexpr uint32_t kKeptGrabActor = 0x65A4;   // mActorKeepGrab.mActor (+0x65A0 the keep, +4 the actor)
// Link carries something over his head (a pot, a barrel, a rock: the grabbed actor with its carry flag,
// fopAcM_checkCarryNow), not the stick he holds as a weapon (kept as grabbed too)
bool carries_overhead(uint32_t link) {
    constexpr uint32_t kActorStatus = 0x2E0, kCarryNow = 0x2000;
    const uint32_t actor = link ? ld32(link + kKeptGrabActor) : 0;
    return actor && actor != ld32(link + kKeptEquipActor) && (ld32(actor + kActorStatus) & kCarryNow);
}
// a bomb Link carries (fpcNm_BOMB_e 0x126, fpcNm_Bomb2_e 0x127): held in the hand and thrown with it in first person
// (docs/VR_HELD_ITEMS.md, "Bombs in the hand"), not hidden and not over his head as other carried things
constexpr uint32_t kActorName = 0x8;  // base_process_class's profile name (fpcM_GetName)
uint32_t carried_bomb(uint32_t link) {
    if (!carries_overhead(link)) return 0;
    const uint32_t actor = ld32(link + kKeptGrabActor);
    const int16_t name = int16_t(ld16(actor + kActorName));
    return name == 0x126 || name == 0x127 ? actor : 0;
}
constexpr uint32_t kBokoModel = 0x3B4;        // daBoko_c::mpModel: a weapon picked up from an enemy (the stick)
constexpr uint32_t kModelBaseMtx = 0xC8;      // J3DModel::mBaseTransformMtx (3x4, as a joint matrix)
// Link's held weapon's model: his own (mpEquipItemModel), or, holding a weapon picked up from an enemy (the stick,
// mEquipItem 0x101), that weapon actor's own model. It is never his mpEquipItemModel: his setItemModel places the
// actor's model at his left hand each step (lHand x a fixed offset, about 62 units out), and the actor follows it
// (daBoko_c::procCarry). Reading only mpEquipItemModel, the VR sword path never saw the stick
uint16_t game_item(uint32_t link);  // (below: the held item as the game has it, also while his draw has changed it)
// the Deku Leaf, and the open leaf the game holds while he glides on it (its held item 0x102 then, its own model: seen in
// a headset log, 2026-11-03)
constexpr uint16_t kItemDekuLeafOpen = 0x102;
inline bool deku_leaf_item(uint16_t item) { return item == kItemDekuLeaf || item == kItemDekuLeafOpen; }
// steps a picked-up weapon (the stick) has been held: after kStickSettleSteps its geometry is kept (measure_held)
int g_stickHeldSteps = 0;
constexpr int kStickSettleSteps = 15;  // (half a second: the pickup's animation over)
uint32_t held_model(uint32_t link) {
    if (game_item(link) != kItemEnemyWeapon) return ld32(link + kEquipModel);
    const uint32_t actor = ld32(link + kKeptEquipActor);
    return actor ? ld32(actor + kBokoModel) : 0;
}
// the yaw of Link's own frame (vr_ik.h link_frame_angle): the way he moves, or on a ledge the way his model faces
float link_frame_heading(uint32_t link) {
    return s16_to_radians(link_frame_angle(ld32(link + kCurProc), int16_t(ld16(link + kHeading)), int16_t(ld16(link + kShapeAngleY))));
}
// the models the game attaches to Link's hands besides mpEquipItemModel (found at run time by their roots on his
// hand joints): the sword's hilt (with the blade, on his left hand) and the shield (on his right hand)
constexpr uint32_t kHiltModel = 0xCF8, kShieldModel = 0xE80;
// the Master Sword's sheath on his back (podms: PlayerModelState mpPodmsModel, +0xEC of the state at +0xD90; drawn with
// a Master Sword equipped, 0x39/0x3A/0x3E). The Hero's Sword's sheath is part of his body model (cl)
constexpr uint32_t kSheathModel = 0xE7C;
// the Mirror Shield's glow (mpYmsls00Model: its base copied from the shield's each step) and its ray (mMirrorPacket)
constexpr uint32_t kShieldLightModel = 0x43B4, kMirrorPacket = 0xF8C;
// the Master Sword's glow (mpSwordModel1, item models at +0xD90, +0x3BE8): the game copies the blade's base matrix into
// it each step (daPy_lk_c's setItemModel) and calculates it in Link's draw (updateDLSetLight); the light-saber emitter
// of the Chance mode and the soup follows its joint
constexpr uint32_t kSwordGlowModel = 0x4978;
constexpr uint32_t kSwordTop = 0x3E4, kSwordRoot = 0x72CC, kSwordPrevTop = 0x72D8, kSwordPrevRoot = 0x72E4;
constexpr uint32_t kAtCps = 0x7B1C, kCpsStride = 0x138, kCpsGeometry = 0x118, kAtVec = 0x7C;
constexpr uint32_t kCpsRadius = 0x134;  // the capsule's radius (cM3dGCps at kCpsGeometry: start, end, ..., mRadius +0x1C)
constexpr uint32_t kPlayCameraInfo = 0x4858, kCameraInfoSize = 0x34, kAttentionStatus = 0x08;
constexpr uint32_t kCloseCameraStatus = 0x20;  // dCamAttnStts_00000020_e: Link's draw hides head, hair, hat
constexpr float kStepSeconds = 1.0f / 30.0f;
constexpr uint32_t kBodyModel = 0x448, kMtxBlock = 0x2C, kMtxBlockFlags = 4, kMtxBlockMatrices = 0x10;
constexpr uint32_t kMatricesChanged = 0x10;
constexpr uint32_t kPlayStage = 0x5134;
constexpr int kHeadJointIndex = 15;      // Link's head joint (body model)
// game units from the head joint forward to between his eyes until the game's eye point gave his own (eye_forward_sample)
constexpr float kEyeForwardDefault = 4.0f;
constexpr int kArmJoints[2][3] = {{6, 7, 8}, {10, 11, 12}};  // Link's left and right: upper arm, forearm, hand
constexpr int kClavicleJoints[2] = {5, 9};                    // their parents (checked at run time: a short bone)

Vec3 ld_vec(uint32_t a) { return {float(ldf32(a)), float(ldf32(a + 4)), float(ldf32(a + 8))}; }
void st_vec(uint32_t a, Vec3 v) { stf32(a, v.x); stf32(a + 4, v.y); stf32(a + 8, v.z); }
uint32_t play() { return GD(0x1046F0B0); }
// Link conducts with the Wind Waker: the game's metronome (dComIfGp_setMetronomeOn, play +0x5BD1), set by
// daPy_lk_c::procTactWait_init and cleared at the song's end, a cancel or a talk (gfx/gamepad_ui_state.cpp reads it
// too). While it is on, the sticks and hands play the Wind Waker (vr_baton.h, docs/VR_WIND_WAKER.md)
// (upstream v0.6, the Japanese game: dComIfG_play_c moved from +0x5AB0; GI() maps a canonical USA offset)
#define kPlayMetronome GI(0x5BD1u)
bool conducting() { return ld8(play() + kPlayMetronome) != 0; }
constexpr uint8_t kWindWakerItem = 0x22;  // the Wind Waker's item number (the save's and the wheel's)
// normal play for the view: also while Link conducts, which the game shows with a camera of its own (an event to
// aspect::gameplay_camera); the view stays as chosen, first person or third (docs/VR_WIND_WAKER.md, "The view")
// and a conversation in first person (docs/VR_CUTSCENE_TEXT.md, "Conversations in first person", vr.firstPersonTalk):
// the view stays at Link's eyes, his head hidden and his arms on the controllers, instead of the game's camera; the
// text box is held in the world (talk_text_anchor). Third person keeps the game's camera for it, as for every event
bool talk_first_person();
// and a ReDead's shriek and grab (asked for, 2026-11-30: "it switches the camera into 3rd person. We need it to stay in 1st
// person and keep links camera view direction the same position"): events with cameras of their own, 700 units off and 200
// in front of him, and at their end the view was anchored again facing his way. Only the view: the pad, the sword and the
// rest stay as in the event, so shaking loose is the game's own
// and a Poe entering Link (asked for, 2026-11-30: "when the Poes possess you and take over link it cuts into a third person
// too"): an event of its own, the camera stopped behind him. The confusion after it is normal play
bool redead_first_person();
bool play_view() { return aspect::gameplay_or_conducting() || talk_first_person() || redead_first_person(); }
// Link looks through the telescope (player status 0 TELESCOPE_LOOK, play +0x5CD8 bit 0x200000; docs/VR_TELESCOPE.md)
#define kPlayPlayerStatus0 GI(0x5CD8u)
constexpr uint32_t kTelescopeLook = 0x200000;
// the camera view (docs/VR_CONTROLS.md, "Third-person view"): first person (the head at Link's eyes, his head hidden)
// or the game's own third-person camera with the head looking around it, toggled by a right stick click; normal play
// only (events, cutscenes, menus have their own camera either way)
// (test captures: WWHD_VR_TEST_THIRD_PERSON=1 starts in third person)
std::atomic<bool> g_thirdPerson{[] { const char* e = std::getenv("WWHD_VR_TEST_THIRD_PERSON"); return e && *e == '1'; }()};
bool third_person() { return g_thirdPerson.load() && play_view(); }
// (the settings copied only during a conversation: play_view runs on every draw of every model)
bool talk_first_person() { return vr::active() && !g_thirdPerson.load() && aspect::talk_camera() && config().firstPersonTalk; }
bool redead_first_person() { return vr::active() && !g_thirdPerson.load() && (aspect::redead_camera() || aspect::poe_camera()); }
ClickToggle g_viewToggle;
// the view mode (vr_sail_view.h, docs/VR_SAILING_VIEWS.md): the one state the right stick's click changes (under
// g_mutex), first or third person and, while sailing, the boat's three views. g_thirdPerson is only its copy for the
// gates that read it without the lock: true in every mode but first person (Link's head shown, no motion controls)
ViewCycle g_view{g_thirdPerson.load() ? ViewMode::ThirdPerson : ViewMode::FirstPerson};
// a Baba Bud's third-person view (vr_bud_view.h): switched there from first person, switched back here (under g_mutex)
BudView g_budView;
std::atomic<bool> g_boatView{false};  // (one of the boat's views: the Red Lion's or Free Roam; the UI's reads: vr_ui.cpp)
std::atomic<bool> g_freeRoamView{false};
// (the God Hands, docs/VR_GOD_HANDS_PLAN.md stage 4) Link held in a God Hand, or just thrown from one: he is off the
// boat, but sailing's views (the Free Roam Camera) carry on as if he rode it until he lands (riding_ship, sail_state)
std::atomic<bool> g_ghLinkSession{false};  // (the Free Roam Camera: Link not drawn, link_hidden; read by his draw's hook)
// (pad read, under g_mutex) the God Hands on or off in the Free Roam Camera: both grips together (vr_god_hands.h
// Toggle), off on entering it. Off, Link isn't drawn there either (g_ghLinkHidden, read by his draw's hook: link_hidden)
god_hands::Toggle g_ghToggle;
std::atomic<bool> g_ghOn{false};
std::atomic<bool> g_ghLinkHidden{false};
// (pad read, under g_mutex) the right stick aims an item in one of the boat's views: the Free Roam Camera's slide and
// the neck view's turn wait meanwhile (CameraOverride)
bool g_boatAimStick = false;
void view_mode_changed(const char* why) {
    g_thirdPerson = g_view.third_person();
    g_boatView = boat_view_mode(g_view.mode);
    g_freeRoamView = g_view.mode == ViewMode::FreeRoam;
    LOG("[vr] view: %s%s%s", view_mode_name(g_view.mode), why ? " " : "", why ? why : "");
}
bool telescope_view() {
    const bool on = vr::active() && (ld32(play() + kPlayPlayerStatus0) & kTelescopeLook) != 0;
    static bool was = false;
    if (on != was) {
        was = on;
        LOG("[vr] telescope view %s", on ? "begins" : "ends");
    }
    return on;
}
// Link aims the Picto Box or the Deluxe Picto Box (docs/VR_PICTO_BOX.md): player status 1 PICTO_BOX_AIM (play +0x5CDC
// bit 8), set by daPy_lk_c::procScope_init, the telescope's own procedure (its other mode: TELESCOPE_LOOK). The same
// first-person subject camera and the same zoom (the left stick's Y narrows its field of view) as the telescope
#define kPlayPlayerStatus1 GI(0x5CDCu)
constexpr uint32_t kPictoBoxAim = 0x8;
bool picto_aim() { return (ld32(play() + kPlayPlayerStatus1) & kPictoBoxAim) != 0; }
bool picto_view() {
    const bool aim = picto_aim();
    static bool was = false;
    if (aim != was) {
        was = aim;
        LOG("[vr] Picto Box view %s (%s)", aim ? "begins" : "ends", vr::active() ? "VR" : "not in VR");
    }
    return vr::active() && aim;
}
// the telescope or a Picto Box: the subject camera with its zoom, the head aiming it (the magnification, and the
// gates that keep the sticks and hands to the item while it is used)
bool subject_zoom_view() { return telescope_view() || picto_view(); }

std::mutex g_mutex;  // everything below: camera draw, Link's execute and the pad filter may differ in thread

// Link, sampled at each logic step (the camera blends between the last two like the drawn model)
struct LinkStep {
    uint32_t link = 0;
    uint64_t step = ~0ull;
    Vec3 pos, prevPos;
    Vec3 roomPush;         // game units: the part of pos - prevPos that was the room-scale move (g_room), not the game's
    float heading = 0;     // radians, game convention
    float prevHeading = 0; // the step before's (the lean-back limit turns with his drawn model: head_in_game)
    bool headingSeeded = false;
    float eyeHeight = 110; // height of Link's eyes above his feet (game units), held against his idle sway
    float waterY = -INFINITY;  // the water's surface where he is (mWaterY), this step; -infinity: none read (head_in_game)
    float turnPrev = 0, turnCur = 0;  // g_head.turn_total() at the last two steps (frame_correct: the body turned since)
    // filtered horizontal offset from his feet to his eyes: his head joint (forward of his feet when he leans or runs)
    // plus the eyes' distance in front of it; without it the camera sat behind his head, his body in front of the view
    Vec3 eyeOffset;
    // the eye point (offset and height) of the step before, blended to this step's as Link's position is (anchor):
    // both change once a step, and drawn unblended they moved the view in 30 Hz steps (docs/VR_FIRST_PERSON_CAMERA.md,
    // "Steady between steps")
    Vec3 prevEyeOffset;
    float prevEyeHeight = 110;
    bool eyeBlendSeeded = false;
    Vec3 headToEye;  // this step's eye point less his head joint: his animated head's facing
    bool eyeOffsetLogged = false;
    Settled<float> eyeHeightHeld;
    // standing in place: the eye height is held against his animations (link_executed); `heightFollow` while it follows
    // as before after a posture or a lasting change until caught up, `heightAway` the seconds his eyes have been far
    bool heightFollow = false;
    float heightAway = 0, heightPeak = 0;
    uint32_t heightPeakProc = 0;
    Settled<Vec3> eyeOffsetHeld;  // in Link's frame (x right, z forward): turning him turns it at once
    // the eye point held while his body turns to follow the head, then glided to his eyes (link_executed)
    bool eyeHold = false, eyeGlide = false;
    Vec3 eyeHoldPoint;
    bool heightSeeded = false, offsetSeeded = false;  // the first measurement of a Link is taken as it is
    Settled<float> eyeForward;     // his eyes in front of his head joint, from the game's eye point (vr_camera.h)
    bool forwardSeeded = false, forwardLogged = false;
    // diagnostics: how far the camera's base moved while Link stood still (should be 0)
    float stillDrift = 0, stillHeight = 0;
    int stillSteps = 0;
    bool valid = false;
} g_link;

// The first-person VR head (vr_head.h, docs/VR_HEAD_CONTROLLER.md): the one owner of the tracking space's place in the
// game world (the mapping), the room-scale origin, the calibration, the turns and the head pose each frame is drawn
// with (g_mutex). The rest of this file reads it through the aliases below and changes it only through its methods
// (the aliases are const: a write elsewhere does not compile)
HeadController g_head;
const WorldMapping& g_map = g_head.mapping();
const RoomScale& g_room = g_head.room();
constexpr float kLeanBackMetres = 0.08f;  // (head_in_game) how far behind his eyes the view may lean
// (diagnostics, the 10 s input summary) the head's farthest lean from the view's anchor (m), re-anchors after events,
// reads whose position the runtime only estimated, hand targets beyond Link's reach (count, farthest, units)
float g_maxLean = 0;
uint32_t g_reanchors = 0, g_estimatedReads[2] = {}, g_outOfReach[2] = {};
float g_maxOutOfReach[2] = {};
// the body's facing (vr_ik.h BodyFollow, tracking space): the player's torso for the arms and swings, and the way Link
// faces while he stands (link_executing); the game's own heading for Link while it turns him (filter_pad)
BodyFollow g_body;
// lock-on in first-person play: the view's base brings the target in front of where the head looked (vr_ik.h
// LockOnView, docs/VR_BODY_FOLLOW.md "Lock-on")
LockOnView g_lockOn;
bool g_spinActive = false;  // a spin attack's view turn under way (its start's facing and shoulders taken)
// the yaw of the line between Link's shoulders (clavicle origins) as his body was last drawn, before anything is hidden
// (frame_correct); NaN when not seen
std::atomic<float> g_drawnShoulders{NAN};
// the direction of the game's sword tip from Link in a spin attack (link_executed); NaN otherwise
std::atomic<float> g_gameSwordYaw{NAN};
float g_spinTurned = 0;      // (diagnostics) radians his shoulders turned in it
bool g_spinFromShoulders = false;
bool g_spinBySword = false;
float& g_bodyYaw = g_body.yaw;
float g_cameraHeading = 0;    // the game camera's own heading (its logic), for the stick
bool g_haveCameraHeading = false;
Turner g_turner;
// Smooth turning, every frame (docs/VR_CONTROLS.md, "Smooth turning every frame"). The controllers are read where the
// game reads its pad, once a logic step (30 a second: the log's "300 pad reads" in 10 s), and the turn was applied
// there: at 120 degrees a second the view stood still for two frames of three and jumped 4 degrees on the third, while
// the head's own turns are read for each frame (reported in the headset: the stick's turn jittery and blurred, the
// head's smooth). The pad read now decides whether the stick may turn (filter_pad_controllers); each frame's camera
// (CameraOverride) reads the stick again and turns by it over the time between the frames' predicted display times,
// the headset's own clock the head's pose is predicted for: each frame shown turns by the same share (the game
// thread's own time between its frames varied by a few milliseconds: 1.59 degrees on some frames, 1.33 meant), and a
// stick pushed or let go changes the speed from that frame on, not at the next pad read. Snap turns stay at the pad
// read: one step each
struct SmoothTurn {
    bool allowed = false;  // the right stick turns the view (not in the wheel, conducting, aiming, third person...)
    std::chrono::steady_clock::time_point read{}, lastFrame{};
    XrTime lastDisplay = 0;
    float lastRate = 0;          // (the last frame's stick rate, radians a second: the frames after it carry it on)
    bool lastRateValid = false;  // (it turned the last frame)
} g_smoothTurn;
constexpr float kSmoothTurnStale = 0.1f;  // seconds: a stick older than this (the pad not read: a pause) does not turn
// when the game last read the pad (filter_pad_controllers, at its 30 Hz steps): while it does, the controllers are read
// again every frame (CameraOverride), so the hands follow them at the headset's rate, not the steps'
std::chrono::steady_clock::time_point g_padReadAt{};
RecenterGesture g_gesture;
SwingDetector g_swing;
// the sword hand's sword, measured at the headset's frame rate (docs/VR_SWORD_COMBAT_PLAN.md, stage 1)
SwordMotion g_swordMotion;
BladeSwing g_bladeSwing;  // (vr.swordPlayerOnly) real swings of the blade, not light movements (vr_sword_motion.h)
int g_physicalBaseAtp = 1;
// (2026-12-03, vr.swordUpwardSwings) this step's swing moving more up than across or forward (rising): off, such a
// swing does not cut. (The upward push, by speed, the edge and the Deku Leaf's gust, removed 2026-12-03 at the owner's
// ask: "remove your push mechanic it doesn't work")
bool g_physicalRising = false;
// (2026-12-03, asked for again: "add back in the setting the Upward swing for speed and angles") an upward swing cuts only
// when fast (vr.swordUpwardHitSpeed, the swing's peak so far at the blade's measuring point) with the edge leading (the
// blade turned from edge-on to its motion by at most vr.swordEdgeDegrees); otherwise it does not cut, and the blade's
// push (vr_blade_push.h) is all it does. This step's, read by the next step's `allowed` as g_physicalRising is
bool g_physicalEdge = false;
std::atomic<uint64_t> g_bladeTouchStep{0};  // (vr_blade_push.h: the last step the blade was pressed into a movable body)
float g_physicalPeak = 0, g_physicalEdgeDeg = 90;
Vec3 g_physicalPath;  // (the hand's path the upward check judged this step: the log)
int g_physicalHits = 0, g_attackHits = 0;
// (2026-11-20, asked for: "make sure links voice plays with the swings too") Link's own voice at a physical swing's
// start with vr.swordPlayerOnly, as the game's cuts give it: daPy_lk_c::voiceStart (02443880, the vtable's 0xE4), 0 a
// normal cut's (procCutA_init's voiceStart(0)), 1 a finishing cut's; kVoiceGapSteps at least between two (a flurry
// does not stack them; the game's own cuts come no faster)
// daPy_lk_c::voiceStart 0x02443880: GC(0x02443880) at its call (the build map: a European game's address)
constexpr uint64_t kVoiceGapSteps = 8;  // (0.27 s)
int g_swingVoice = -1;                  // (the voice this swing's start asks for, link_executed; -1 none)
uint64_t g_lastVoiceStep = 0;  // (diagnostics) targets hit in the current armed stretch / game attack  // the physical sword's attack power as the game set it (setNormalCutAtParam)
SwingDetector g_offSwing;            // the off hand's swings (the boomerang's downward throw)
// (2026-12-04, the owner: "when the player has the empty bottle out and swings their hand it performs the bottle's
// action ... copying deku leaf is good but use the sword swings set as the blueprint for swings with the bottle") the
// empty bottle's hand: the sword's swing detection run on it (its thresholds, its full-swing rule, as the boomerang's);
// a full swing presses the bottle's button for two logic steps (g_bottleFrom..g_bottleTo), the game's own swing
SwingDetector g_bottleSwing;
uint64_t g_bottleFrom = 0, g_bottleTo = 0;
constexpr uint16_t kItemEmptyBottle = 0x50;  // dItemNo_EMPTY_BOTTLE_e
FlapDetector g_leafFlap;             // the left hand's quick swings up or down (the Deku Leaf)
uint64_t g_throwFrom = 0, g_throwTo = 0;  // logic steps during which an off-hand swing holds the boomerang's button
HitLedger g_ledger;
PhysicalSword g_physical;
uint32_t g_physicalLink = 0;  // Link whose capsules the physical sword armed (unarmed before his next execute)
uint64_t g_trailHiddenFrom = 0;  // (1 + the step of the last downward swing in first person: its trail hidden)
uint64_t g_bFrom = 0, g_bTo = 0;   // logic steps during which a swing holds B
bool g_bThrust = false;            // that swing was a thrust: the stick held forward with B (thrust_press)
bool g_bHammer = false;            // that swing was made with the Skull Hammer: its own button, never B
bool g_padZL = false, g_padZLShield = false, g_padA = false;
// the tracked shield's front panel as last drawn (link_draw_begin), for shield_check: its centre, its face's normal (out
// of its front), in the game's world
struct ShieldPanel { bool valid = false; uint32_t link = 0; Vec3 centre, face; };
std::mutex g_panelMutex;
ShieldPanel g_shieldPanel;
// The lock-on taken again (asked for, 2026-11-05: "camera lost tracking ... we should always track and be facing the
// enemy"): the game let go of its target 6 times in a play test with ZL still held, and with Z held it takes no new
// one. From g_lockLostAt (the step it let go, ZL held) ZL is let go for one pad read kRelockFirst steps on, and again
// every kRelockEvery steps while none came, kRelockTries times: each new press locks onto the nearest enemy, as a
// press of Z does
uint64_t g_lockLostAt = 0;
int g_relockTries = 0;
constexpr uint64_t kRelockFirst = 2, kRelockEvery = 15;
constexpr int kRelockTries = 3;  // (diagnostics) ZL in the last pad read, and held by the shield's lock
bool g_bParry = false;             // that swing was made in a parry's window: A, the game's parry (docs/VR_CONTROLS.md)
bool g_bVertical = false;          // that swing was a downward one: locked on, the game's vertical slash (vertical_press)
// (2026-11-05, a player's log: 9 of 21 locked-on downward swings did nothing, most 1 to 3 steps after another attack
// began, the hand only 0.09-0.12 m down: the hand coming back from a thrust or a side cut, taken for a swing while Link
// was still in his attack, and fast real swings the game was still too busy for) A full swing within kPhantomSteps of
// the last is the hand's return: no press. A press that started no sword move is queued: pressed again once his attack
// is over, for kQueueSteps at most (swing_queue_step)
constexpr uint64_t kPhantomSteps = 5;   // (0.17 s: no chop is made in that time after another full swing)
constexpr uint64_t kQueueSteps = 20;    // (0.67 s: a queued swing still pressed, then dropped)
uint64_t g_lastFullSwing = 0;           // the step of the last full swing of the sword hand
uint32_t g_moveSerial = 0;              // sword moves the game has begun (link_executed)
struct QueuedSwing {
    bool active = false;
    uint64_t until = 0;
    uint32_t serial = 0;
    bool thrust = false, vertical = false, comboReset = false;
    int side = 0;
} g_queued;
int g_bSide = 0;                   // that side swing's side (+1 to the right): locked on, the game's side cut
// Parry attacks in first person (docs/VR_CONTROLS.md, "Parry attacks"). The game parries (daPy_lk_c::changeSpecialBattle)
// on A with Link locked on to an enemy whose parry window is open, the action prompt the parry's (do status 0x1A); a
// swing pressed B, never A, and the prompt is not shown in VR. Read on the game thread once a step (link_executed)
constexpr uint32_t kLockOnActor = 0x65B0;  // daPy_lk_c::mpAttnActorLockOn
constexpr uint32_t kRollCutCentre = 0x7314;  // daPy_lk_c::m370C: the point the parry roll's cut turns about (procBtRollCut)
// dComIfG_play_c::mDoStatus (the A button's action) at play + 0x5BB7 in HD, as setSpecialBattle (023EC478) stores the
// parry's 0x1A and mods/play_context.h has it; 0x4917 before (the GameCube's place), never the parry's or the jump
// attack's, so a swing never parried (a play test's 3 parries all by A, no window seen; 2026-11-05)
#define kPlayDoStatus GI(0x5BB7u)
constexpr uint8_t kDoStatusParry = 0x1A;    // dActStts_PARRY_e
// (2026-11-10, a player's logs and "they always expected A to be pressed first": 5 parries began from a swing just
// before the window and 2 from a flick of the sword hand, none from A) the sword no longer starts a parry: a swing's
// start or flick in the window, a full swing in it, a swing just before it (buffered or held for it). Only A starts it;
// a swing in the parry's move still makes the finishing cut (parry_cut_wait)
constexpr bool kParryBySwing = false;
constexpr uint64_t kParryCutWait = 45;      // (steps: 1.5 s) the finishing cut's wait for the player's swing at most
// (asked for: easier to land) the enemy's parry window (fopEn_enemy_c mBtStartFrame .. mBtEndFrame, its attack's frames,
// within mBtMaxDis) as Link's two checks read it in first person: kParryEarly frames earlier, kParryLate later, its reach
// kParryReach times as far; and a swing up to kParryBuffer steps before the window opens parries as it opens
constexpr uint32_t kBtMaxDis = 0x3B4, kBtStartFrame = 0x3B8, kBtEndFrame = 0x3BC;
// (12, 12 and 2 since 2026-11-05, asked for: "make it easier to initiate the start of a parry attack"; 8, 8, 1.5 before)
constexpr float kParryEarly = 12.0f, kParryLate = 12.0f, kParryReach = 2.0f;
constexpr uint64_t kParryBuffer = 24;  // (0.8 s; 18 before 2026-11-05)  // (0.6 s: the held swing below, before the window, included)
// Locked-on sword moves in first person (docs/VR_CONTROLS.md, "Locked-on sword moves"; Orca's training, 2026-11-04):
// each swing is the game's own move, chosen as on the GamePad by the stick with B (side swing: stick to its side;
// downward: middle, the vertical slash; thrust: forward), or A for the jump attack (a downward swing begun with the
// sword hand above the head, while the game offers it: do status 0x51). Repeated thrusts and vertical slashes each start
// the combo again (daPy_lk_c::m34C4, its count: the 4th of a combo is a finisher, which Orca refused as a thrust).
// A swing just before the locked-on enemy's parry window (kParryHoldFrames of its attack's frames) presses nothing
// and parries as the window opens (Orca: "No! You can only perform a parry by ... pressing A")
constexpr uint32_t kComboCount = 0x68E0;      // daPy_lk_c::m34C4
constexpr uint32_t kBtNowFrame = 0x3C0, kBtAttackType = 0x3C4;
constexpr uint8_t kDoStatusJumpAttack = 0x51;
constexpr float kParryHoldFrames = 12.0f;
bool g_bJump = false;          // that swing presses A: the jump attack
bool g_bComboReset = false;    // that swing's press starts the combo again (a thrust or vertical slash, locked on)
bool g_swingHigh = false;      // the swing in progress began with the sword hand above the head
constexpr float kJumpAttackAbove = 0.15f;  // metres over the head the hand starts the jump attack's swing
inline bool locked_on(uint32_t link) { return link && ld32(link + kLockOnActor) != 0; }
// the locked-on enemy is about to open its parry window (its attack under way, the window not yet open in Link's
// widened check)
inline bool parry_window_near(uint32_t link) {
    const uint32_t e = link ? ld32(link + kLockOnActor) : 0;
    if (!e || ld8(e + kBtAttackType) == 0) return false;
    const float now = float(ldf32(e + kBtNowFrame)), opens = float(ldf32(e + kBtStartFrame)) - kParryEarly - 1.5f;
    return std::isfinite(now) && std::isfinite(opens) && now < opens && now >= opens - kParryHoldFrames;
}
inline bool parry_move_proc(uint32_t proc) { return proc >= 0x5D && proc <= 0x64; }  // BT_JUMP .. BT_VERTICAL_JUMP_LAND
struct ParryState {
    bool ready = false;          // first person, locked on, the parry's prompt up: a swing parries
    int readySteps = 0;          // (the cue's pulses)
    bool inMove = false;         // Link in a parry's move (jump, roll, leap, their cuts)
    uint64_t moveStep = 0;       // the step it began
    uint64_t lastSwing = 0;      // the last swing's step, its start or its end (any weapon state)
    uint64_t lastFull = 0;       // the last full swing's step (the buffered parry)
    bool waitLogged = false;
} g_parry;
// the front swing's hits (vr_sword.h HammerHistory): the face's path, the attack's first step and what the game set it to
HammerHistory g_hammerPath;
uint64_t g_hammerLive = ~0ull, g_hammerLivePress = ~0ull;
bool g_hammerHit = false, g_hammerHeld = false;
uint32_t g_hammerAtType = 0;
uint8_t g_hammerAtp = 0;
float g_hammerGameRadius[3] = {};
// the Skull Hammer (vr_sword.h, docs/VR_SKULL_HAMMER.md): during g_bFrom..g_bTo a swing presses the hammer's own item
// button instead, with the left stick sideways for a side swing; its windup is skipped once, for the swing pressed at
// g_hammerPressStep
float g_hammerStick = 0;
// VR archery (vr_bow.h): the arrow put on the bow with the off hand, shot with either trigger
BowMachine g_bow;
uint64_t g_hammerPressStep = ~0ull;
bool g_hammerSkipped = true;
Blade g_prevGameBlade;
uint64_t g_prevBladeStep = ~0ull;
double g_prevBladeTime = 0;  // (stage 3c) the sword's pose sample time g_prevGameBlade was posed at (SwordMotion)
// (vr_blade_push.h) the tracked sword's blade this step and the step before, for its push in dCcS::Move (game thread)
struct PushBlade {
    Blade before, now;
    uint64_t step = ~0ull;
    Vec3 grip;  // the hand's grip
};
PushBlade g_pushBlade;
// (2026-12-04, the owner: "lets allow links hands to allow physically push things like the sword does, we can use the
// same force metrics there") each hand as a pusher too, as Link's posed hand is drawn: from the hand's joint along the
// controller's pointing way, the palm and fingers (12 cm, 4 cm thick); the sword's hand while it holds the sword is the
// blade's. [0] left, [1] right
PushBlade g_pushHands[2];
// (2026-12-04, the owner: "if a player reaches to grab a bomb flower or pot with their hands and that object touches
// their hand in VR, make the user pick up that item like they normally would") a hand touched the thing A would lift
// (blade_push_before): the step, the thing's process id and the hand; the pad presses A for it (as the carried things'
// throw does), so the game lifts it its own way
std::atomic<uint64_t> g_handLiftStep{0};
std::atomic<uint32_t> g_handLiftId{0};
std::atomic<int> g_handLiftHand{0};
// (2026-12-04, the owner: "use the left and right grip to confirm the user wants to pick up the item, if they press or
// hold it they should lift the item") a hand lifts only with its grip closed; that grip then is the lift's, not its own
// binding (R on the sword hand's: it throws what Link carries), until it is let go (as the tablet claims a grip)
bool g_liftGripClaim[2] = {false, false};
// Link's A-button attention entry (daPy_lk_c +0x6898 mpAttnEntryA: dAttList_c, its type +0x08, 4 carry; its actor's
// process id +0x0C) and the A button's action lift (0x04) or pick up (0x1B): the thing A lifts now, by process id
constexpr uint32_t kLinkAttnEntryA = 0x6898, kAttListType = 0x08, kAttListActorId = 0x0C, kAttnCarry = 4;
constexpr uint8_t kDoStatusLift = 0x04, kDoStatusPickUp = 0x1B;
xr::InputState g_input;
std::chrono::steady_clock::time_point g_lastInput{};
// movement: the heading "forward" on the stick means (game convention), and the constant between the game's
// controlled angle and the camera's view heading (measured while the stick is released)
float g_wantedHeading = 0;
bool g_haveWanted = false, g_stickPushed = false;
// the left stick pushed backwards (more than 100 degrees from forward): standing, Link is left to the game, which turns
// him round before he walks (body_follows_head)
bool g_stickBack = false;
// walking backwards (docs/VR_CONTROLS.md): Link stands facing the way you face while the stick points back, and VR moves
// him (back_slide) by g_backSlide: the stick from where the head looks, tracking space, length up to vr.moveSpeed
bool g_backStep = false;
// moving while aiming an item in first person (the bow, hookshot, boomerang, grappling hook: aiming_item): VR moves Link
// the stick's way by the same slide (back_slide), the game given no stick. Its aims walked him slowly or not at all
// (measured: the grappling hook's aim 0.00 a step, another 3.2, against 17 running), and moving while aiming was asked
// for with videos (2026-11-04: "freely move and freely aim")
bool g_aimStep = false;
Vec3 g_backSlide{};
int16_t g_angleOffset = 0;
bool g_haveAngleOffset = false;
// arms: tracking weight per Link arm (0 animation .. 1 controller), and whether this Link's arms check out
float g_armWeight[2] = {0, 0};
float g_detachWeight = 0;  // vr.detachedArms eased: 0 the arms held to Link's shoulders .. 1 detached
uint32_t g_armsCheckedLink = 0;
uint32_t g_armsPosedLink = 0;  // the Link whose hands' frames were measured from a clear pose (link_arms)
uint32_t g_armsWaitLink = 0;   // (its "not measured yet" logged once)
bool g_armsOk = false;
bool g_claviclesOk = false;
bool g_handsLogged[2] = {};
Vec3 g_hingeLocal[2];  // each elbow's hinge axis in its upper arm's frame (pose_arm_natural)
int g_jointSet[2] = {0, 1};  // the joint set (kArmJoints) of Link's left and right arm, checked at run time
Vec3 g_elbowPole[2] = {{0, -1, 0}, {0, -1, 0}};
Settled<Vec3> g_bodyHold;  // Link's head joint in his own frame, held against the run cycle (first person)
bool g_bodySeeded = false;
uint32_t g_bodyLink = 0;
Settled<Vec3> g_shoulderHold[2];  // each upper arm's root in Link's frame, held against the run cycle's bob
bool g_shoulderSeeded[2] = {};
uint32_t g_shoulderLink = 0;  // smoothed: the elbow never pops to another side between steps
// The wrist displays (docs/VR_WRIST_HUD.md): the head of the pass being drawn (first-person play) and each display's
// frame on its wrist at the last two logic steps (drawn blended between them, like his model)
Pose g_passHead;
bool g_passHeadValid = false;
Pose g_passXrHead;  // (that pass's head in the tracking space: Link's drawn hands into it, frame_correct)
std::atomic<bool> g_hhWantsHands{false};  // the handheld GamePad out in first person: his drawn hands wanted (frame_correct)
// the aiming laser (update_laser, below): set every pass with that pass's controllers and mapping; the pad reads set it
// only when no pass has for 100 ms
std::chrono::steady_clock::time_point g_laserPassAt{};
std::atomic<uint64_t> g_passSerial{0};  // counts the passes (camera overrides): the wrist displays' per-pass cache
// (diagnostics, WWHD_VR_TRACE_LAG=1) each hand's IK target at the last two logic steps and its scale from the
// controller's offset to the target: how far the drawn hand (from the steps) trails the controller at each frame
// Also what the arms re-aim from every frame (frame_correct): the two steps' targets and the controller's orientation
// (in the game world) they were aimed with
struct LagTrace {
    uint64_t step = ~0ull;
    Vec3 prev, cur;
    Quat prevRot, curRot;
    float k = 1;
    bool valid = false;
    Quat handRot;            // the hand as posed at the step curRot is from (game world)
    bool haveHand = false;
} g_lag[2];
// each pass (the camera override): how far each controller's wrist target has moved, and how far the controller has
// turned, since what the drawn arm blends were aimed at (by controller side; serial: the pass, g_passSerial)
struct FrameHand {
    bool valid = false;
    Vec3 delta;
    Quat turn;
    // the hand's turn now: as posed at the last step, turned by the controller's turn since that step. Not from the
    // drawn blend of two steps' hands: when Link's facing jumped (a full turn of the body: 136 degrees in a step,
    // measured) that blend swung the hand's turn through the turn mid-step while the controller held still, and the
    // hand and the sword in it flipped about (reported in the headset)
    Quat handNow;
    bool haveHandNow = false;
    uint64_t serial = ~0ull;
} g_frameHand[2];
// each pass (Link's body drawn): each of his hands' rigid move (by Link arm joint set: 0 his left, 1 his right), for his
// hands model and what he holds (frame_correct)
struct HandMove {
    bool valid = false;
    Vec3 from, to;
    Quat rot;
    uint64_t serial = ~0ull;
} g_handMove[2], g_foreMove[2];  // (g_foreMove: each forearm's, for the Power Bracelets on it)
// A picked-up weapon (the stick) held rigidly in the hand as it is drawn (frame_correct). It had been blended between
// steps on its own, as every model is: its joints, 60 units and more out along it, travelled straight between two
// steps' places while the hand travelled along another line, so it drifted against the hand between the steps and
// snapped back at each, most while Link moved or the view turned (reported in the headset: the stick jitters in the
// hand). Now each pass places it from the hand as drawn (blended, then moved to its controller):
// - g_drawnHand: each Link hand as drawn this pass (per arm joint set), recorded by his body's correction;
// - g_weaponGrip: the weapon's base in the frame of the hand holding it, at the step (link_draw_begin), and its root
//   joint in its base's frame (weapon_drawing).
struct DrawnHand { Quat rot; Vec3 pos; uint64_t serial = ~0ull; } g_drawnHand[2];
DrawnHand g_drawnFore[2];  // each forearm (its joint: the elbow, turned along the forearm) as drawn this pass
DrawnHand g_blendHand[2], g_blendFore[2];  // each hand and forearm as the game posed them, this pass's blend (frame_correct)
// One piece (docs/VR_HELD_ITEMS.md): the sword (blade and hilt) and the shield rigidly in the hand as it is drawn each
// pass: their root in the frame of the hand holding them (arm joint set), taken from the step's placement
// (link_draw_begin), so each pass places them from that hand (frame_correct_pose) as the picked-up stick is. Moved
// with the hand's move since the step instead, they drifted against it between steps and snapped back at each
// (reported with a video: shaky, the hand coming loose from the handles)
struct HandLock { uint32_t model = 0; int set = 0; Quat rot; Vec3 pos; bool valid = false; bool both = false; };
enum { kLockBlade, kLockHilt, kLockShield, kLockCount };
HandLock g_locks[kLockCount];
DrawnHand g_drawnHandPrev[2];  // each hand as drawn the pass before g_drawnHand's (its last move: lock_target)
struct LockPlaced { int fresh = 0, carried = 0, none = 0; } g_lockPlaced;  // passes (the input summary's log)
constexpr float kFrameHandCut = 200.0f;  // game units: a controller this far from its arm's blend is a cut, not a lag
int g_frameHandFar = 0;          // passes a hand was not re-aimed: its controller kFrameHandCut or more from its blend
float g_frameHandFarMax = 0;
// Link's hands closed in first person whatever the grips (apply_hands). Off since 2026-11-04 (asked for: "when Link has
// nothing in his hands his hands should be open"): an empty hand is open, a pressed grip closes it, a held item keeps
// its grip
constexpr bool kFistsClosed = false;
constexpr bool kShieldPlaceKept = false;  // the shield's place in the hand taken once and kept (off: it lost its level)
uint32_t matrices_of(uint32_t model, uint16_t& count, uint32_t* block);  // (below)
Joint read_joint(uint32_t mtx, int j);
// the model's root now in the frame of hand joint `hand` of `body` (its set: 0 his left arm, 1 his right)
void lock_to_hand(int slot, uint32_t model, uint32_t body, int hand) {
    HandLock& l = g_locks[slot];
    l.valid = false;
    uint16_t n = 0;
    const uint32_t mtx = model ? matrices_of(model, n, nullptr) : 0;
    if (!mtx || !body) return;
    const Joint root = read_joint(mtx, 0), h = read_joint(body, hand);
    if (!finite(root.pos) || !finite(h.pos)) return;
    l.model = model;
    l.set = hand == kArmJoints[1][2] ? 1 : 0;
    l.rot = normalize(conjugate(h.rot) * root.rot);
    l.pos = rotate(conjugate(h.rot), root.pos - h.pos);
    l.valid = true;
    l.both = false;
}
// the model's root held by both hands (the Deku Leaf's glide): from the midpoint of his two hands, turned with his left
// hand (the one the game attaches items to); each pass then places it from both hands as drawn (frame_correct_pose)
void lock_to_both_hands(int slot, uint32_t model, uint32_t body) {
    HandLock& l = g_locks[slot];
    l.valid = false;
    uint16_t n = 0;
    const uint32_t mtx = model ? matrices_of(model, n, nullptr) : 0;
    if (!mtx || !body) return;
    const Joint root = read_joint(mtx, 0), h0 = read_joint(body, kArmJoints[0][2]), h1 = read_joint(body, kArmJoints[1][2]);
    if (!finite(root.pos) || !finite(h0.pos) || !finite(h1.pos)) return;
    const Vec3 mid = (h0.pos + h1.pos) * 0.5f;
    l.model = model;
    l.set = 0;
    l.rot = normalize(conjugate(h0.rot) * root.rot);
    l.pos = rotate(conjugate(h0.rot), root.pos - mid);
    l.valid = true;
    l.both = true;
}
struct WeaponGrip {
    bool valid = false, rootValid = false;
    int set = 0;              // the arm (joint set) holding it
    Quat rot, rootRot;
    Vec3 pos, rootPos;
} g_weaponGrip;
struct WeaponPlaced { int fresh = 0, stale = 0, none = 0; } g_weaponPlaced;  // passes (the input summary's log)
// this pass's turn of Link's body by the stick since the step drawn (g_head.turn_total), for what he holds away from his
// hands
struct BodyTurn { bool valid = false; Vec3 pivot; Quat rot; uint64_t serial = ~0ull; } g_bodyTurn;
// each hand joint's straight-wrist direction in its own frame (per kArmJoints set): the forearm's direction (elbow to
// wrist) as the idle pose holds the hand, i.e. the hand in line with the forearm
Vec3 g_wristStraight[2] = {{0, 0, 1}, {0, 0, 1}};
// each forearm in its hand's frame in the clearest idle pose measured so far (the Power Bracelets' place on the hand), and
// how clear that was (the least of its mirror axes; 0: none yet)
Quat g_idleForeRot[2];
Vec3 g_idleForePos[2];
float g_idleForeClear = 0;
// each hand's "up" axis, in its own frame, when it is held level (per kArmJoints set; level_hand_up, from his idle pose):
// an empty hand's roll is set from it, so it follows the controller and not his body's turn or run cycle
Vec3 g_handLevelUp[2];
// each hand's fixed offset from its controller (per kArmJoints set; controller_to_hand, from his idle pose): an empty
// hand is held rigidly to its controller through it (ArmStyle::rigid)
Quat g_ctrlToHand[2];
bool g_ctrlToHandOk[2] = {};

// ---- held items (docs/VR_HELD_ITEMS.md)
// The side (0 left, 1 right) whose controller holds the sword: the one rule for the sword's buttons (openxr_session
// sync_input), swing detection, haptics, the swing's collision and the hand the held item is drawn in.
int dominant_side(const Config& c) { return c.leftHanded ? 0 : 1; }
uint16_t game_item(uint32_t link);  // (below: the held item as the game has it)
// the side holding and aiming an item (the off hand for the grappling hook and the hookshot: vr_sword.h off_hand_item)
int aim_side(const Config& c, uint16_t item) {
    const int fixed = fixed_item_side(item);  // the bow, hookshot and grappling hook: the same hands either way
    if (fixed >= 0) return fixed;
    return off_hand_item(item) ? 1 - dominant_side(c) : dominant_side(c);
}
// The bow's aim (tracking space): with the arrow on the bow, the arrow itself (asked for in the headset: the laser
// spawned with the arrow, from its middle, along it): the game's arrow actor, kept on Link's left hand
// (daArrow_c::setKeepMatrix), along its model's +Z (the way it flies: its shape_angle as the game sets it from its
// speed), from kArrowMiddle behind its position (the arrowhead: its flight collision runs back from there). Before, where
// the arrow's hand (the left, vr_sword.h fixed_item_side) points; `onArrow` says which
constexpr float kArrowMiddle = 30.0f;  // game units from the arrowhead to the arrow's middle (an estimate)
LaserView g_laserLast;  // what update_laser last set (hook_laser_drawn rebuilds the hookshot's each pass)
struct LaserAim { bool hit = false, valid = false; Vec3 sightGame; } g_laserAim;  // (update_laser: the game's sight)
bool g_bowOnBow = false;  // the arrow on the bow: the bow's button held for the player (vr_bow.h)
bool g_bowRaise = false;  // the bow in his hand out of the game's aim (after a hit or a roll): its button raises it again
// The arrow on the bow as drawn (frame_correct, each pass; game units): the game keeps it on Link's left hand, where it
// holds the bow, its arrowhead at the bow; in VR the bow is in the right hand and the left draws, so it stood out of the
// drawing hand at that hand's angle (reported with a video: not flush or parallel with the bow). Now it lies along the
// line from the drawing hand through the bow hand, its nock (the model's origin) at the drawing hand (the arrow slides
// through the bow as the hand draws back) and its head at least kHeadPastBow past the bow; the aim and the laser follow
// that line
struct BowLine { bool valid = false; Vec3 nock, dir, head; uint32_t arrow = 0; } g_bowLine;  // (arrow: the actor drawn along it)
std::mutex g_bowLineMutex;
uint32_t g_bowDropArrow = 0;  // (g_bowLineMutex) the arrow let go before drawn back: it falls (arrow_kept)
// the arrow falling out of the hand (arrow_fall_step): which, steps so far, its fall speed, the way it was facing
struct ArrowFall { uint32_t arrow = 0; int steps = 0; float vy = 0; Vec3 forward; } g_arrowFall;
constexpr int kArrowFallSteps = 45;           // a second and a half at most
constexpr float kArrowFallGravity = 2.5f;     // game units a step, each step
constexpr float kArrowFallMax = 40.0f;        // its fastest fall a step
constexpr float kArrowFallForward = 1.5f;     // game units a step along the bow
constexpr float kArrowLength = 2.0f * kArrowMiddle;  // game units, nock to head (an estimate)
// (2026-11-15) the arrow rests on the bow: its line runs through the bow's arrow rest, from the bow model in the game's
// files (Link.bfres "bow", gcmodel_tool extents with WWHD_SLICE / WWHD_POINTS): the string runs up the model's Y at X 0;
// the grip, Y -4.8 to 3.3, is X 4.7 to 6.9 and Z -1.0 to 0.5, flaring at Y 4.6 into a wedge that widens to a plate at
// the bottom of the upper limb: its corners (2.64, 6.18, -2.36 / 1.81), (8.53, 6.61, -4.09 / 3.48) and (15.61, 7.37,
// -0.27), the limb rising from it (AA_jnt, Y 7.29). The arrow's shaft is 0.82 units round ("arrow"). The rest: on top
// of the grip, the shaft's middle 0.82 above its top (Y 4.0), over the grip's middle (X 5.8), in the bow's middle plane
// (Z -0.27). Before: through the bow hand's joint, the bow model's own origin (setItemModel: the bow's base matrix is the
// hand's), on the string behind the grip ("placed behind the bow"). (Raised to Y 7.23 and 9.23 after "too low on the
// bow": it was the arrow's angle, not its height; back here, asked for)
// (2026-11-25, the owner's own place, found with F1 sliders and made the default: "make that the new default location
// for the arrow") 6 units down the bow from there, Y 4.82 -> -1.18, along it and beside the grip as before
constexpr float kBowRest[3] = {5.8f, -1.18f, -0.27f};
// the rest as drawn, in the bow hand's frame (each pass the bow is drawn: frame_correct_pose), for the arrow's line
struct BowRest { bool valid = false; Vec3 inHand, axisInHand, sideInHand; } g_bowRest;
// (2026-11-15) beside the grip, not through it ("it looks like its going through the bow"): at the rest's height the grip
// has flared to Z -1.40 .. 0.85 (its ring at Y 4.6), so the shaft's middle goes 0.82 past it, on the side facing the eyes
// (chosen once each time an arrow is put on: it does not change sides while aimed)
constexpr float kBowRestSideZ[2] = {-1.40f - 0.82f, 0.85f + 0.82f};
// (2026-11-15) the arrow square to the bow, asked for ("square to the bow", "so rotate it up"): along the bow's own
// forward, its model's +X (from the string, X 0, through the grip, X 4.7 to 6.9), through its rest; its nock where the
// drawing hand is along that line (the string drawn to it). Before: along the line from the drawing hand to the rest,
// its angle whatever the two hands made
constexpr float kHeadPastBow = 5.0f;                 // game units the head stays past the bow hand at least
constexpr uint32_t kArrowModel = 0x3B0;              // daArrow_c::mpModel
// The effect on a fire, ice or light arrow (ARROW_LIGHTEFF, its own actor: the flame's model, its sparks and its light).
// The game puts all of it at the matrix the arrow keeps of itself (+0x7CC), copied from its model's base at Link's game
// hand; VR moved only the arrow's drawn joints, so the effect stayed at the drawing hand, beside the arrow ("off to the
// left and not on the top of the arrow head", 2026-11-30). See arrow_glow_base, hooks_arrow.cpp, docs/VR_AIMING.md
constexpr uint32_t kArrowKeptMtx = 0x7CC, kArrowState = 0xB0;  // (kArrowState: 0 on the bow, 1 shot)
constexpr uint32_t kGlowModel = 0x3B4;                         // daArrow_Lighteff_c's model
struct ArrowGlow { uint32_t actor = 0, arrow = 0, model = 0; } g_arrowGlow;  // (the effect set this step, and whose)
// (2026-12-08, the owner: "final boss fight we can't deflect the light arrows with our shield") a light arrow coming at
// Link (Zelda's, shot at him in the final battle): an arrow with a light effect (arrow_glow_placed) that is not his own
// on the bow and nears him fast enough to be in flight, within kIncomingArrowRange. While one comes and the shield is
// raised, the raised shield holds the game's guard (ZR) as the grip does, and he crouches behind it.
// The guard is needed (2026-12-09, a tester's video and log; it was removed in 0a47caf0 on a wrong reading and every
// arrow then shocked him through the raised shield): an enemy's arrow asks in its execute (daArrow_c::_execute 02052E1C,
// his vtable +60) whether he guards, daPy_lk_c::checkPlayerGuard (the crouch 0xC / 0xD, the guard slide 0x6D, the locked-on
// shield pose), and not guarding it makes itself unguardable (its attack +0x6F 11: dCcD_GObjInf::ChkAtNoGuard), so
// dCcS::ChkShield refuses it whatever the tracked shield says, Link takes the shock (procElecDamage 0x6C) and the reflect
// never runs. Guarding, the tracked shield's check (shield_check) decides, and a reflected one goes at Ganondorf
// (reflect_*, hooks_arrow.cpp)
constexpr float kIncomingArrowRange = 1500.0f;  // game units from his chest
constexpr uint64_t kIncomingArrowHold = 4;      // steps the guard stays after the arrow was last seen coming
// (2026-12-09, the owner's play log: Link crouched and stood again and again while Zelda only aimed) the arrow on her
// bow has the light effect too and drifted nearer with her, 6 to 7 units a step (log lines 60646..60671: 1233, 1226,
// 1220 units). A shot one covers about 250 a step: the swept box of each light arrow the shield check met was 253 to
// 263 units along its path. Only an arrow nearing him at least this fast a step counts as coming
constexpr float kIncomingArrowSpeed = 60.0f;    // game units a step
struct IncomingArrow {
    uint32_t arrow = 0;
    uint64_t step = 0;
    float dist = 0;
    uint64_t closing = 0;
    uint32_t slowLogged = 0;  // (diagnostics) the arrow last logged as nearing too slowly to be shot
} g_incomingArrow;
// (2026-12-09, the owner: "he shouldnt get slower when crouching during this fight only") while the light arrow's guard
// crouches him on the final battle's stage (GTower), the stick moves him at his normal speed: the game gets no stick (a
// crouch with the stick is a crawl) and back_slide moves him by g_backSlide, as walking backwards does (his full run speed
// at a full push, walls checked). g_moveSlide: this read's stick as that slide, kept from the movement for the guard
// (2026-12-09, the owner's play log: Ganondorf (profile 0xF6) and Zelda's light arrows are on GTower, the tower's top;
// GanonK is the climb up to it. "GanonK" before: none of the final battle's rules ever applied)
constexpr const char* kFinalBattleStage = "GTower";
bool g_guardStep = false;
Vec3 g_moveSlide{};
struct ArrowRest { bool valid = false; Vec3 inHand; } g_arrowRest;  // the rest with the side the arrow was drawn on
struct ArrowShotMtx { uint32_t arrow = 0; float m[12]; } g_arrowShot;  // the shot step's, for its first step of flight
bool bow_aim(Vec3& from, Vec3& dir, bool* onArrow = nullptr) {
    if (onArrow) *onArrow = false;
    const xr::HandState& arrowHand = g_input.hand[0];
    if (!g_input.valid || !arrowHand.active) return false;
    const uint32_t l = g_link.link;
    const uint32_t arrow = g_bowOnBow && l && g_link.valid ? ld32(l + kKeptEquipActor) : 0;  // mActorKeepEquip: the arrow
    if (arrow) {
        BowLine line;
        {
            std::lock_guard<std::mutex> lock(g_bowLineMutex);
            line = g_bowLine;
        }
        const float x = s16_to_radians(int16_t(ld16(arrow + kShapeAngleY - 2))),  // shape_angle.x, .y
                    y = s16_to_radians(int16_t(ld16(arrow + kShapeAngleY)));
        // the arrow as drawn along the bow (g_bowLine, this arrow's), else as the game keeps it
        const bool drawn = line.valid && line.arrow == arrow;
        const Vec3 along = drawn ? line.dir : Vec3{std::sin(y) * std::cos(x), -std::sin(x), std::cos(y) * std::cos(x)};
        const Vec3 at = (drawn ? line.head : ld_vec(arrow + kPos)) - along * kArrowMiddle;
        const Vec3 p = to_xr_point(g_map, at), d = rotate(conjugate(game_rotation(g_map)), along);
        // (the line between the hands pointing back from the bow, the drawing hand past it: not the aim, which would
        // turn Link round to face behind you; the bow hand's own pointing instead, below. Reported with a video,
        // 2026-11-04: aiming and moving with the bow out, he turned away and the aim no longer followed)
        const xr::HandState& bowHand = g_input.hand[1];
        const bool backwards = drawn && bowHand.active && length(d) > 0.5f &&
                               dot(normalize(d), rotate(bowHand.aim.orientation, {0, 0, -1})) < 0.0f;
        if (backwards) {
            from = bowHand.aim.position;
            dir = rotate(bowHand.aim.orientation, {0, 0, -1});
            return finite(from) && finite(dir);
        }
        if (finite(p) && finite(d) && length(d) > 0.5f) {
            from = p;
            dir = normalize(d);
            if (onArrow) *onArrow = true;
            return true;
        }
    }
    from = arrowHand.aim.position;
    dir = rotate(arrowHand.aim.orientation, {0, 0, -1});
    return finite(from) && finite(dir);
}
// The game attaches what Link holds (mpEquipItemModel) to his left hand (joint 8: Link is left-handed). Measured at
// each execute, from the game's own state of the step:
struct Held {
    uint32_t model = 0;          // the model measured
    int gameHand = -1;           // the body joint it is attached to (8 or 12); -1: not in a hand (sheathed, stowed)
    // gliding on the Deku Leaf: its handle (the leaf's joint nearest the hand in the game's glide pose) in the leaf's own
    // frame, so the leaf is placed with its handle in the tracked hand (place_held's glide branch)
    Vec3 leafHandle;
    int leafHandleJoint = -1;
    float leafHandleGap = 0;     // (diagnostics) that joint's distance from the hand in the game's pose
    bool sword = false;          // a sword (a model the game's sword tip and root move with)
    Vec3 tipLocal, baseLocal;    // the game's sword tip and blade root in the model's root frame
    // the Skull Hammer (vr_sword.h): its head's centre, its shaft (towards the head) and its face's direction, in the
    // model's root frame, from its base matrix as the game places it (valid: measured)
    bool hammer = false, hammerKnown = false;
    Vec3 headLocal, shaftLocal, faceLocal;
    Vec3 lastRoot;               // the model's root at the last measurement (movement tells a live blade)
    bool haveLast = false;
    Vec3 wroteTip, wroteRoot;    // what the tracked swing last wrote to the game's sword tip and root
    // the game's attachments of this step (measured after Link's execute, before any draw moved them): the held item
    // in the game's hand's frame, the hilt in the blade's frame, the shield in its hand's frame. The draw places from
    // these every pass: Link is drawn several times a step, and after the first pass the models are where the last
    // pass put them (or where frame interpolation put them back), so placing relative to where they are flickered.
    Quat itemRot, hiltRot, shieldRot;
    int shieldAcross = 0;  // the shield's own axis that points across Link's body (its face)
    int shieldFlip = 1;    // the axis its mirrored frame is flipped on (mirror_flip_axis: neither its face nor its up)
    Vec3 itemPos, hiltPos, shieldPos;
    int itemAcross = 2;    // the held item's own axis that points across Link's body (its mirror's flip axis)
    Vec3 acrossVotes;      // per item axis, summed: how much it points across his body in the animation's pose
    bool hiltOnHand = false, shieldOnHand = false;
    // where the draw last put the hilt's and the shield's roots: found there at the next step, the game did not
    // attach them again, and the attachments measured before still hold
    Vec3 hiltPlaced{1e9f, 0, 0}, shieldPlaced{1e9f, 0, 0};
    // a picked-up weapon: its handle (the game's blade root) in each of Link's hands' frames (the game's hand measured,
    // the other mirrored), and where its draw last put its root joint, and the frame (its base's, tracked) it put it in
    Vec3 handleLocal[2];
    bool handleKnown = false;
    Vec3 rootPlaced{1e9f, 0, 0};
    Quat placedRot;
    Vec3 placedAt;
    // where place_weapon_base last put the weapon's base (link_executed): found there at the next step, the game did
    // not set it again, and the grip measured before still holds
    Vec3 baseWritten{1e9f, 0, 0};
} g_held;
// The shield model's own face and top (vr_ik.h shield_axes), learnt per shield model from the game's own pose of its
// hand: Link's right hand as the animation posed it (link_arms, before the arm IK), with the attachment measured. Not
// from where the shield is drawn: on Link's right hand in right-handed play that is the tracked sword hand, and
// choosing the axes from it each step flipped the shield upside down as the sword moved (reported in the headset).
struct ShieldLearn {
    uint32_t model = 0;
    Vec3 outward, up;  // per shield axis, summed: along the direction away from Link's body, along world up
    int votes = 0;
    ShieldAxes axes;
} g_shield;
Joint g_animShieldHand;  // Link's right hand as the animation posed it this step (link_arms)
bool g_animShieldHandFresh = false;
Joint g_animHand[2];     // Link's left and right hands as the animation posed them this step (link_arms)
bool g_animHandFresh = false;
// The bow's string following the drawing hand (docs/VR_AIMING.md, asked for in the headset): the bow model's joint the
// string bends at, found in the game's own drawn pose as the joint nearest his drawing hand (measure_held); each pass
// while the arrow is on the bow it is put at the drawing hand as drawn (frame_correct_pose), so the string comes back
// with the hand instead of the game's fixed full draw
// (two: the string's top and bottom halves, each its own joint as near the hand: 6 and 11 of the Hero's Bow's 12,
// measured; with only the top moved, the bottom half stayed straight, reported in the headset)
struct BowString { uint32_t model = 0; int joint = -1, joint2 = -1; } g_bowString;
constexpr float kBowStringPair = 3.0f;  // game units: a second joint this near the nearest's distance is the other half
constexpr float kBowStringFind = 40.0f;  // game units: the drawn pose's string joint this near his drawing hand

// The sword's grip: the sword's root frame in the frame of the hand holding it, per Link arm (joint set 0: his left,
// 1: his right). The game's hand (his left) is measured each step from the game's own attachment; the other hand's is
// that grip mirrored across Link's body with his rig's mirror convention (g_mirrorSign), so the gripping hand shape
// closes around the hilt the same way on either hand. The hand is the reference: the arm IK turns the sword hand so
// this grip holds while the blade follows the controller, and the draw and the swing's collision place the sword
// from the hand.
struct Grip {
    Quat rot;      // sword root frame in the hand's frame
    Vec3 pos;      // sword root in the hand's frame
    bool valid = false;
};
Grip g_grip[2];
// hand-local axes of Link's left hand mirrored across his body map onto his right hand's axes times these signs
// (his rig: measured from the animation pose of both hands, logged once); 0: not known yet
Vec3 g_mirrorSign;
bool g_mirrorKnown = false;
// a grip mirrored onto the other hand: hand-local vectors x -> diag(sign) x; the sword's axis that points across
// Link's body is flipped back (a sword is symmetric about its blade plane) so the result is a rotation again
Grip mirror_grip(const Grip& g, Vec3 sign, int flipAxis) {
    Grip out;
    mirror_held(g.rot, g.pos, sign, flipAxis, out.rot, out.pos);
    out.valid = true;
    return out;
}
int g_gripFlipAxis = 2;
// The mirrored sword grip's two candidates (the hand turned half round the blade from each other) and the one in use,
// per hand set (asked for, 2026-11-12, with a video: "when the shield is dropped down the hand holding the sword gets
// flipped upside down"). Mirroring the game's grip onto the other hand flips one of the sword's two axes square to the
// blade; across_axis chose it each step from the game's animated pose, and as the animation turned the sword a
// quarter round about its blade (the guard's pose with the shield raised, the idle one with it lowered) the other
// axis won and the hand turned half round the blade. Now both are made from the game's grip, and the one kept is the
// one that turns the hand nearest to how its controller is held (the hand's own controller-to-hand turn, g_ctrlToHand),
// changed only for one nearer by more than kGripSwitch (sword_grip_choice)
Grip g_gripCand[2][2];
int g_gripChoice[2] = {-1, -1};
uint32_t matrices_of(uint32_t model, uint16_t& count, uint32_t* block = nullptr) {
    const uint32_t b = model ? ld32(model + kMtxBlock) : 0;
    const uint32_t m = b ? ld32(b + kMtxBlockMatrices) : 0;
    count = b ? ld16(b + 0x2C) : 0;
    if (block) *block = b;
    return count && count <= 64 ? m : 0;
}
Joint read_joint(uint32_t mtx, int j) {
    float m[12];
    for (int i = 0; i < 12; ++i) m[i] = float(ldf32(mtx + j * 48 + i * 4));
    return joint_from_matrix(m);
}
bool same(Vec3 a, Vec3 b) { return length(a - b) < 1e-4f; }
// the bow's place in the hand from the game's aiming pose (measure_held; docs/VR_AIMING.md, "The bow's turn in the hand")
struct BowHold { bool valid = false; Quat rot; Vec3 pos; } g_bowHold;
constexpr int kBowSettle = 5;
void measure_held(uint32_t link) {
    uint16_t n = 0, bn = 0;
    const uint32_t model = held_model(link);
    const uint32_t mtx = model ? matrices_of(model, n) : 0;
    const uint32_t body = matrices_of(ld32(link + kBodyModel), bn);
    if (model != g_held.model) {
        const Vec3 wroteTip = g_held.wroteTip, wroteRoot = g_held.wroteRoot;
        g_stickHeldSteps = 0;
        g_held = {};
        g_held.model = model;
        g_held.wroteTip = wroteTip;
        g_held.wroteRoot = wroteRoot;
    }
    const int lastHand = g_held.gameHand;
    const bool hadHilt = g_held.hiltOnHand, hadShield = g_held.shieldOnHand;
    g_held.gameHand = -1;
    g_held.hiltOnHand = g_held.shieldOnHand = false;
    // the held item at each change (the stick and other picked-up weapons: which of the three outcomes; WWHD_VR_TRACE_HELD
    // for every step)
    {
        static uint32_t loggedModel = ~0u;
        static uint16_t loggedItem = 0xFFFF;
        const uint16_t item = ld16(link + 0x69B0);
        if (model != loggedModel || item != loggedItem) {
            loggedModel = model;
            loggedItem = item;
            const uint32_t actor = item == kItemEnemyWeapon ? ld32(link + kKeptEquipActor) : 0;
            LOG("[vr] held: item 0x%X (%s), model %08X%s", item, melee_item(item) ? "a tracked weapon" : "not a weapon",
                model, item == kItemEnemyWeapon ? (actor ? " (a picked-up weapon's actor)" : " (no weapon actor)") : "");
        }
    }
    if (!body || bn <= 12) return;
    // the shield on its hand (Link's right), in that hand's frame
    {
        uint16_t sn = 0;
        const uint32_t sm = matrices_of(ld32(link + kShieldModel), sn);
        if (sm && sn <= 32) {
            const Joint sr = read_joint(sm, 0), h = read_joint(body, kArmJoints[1][2]);
            if (hadShield && same(sr.pos, g_held.shieldPlaced)) {
                g_held.shieldOnHand = true;  // as the draw left it: the attachment measured before
            } else if (finite(sr.pos) && length(sr.pos - h.pos) < 3.0f) {
                g_held.shieldOnHand = true;
                g_held.shieldRot = normalize(conjugate(h.rot) * sr.rot);
                g_held.shieldPos = rotate(conjugate(h.rot), sr.pos - h.pos);
                g_held.shieldAcross = across_axis(sr.rot, heading_right(s16_to_radians(int16_t(ld16(link + kHeading)))));
                g_held.shieldFlip = mirror_flip_axis(g_held.shieldAcross, up_axis(sr.rot, g_held.shieldAcross));
            }
            // its own axes, from the game's pose of its hand (summed, so a moment of an animation does not decide)
            const uint32_t shieldModel = ld32(link + kShieldModel);
            if (g_shield.model != shieldModel) g_shield = ShieldLearn{shieldModel};
            if (g_held.shieldOnHand && g_animShieldHandFresh && finite(g_animShieldHand.pos)) {
                const Quat animShield = normalize(g_animShieldHand.rot * g_held.shieldRot);
                Vec3 out = g_animShieldHand.pos - ld_vec(link + kPos);
                out.y = 0;
                out = length(out) > 1.0f ? normalize(out) : heading_right(s16_to_radians(int16_t(ld16(link + kHeading))));
                const Vec3 ax = rotate(animShield, {1, 0, 0}), ay = rotate(animShield, {0, 1, 0}),
                           az = rotate(animShield, {0, 0, 1});
                g_shield.outward = g_shield.outward + Vec3{dot(ax, out), dot(ay, out), dot(az, out)};
                g_shield.up = g_shield.up + Vec3{ax.y, ay.y, az.y};
                const ShieldAxes was = g_shield.axes;
                g_shield.axes = shield_axes(g_shield.outward, g_shield.up);
                if (++g_shield.votes == 30 || (g_shield.votes > 30 && (was.face != g_shield.axes.face ||
                                                                       was.top != g_shield.axes.top ||
                                                                       was.faceSign != g_shield.axes.faceSign ||
                                                                       was.topSign != g_shield.axes.topSign)))
                    LOG("[vr] shield: its face is its axis %c%d, its top %c%d (from %d steps of the game's pose)",
                        g_shield.axes.faceSign < 0 ? '-' : '+', g_shield.axes.face, g_shield.axes.topSign < 0 ? '-' : '+',
                        g_shield.axes.top, g_shield.votes);
            }
        }
    }
    g_animShieldHandFresh = false;
    const bool animHandFresh = g_animHandFresh;
    g_animHandFresh = false;
    if (!mtx || n > 32) return;
    // a picked-up weapon from its base matrix (J3DModel +0xC8), which his setItemModel set from his hand in this execute.
    // Its joint matrices are the weapon actor's own, calculated in its execute after his: here they still held where the
    // tracked draw put them last pass, and measuring the grip from them fed that placement back into the next one
    // (the stick wandered round the view, reported in the headset)
    const bool enemyWeapon = ld16(link + 0x69B0) == kItemEnemyWeapon;
    // A picked-up weapon (the stick) is rigid: its geometry in its own frame (its handle in the hand, its tip and base,
    // the axis a mirrored grip flips) is measured while it settles in the hand and then kept until another is held.
    // Measured again at every step it took on the game's walking and holding animation, and where the measured blade
    // crossed an axis the frame built from it turned half round: the stick drifted, and flipped round in the hand,
    // its base 40 units away, for a step or a few (reported in the headset: it was displaced now and then)
    g_stickHeldSteps = enemyWeapon ? g_stickHeldSteps + 1 : 0;
    const bool stickKept = enemyWeapon && g_stickHeldSteps > kStickSettleSteps && g_held.handleKnown;
    Joint root = read_joint(mtx, 0);
    // a picked-up weapon by its base matrix: the grip is the base's in the game's hand, and its draw moves its joints
    // from the base's frame to the tracked one (weapon_drawing)
    if (enemyWeapon) root = read_joint(model + kModelBaseMtx, 0);
    if (enemyWeapon && lastHand >= 0 && same(root.pos, g_held.baseWritten)) {
        g_held.gameHand = lastHand;  // the base as place_weapon_base left it: what was measured before holds
        return;
    }
    // the hand it is attached to (a little slack for the hand it was on: a moment of an animation does not drop it)
    for (const auto& arm : kArmJoints) {
        const float dist = finite(root.pos) ? length(root.pos - read_joint(body, arm[2]).pos) : 1e9f;
        if (dist < 3.0f || (arm[2] == lastHand && dist < 6.0f)) g_held.gameHand = arm[2];
    }
    // a weapon picked up from an enemy: the game places it from his left hand (setItemModel, CL_JNT_CL_LHANDA_e 8),
    // its root far out along the weapon, so it is that hand's whenever its model is placed
    if (ld16(link + 0x69B0) == kItemEnemyWeapon && finite(root.pos)) g_held.gameHand = kArmJoints[0][2];
    // gliding on the Deku Leaf (daPyProc_FAN_GLIDE_e 0x93): the game's pose holds it in both hands, its base more than
    // 3 units from either, so it counted as in no hand (as a sword on his back): not placed at the tracked hand and
    // hidden in first person (hides_from_view). It is the nearest hand's then, placed from it as measured now (the
    // leaf up over the hand: the hand keeps the glide pose's turn, link_arms). Reported in the headset: the hands
    // were right but the glider was invisible floating down
    const bool leafGlide = deku_leaf_item(ld16(link + 0x69B0)) && ld32(link + kCurProc) == 0x93 && finite(root.pos);
    // (held by both hands: always measured on his left hand, the one the game attaches items to; the nearer hand of
    // the two switched as the hands moved, and the leaf jumped between them: reported in the headset)
    if (leafGlide) g_held.gameHand = kArmJoints[0][2];
    // its handle: the leaf's joint nearest that hand in the game's pose (reported in the headset: the leaf was seen
    // but not in his hands, its centre half a metre above them), kept in the leaf's own frame
    g_held.leafHandleJoint = -1;
    if (leafGlide && g_held.gameHand >= 0) {
        // (where both hands hold it in the game's pose: their midpoint)
        const Vec3 h = (read_joint(body, kArmJoints[0][2]).pos + read_joint(body, kArmJoints[1][2]).pos) * 0.5f;
        float best = 1e9f;
        for (int j = 0; j < int(n); ++j) {
            const Joint lj = read_joint(mtx, j);
            const float dist = length(lj.pos - h);
            if (finite(lj.pos) && dist < best) {
                best = dist;
                g_held.leafHandleJoint = j;
                g_held.leafHandle = rotate(conjugate(root.rot), lj.pos - root.pos);
            }
        }
        g_held.leafHandleGap = best;
    }
    if (g_held.gameHand < 0) return;
    // the bow's string joint, once, from the game's drawn pose (the arrow on: the game draws it to his other hand)
    // (the drawn pose's hands as link_arms last took them: measured before this step's, so never fresh here, and the
    // search never ran in the headset; a step old they are a unit or two off, near enough for the nearest joint)
    const bool animHands = finite(g_animHand[0].pos) && finite(g_animHand[1].pos);
    if (bow_in_hand(game_item(link)) && g_bowOnBow && g_bowString.model != model && (!animHands || !mtx)) {
        static uint32_t why = 0;  // (diagnostics: why it was not looked for)
        if (why != model) {
            why = model;
            LOG("[vr] bow: its string not looked for yet (the drawn pose's hands %s, its joints %s)",
                animHands ? "taken" : "not taken yet", mtx ? "read" : "not read");
        }
    }
    if (bow_in_hand(game_item(link)) && g_bowOnBow && animHands && mtx && g_bowString.model != model) {
        const Joint drawing = g_animHand[g_held.gameHand == kArmJoints[1][2] ? 0 : 1];
        int best = -1;
        float bestD = kBowStringFind;
        for (int j = 1; j < int(n); ++j) {
            const float dj = length(read_joint(mtx, j).pos - drawing.pos);
            if (finite(drawing.pos) && dj < bestD) bestD = dj, best = j;
        }
        // (diagnostics, once per bow model) its joints against both hands of the drawn pose: which is the string
        static uint32_t listed = 0;
        if (listed != model) {
            listed = model;
            std::string list;
            for (int j = 0; j < int(n); ++j) {
                char b[64];
                snprintf(b, sizeof b, " %d:%.0f/%.0f", j, double(length(read_joint(mtx, j).pos - g_animHand[0].pos)),
                         double(length(read_joint(mtx, j).pos - g_animHand[1].pos)));
                list += b;
            }
            LOG("[vr] bow: %u joints, units from his left/right hand in the drawn pose:%s", unsigned(n), list.c_str());
        }
        // the string by its shape first: its two halves' joints at one place (vr_bow.h bow_string_pair); the nearest
        // joint to the hand only for a model without such a pair (in the boat's pose that was a limb: the bow warped)
        int pairA = -1, pairB = -1;
        {
            Vec3 pos[32];
            const int count = std::min(int(n), 32);
            for (int j = 0; j < count; ++j) pos[j] = read_joint(mtx, j).pos;
            bow_string_pair(pos, count, drawing.pos, pairA, pairB);
        }
        if (pairA > 0) {
            g_bowString = {model, pairA, pairB};
            LOG("[vr] bow: its string is joint %d and %d of %u (its two halves at one place; %.1f units from the drawing "
                "hand in the game's drawn pose)", pairA, pairB, unsigned(n),
                double(length(read_joint(mtx, pairA).pos - drawing.pos)));
        } else if (best > 0) {
            int second = -1;
            float secondD = bestD + kBowStringPair;
            for (int j = 1; j < int(n); ++j) {
                const float dj = length(read_joint(mtx, j).pos - drawing.pos);
                if (j != best && dj <= secondD) secondD = dj, second = j;
            }
            g_bowString = {model, best, second};
            LOG("[vr] bow: its string is joint %d and %d of %u (%.1f and %.1f units from the drawing hand in the game's "
                "drawn pose; no two joints at one place)", best, second, unsigned(n), double(bestD),
                double(second > 0 ? secondD : 0.0f));
        }
    }
    {
        const Joint h = read_joint(body, g_held.gameHand);
        g_held.itemRot = normalize(conjugate(h.rot) * root.rot);
        g_held.itemPos = rotate(conjugate(h.rot), root.pos - h.pos);
        // the bow (docs/VR_AIMING.md, "The bow's turn in the hand"): the game holds it upright while aiming (0x94) and
        // flat or sideways in its other actions (walking with it, standing): with the hand on the controller, the bow
        // turned in the hand as the actions changed (reported with a video, 2026-11-04). Its place in the hand is taken
        // from the aiming pose, once that has settled (kBowSettle steps), and kept for every action
        {
            static uint16_t lockItem = 0;
            static int aimSteps = 0;
            const uint16_t item = game_item(link);
            if (!bow_in_hand(item)) {
                g_bowHold.valid = false;
                aimSteps = 0;
            } else {
                if (item != lockItem) g_bowHold.valid = false, lockItem = item;
                aimSteps = bow_aim_proc(ld32(link + kCurProc)) ? aimSteps + 1 : 0;  // (the land's 0x94, the boat's 0x8D)
                // (2026-11-14) taken once per hold, as documented: it was taken again every aiming step, so anything the
                // step's pose carried (the animation's roll of the hand while moving left or right) turned the bow in the
                // hand. Kept until the bow is put away or another is taken out
                if (aimSteps >= kBowSettle && finite(g_held.itemPos) && !g_bowHold.valid) {
                    LOG("[vr] bow: its place in the hand taken from the aiming pose (kept while it is held)");
                    g_bowHold = {true, g_held.itemRot, g_held.itemPos};
                }
                if (g_bowHold.valid) {
                    g_held.itemRot = g_bowHold.rot;
                    g_held.itemPos = g_bowHold.pos;
                }
            }
        }
        // its axis across his body, by which it is mirrored onto his other hand: from the animation's pose of its hand
        // (before the arm IK), summed over the steps it is held. From where it is now, the axis was chosen again each
        // step, and with the hand on its controller a turn of that hand changed it: the Wind Waker flipped round in the
        // other hand as the left hand reached out to the left (reported in the headset)
        {
            const int set = g_held.gameHand == kArmJoints[1][2] ? 1 : 0;
            const Vec3 right = heading_right(s16_to_radians(int16_t(ld16(link + kHeading))));
            const Quat posed = animHandFresh && finite(g_animHand[set].pos) ? normalize(g_animHand[set].rot * g_held.itemRot)
                                                                               : root.rot;
            if (length(g_held.acrossVotes) == 0 || animHandFresh) {
                const Vec3 ax = rotate(posed, {1, 0, 0}), ay = rotate(posed, {0, 1, 0}), az = rotate(posed, {0, 0, 1});
                g_held.acrossVotes = g_held.acrossVotes +
                                     Vec3{std::fabs(dot(ax, right)), std::fabs(dot(ay, right)), std::fabs(dot(az, right))};
            }
            const Vec3& v = g_held.acrossVotes;
            g_held.itemAcross = v.x >= v.y && v.x >= v.z ? 0 : v.y >= v.z ? 1 : 2;
        }
        uint16_t hn = 0;
        const uint32_t hilt = ld32(link + kHiltModel);
        const uint32_t hm = hilt && hilt != model ? matrices_of(hilt, hn) : 0;
        if (hm && hn <= 32) {
            const Joint hr = read_joint(hm, 0);
            if (hadHilt && same(hr.pos, g_held.hiltPlaced)) {
                g_held.hiltOnHand = true;  // as the draw left it: the attachment measured before
            } else if (finite(hr.pos) && length(hr.pos - h.pos) < 6.0f) {
                g_held.hiltOnHand = true;
                g_held.hiltRot = normalize(conjugate(root.rot) * hr.rot);
                g_held.hiltPos = rotate(conjugate(root.rot), hr.pos - root.pos);
            }
        }
    }
    // the sword by the game's own item number (mEquipItem +0x69B0: 0x103, the sword), from its first step in the hand:
    // recognising it by its movement first took a step or two, and the sword showed in the game's hand before it
    // moved to the player's (reported in the headset). A stick or other weapon picked up from an enemy (0x101) is held,
    // tracked and swung the same way (vr_sword.h melee_item); it was left in the game's hand and could not be swung
    g_held.sword = melee_item(ld16(link + 0x69B0));
    g_held.hammer = ld16(link + 0x69B0) == kItemSkullHammer;
    // the game's grip (the sword's frame in the frame of the hand it holds it with), from its first step in the hand
    // (it needs no blade), and the other hand's mirrored from it (with the last blade axis known; vr_game.cpp
    // mirror_grip)
    if (g_held.sword) {
        const int set = g_held.gameHand == kArmJoints[1][2] ? 1 : 0;
        const Joint h = read_joint(body, g_held.gameHand);
        g_grip[set] = {normalize(conjugate(h.rot) * root.rot), rotate(conjugate(h.rot), root.pos - h.pos), true};
        g_grip[1 - set] = g_mirrorKnown ? mirror_grip(g_grip[set], g_mirrorSign, g_gripFlipAxis) : Grip{};
        // (the two candidates: the axes square to the blade, the blade's own axis being the largest of its direction in
        // the sword's frame; kept as chosen, else the step's choice)
        g_gripCand[1 - set][0] = g_gripCand[1 - set][1] = Grip{};
        g_gripCand[set][0] = g_gripCand[set][1] = Grip{};
        const Vec3 blade = g_held.tipLocal - g_held.baseLocal;
        if (g_mirrorKnown && finite(blade) && length(blade) > 1.0f) {
            const Vec3 b{std::fabs(blade.x), std::fabs(blade.y), std::fabs(blade.z)};
            const int bladeAxis = b.x >= b.y && b.x >= b.z ? 0 : b.y >= b.z ? 1 : 2;
            const int a0 = (bladeAxis + 1) % 3, a1 = (bladeAxis + 2) % 3;
            g_gripCand[1 - set][0] = mirror_grip(g_grip[set], g_mirrorSign, std::min(a0, a1));
            g_gripCand[1 - set][1] = mirror_grip(g_grip[set], g_mirrorSign, std::max(a0, a1));
            if (g_gripChoice[1 - set] >= 0) g_grip[1 - set] = g_gripCand[1 - set][g_gripChoice[1 - set]];
        }
        // a picked-up weapon by its handle: its root is far out along it (about 62 units), where a mirrored grip's
        // small errors grew into the weapon floating beside the hand (seen in the headset); its handle is at the hand
        if (enemyWeapon && g_held.haveLast && g_mirrorKnown && !stickKept) {
            const Vec3 handle = root.pos + rotate(root.rot, g_held.baseLocal);
            g_held.handleLocal[set] = rotate(conjugate(h.rot), handle - h.pos);
            Quat unused;
            mirror_held(Quat{}, g_held.handleLocal[set], g_mirrorSign, g_gripFlipAxis, unused, g_held.handleLocal[1 - set]);
            g_held.handleKnown = finite(g_held.handleLocal[0]) && finite(g_held.handleLocal[1]) &&
                                 length(g_held.handleLocal[set]) < 30.0f;
        }
    }
    // the game's blade of this step (not the tracked one this code wrote at the last step)
    const Vec3 tip = ld_vec(link + kSwordTop), base = ld_vec(link + kSwordRoot);
    if (same(tip, g_held.wroteTip) && same(base, g_held.wroteRoot)) return;
    const float len = length(tip - base);
    // (a picked-up weapon's root is not at its handle: the game places it from his hand at an offset along it)
    const float rootSlack = ld16(link + 0x69B0) == kItemEnemyWeapon ? 250.0f : 40.0f;
    if (!finite(tip) || !finite(base) || !(len > 20.0f && len < 250.0f) || length(base - root.pos) > rootSlack) return;
    const Vec3 tipLocal = rotate(conjugate(root.rot), tip - root.pos), baseLocal = rotate(conjugate(root.rot), base - root.pos);
    // the blade's axis in the model's frame: which axis a mirrored grip flips back (below)
    if (g_held.sword && !stickKept) {
        g_gripFlipAxis = across_axis(root.rot, heading_right(g_link.heading), normalize(tipLocal - baseLocal));
    }
    if (!stickKept) {
        g_held.tipLocal = tipLocal;
        g_held.baseLocal = baseLocal;
    }
    g_held.lastRoot = root.pos;
    g_held.haveLast = true;
    // the hammer: its head's centre from the base matrix the game took the face and root from this step (the face and
    // root are the game's, measured above); its shaft runs from the root to the head, its face from the head's centre
    if (g_held.hammer) {
        float m[12];
        for (int i = 0; i < 12; ++i) m[i] = float(ldf32(model + kModelBaseMtx + i * 4));
        const Vec3 head{m[0] * kHammerHeadAlong + m[3], m[4] * kHammerHeadAlong + m[7], m[8] * kHammerHeadAlong + m[11]};
        const Vec3 headLocal = rotate(conjugate(root.rot), head - root.pos);
        const Vec3 shaft = headLocal - baseLocal, face = tipLocal - headLocal;
        if (finite(headLocal) && length(shaft) > 20.0f && length(face) > 10.0f &&
            std::fabs(dot(normalize(shaft), normalize(face))) < 0.2f) {
            const bool first = !g_held.hammerKnown;
            g_held.headLocal = headLocal;
            g_held.shaftLocal = normalize(shaft);
            g_held.faceLocal = normalize(face - g_held.shaftLocal * dot(face, g_held.shaftLocal));
            g_held.hammerKnown = true;
            if (first)
                LOG("[vr] hammer: face %.0f %.0f %.0f, head %.0f %.0f %.0f, root %.0f %.0f %.0f (its frame); shaft %.0f "
                    "long, the face %.0f from it",
                    double(tipLocal.x), double(tipLocal.y), double(tipLocal.z), double(headLocal.x), double(headLocal.y),
                    double(headLocal.z), double(baseLocal.x), double(baseLocal.y), double(baseLocal.z),
                    double(length(shaft)), double(length(face)));
        }
    }
}
// The sword's root orientation for a controller: its blade (tip from blade root, in the model's frame) along the
// controller's blade, the controller's up as the twist. The draw and the swing's collision use the same.
// The sword's base pose for a controller: where it points (OpenXR's aim pose: a thrust points it forward) at the
// grip's position. vr.gripPitchDegrees tilts the blade up from there (blade_from_grip)
Pose sword_base(const xr::HandState& h) { return {h.aim.orientation, h.grip.position}; }
// the sword's rotation as the arms were posed this step (link_arms): the drawn sword and its collision use it, so
// they follow the controller even where the hand is turned straight with the forearm (vr.swordWristStraight)
Quat g_swordRot;
bool g_swordRotValid = false;

Quat held_sword_rotation(const Pose& grip, const Config& c) {
    const Blade xrBlade = blade_from_grip(grip, c);
    const Vec3 bladeGame = normalize(to_game_dir(g_map, xrBlade.tip - xrBlade.root));
    const Vec3 upGame = to_game_dir(g_map, rotate(grip.orientation, {0, 1, 0}));
    Vec3 bladeLocal = normalize(g_held.tipLocal - g_held.baseLocal);
    Vec3 perpLocal = cross(bladeLocal, std::fabs(bladeLocal.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0});
    perpLocal = normalize(cross(perpLocal, bladeLocal));
    Vec3 perpGame = normalize(upGame - bladeGame * dot(upGame, bladeGame));
    if (g_held.hammer && g_held.hammerKnown) {
        // the hammer: its shaft along the controller (as a blade), its face away from the controller's top, so a
        // downward swing of the wrist leads with the face; turned about the shaft by vr.hammerRollDegrees
        bladeLocal = g_held.shaftLocal;
        perpLocal = g_held.faceLocal * -1.0f;
        perpGame = rotate(axis_angle(bladeGame, c.hammerRollDegrees * kPi / 180.0f), perpGame);
    }
    const Quat local = from_basis(bladeLocal, perpLocal, cross(bladeLocal, perpLocal));
    const Quat target = from_basis(bladeGame, perpGame, cross(bladeGame, perpGame));
    return normalize(target * conjugate(local));
}

bool running() { return vr::active(); }
// a facing that changes this much in one step with Link's feet still is the game turning him at once (link_executed:
// his eye point is held and glides, as for a body turn)
constexpr float kFacingJump = 20.0f * 3.14159265f / 180.0f;
// ---- the VR menu (docs/VR_MENU.md): the left stick's click opens the settings on the headset's panel, the game paused
std::atomic<bool> g_menuOpen{false};
std::atomic<bool> g_menuRequest{false};  // the click asked for it (filter_pad); opened at the next pass's start
bool g_menuClickHeld = false;  // (the click is held: one toggle per press)
// (a half-second hold to open it, 2026-10-31, was taken back the same day: in the headset a click no longer opened the
// menu at all, as far as the player could tell. One click opens it, one closes it, as before)
float g_gripMax[2] = {};  // the grips' highest values (input summary)
GripLatch g_gripLatch[2];  // each physical controller's grip closing its Link hand (docs/VR_CONTROLS.md)
// the handheld GamePad (vr_handheld.h, docs/VR_HANDHELD_GAMEPAD.md): its holster and touch screen, run each pad read
// (update_handheld). The hand holding it gives the device its grip and trigger: the rest of VR sees them released
// (sync_input_locked). Its own view of each grip and trigger, before that (physical hands)
handheld::Holster g_hh;
handheld::Touch g_hhTouch;
handheld::PoseSmoother g_hhSmooth;
GripLatch g_hhGrip[2];
bool g_hhTrigger[2] = {}, g_hhTriggerWas[2] = {};
// each controller's own grip pose this read, before the holding hand's is turned onto the device (sync_input_locked):
// the device is placed from the real controller. Once out, the device is held rigidly at the turn it came out at
// (g_hhAttach, vr_handheld.h attached_pose): only the hand moves or turns it, never the head
Pose g_hhRealGrip[2];
// each hand in the GamePad's own grab zones now (the body both sides, the seated lap: handheld::in_grab_zone, as the
// holster judges it; update_handheld). The Cyclos Hands' ray and slap leave such a hand out (god_hands_boat)
std::atomic<bool> g_hhInZone[2] = {false, false};
// the tablet first (the owner, 2026-12-02: "if i have empty hands and i reach for the tablet and use R i should get the
// tablet if im in the tablet reach area not the weapon set to R", "and if the tablet is already out too R does nothing";
// their log: each grip pressed for the tablet also went to the game as R, the grip's binding, and brought out the item
// on R): a grip pressed with the hand empty in the grab zone, or pressed while the tablet is out, is the tablet's and not
// its binding until let go (update_handheld sets it, filter_pad_controllers takes the grip's bit off); and while the
// tablet is out the game gets no R at all. With an item already in hand the grip stays its binding, as before
bool g_hhGripClaim[2] = {false, false};
bool g_hhOut = false;
Quat g_hhAttach;
bool g_hhAttached = false;
// God Hands in third person (on foot and on the boat): off from 2026-11-22 for the crash after a grab there; its cause
// found and fixed 2026-11-23 (the boat's turn read with no boat, guest 0x32A, now only with a boat); on again (the owner,
// 2026-11-23: "god hands don't turn on on 3rd person view L + R grip should toggle them on but it doesnt"); off again
// in every third-person view (the owner, 2026-11-23: "now turn off god hands in all 3rd person views again"), after a
// clean headset run there (3 grabs and throws on foot, no crash). The boat's Free Roam Camera keeps them
constexpr bool kGhThirdPerson = false;
constexpr float kLinkSpaceEase = 0.25f;  // (s) the device easing between Link's hand space and the controllers'
constexpr float kDrawnHandAge = 0.1f;    // (s) Link's drawn hand taken for the touch and its shape up to this old
// (diagnostics, the touch audit 2026-11-22: the logs had each touch's down and its reason for letting go, nothing of a
// miss) each touch when it is let go: where it went down and came up, how long, how far the finger went past the
// press depth, how far it slid, how fast it came in; a finger that hovered close over the screen and never touched (a
// near miss); one that reached the screen from its side or from behind (not taken); a summary every 10 s
void touch_log(const handheld::TouchEvent& te, const handheld::TouchInput& ti, const handheld::HandheldConfig& hc, float dt, float k) {
    struct Touch {
        bool on = false;
        float t = 0, minZ = 1, path = 0, lastU = 0, lastV = 0, downU = 0, downV = 0, inSpeed = 0;
    };
    struct Hover {
        bool on = false;
        float t = 0, minZ = 1, u = 0, v = 0;
    };
    static Touch tl;
    static Hover hv;
    static float lastZ = 1;
    static bool lastOver = false, sideWas = false;
    static int touches = 0, misses = 0, sides = 0;
    static double heldSum = 0;
    static auto since = std::chrono::steady_clock::now();
    const float press = (hc.touchContact + hc.fingerRadius) * hc.touchSensitivity;
    const float z = te.distance;
    if (!ti.active || !ti.tracked) {
        tl = {}, hv = {};
        lastZ = 1, lastOver = false, sideWas = false;
        return;
    }
    if (te.down) {
        tl = {};
        tl.on = true;
        tl.minZ = z;
        tl.downU = tl.lastU = te.u, tl.downV = tl.lastV = te.v;
        tl.inSpeed = dt > 0 ? (lastZ - z) / dt : 0;
        hv = {};
    } else if (tl.on) {
        tl.t += std::max(0.0f, dt);
        tl.minZ = std::min(tl.minZ, z);
        tl.path += std::hypot((te.u - tl.lastU) * float(handheld::kScreenPixelsX), (te.v - tl.lastV) * float(handheld::kScreenPixelsY));
        tl.lastU = te.u, tl.lastV = te.v;
    }
    if (te.up && tl.on) {
        ++touches;
        heldSum += tl.t;
        LOG("[vr touch] touch: down at %.0f, %.0f, up at %.0f, %.0f, %.0f ms, %.1f mm past the press depth at most, slid %.0f "
            "px, came in at %.0f mm/s (%s)%s", double(tl.downU * handheld::kScreenPixelsX), double(tl.downV * handheld::kScreenPixelsY),
            double(te.u * handheld::kScreenPixelsX), double(te.v * handheld::kScreenPixelsY), double(tl.t) * 1000.0,
            double(std::max(0.0f, press - tl.minZ)) * 1000.0, double(tl.path), double(tl.inSpeed) * 1000.0, te.why,
            k != 1.0f ? " (Link's hand space)" : "");
        tl = {};
    }
    // a hover with no touch: the finger near over the screen, gone again without going down
    const bool hovering = !te.touching && te.over && z > 0 && z < handheld::Touch::kHover;
    if (hovering) {
        if (!hv.on) hv = {}, hv.on = true;
        hv.t += std::max(0.0f, dt);
        if (z < hv.minZ) hv.minZ = z, hv.u = te.rawU, hv.v = te.rawV;
    } else if (hv.on) {
        if (!te.down && !te.touching && hv.t > 0.15f && hv.minZ < 0.025f) {
            ++misses;
            LOG("[vr touch] near miss: the fingertip came within %.1f mm of the screen over %.0f, %.0f (it touches at %.1f mm) "
                "for %.0f ms and did not touch", double(hv.minZ) * 1000.0, double(hv.u * handheld::kScreenPixelsX),
                double(hv.v * handheld::kScreenPixelsY), double(press) * 1000.0, double(hv.t) * 1000.0);
        }
        hv = {};
    }
    // reached the press depth over the screen without a touch: deeper than a new touch begins (Touch::kNewThrough)
    const bool side = te.over && !te.touching && !te.down && z <= press && z >= -handheld::Touch::kThrough;
    if (side && !sideWas) {
        ++sides;
        if (sides <= 20)
            LOG("[vr touch] not taken: the fingertip reached the screen over %.0f, %.0f %.1f mm into it, deeper than a touch "
                "begins (%.0f mm)", double(te.rawU * handheld::kScreenPixelsX), double(te.rawV * handheld::kScreenPixelsY),
                double(-z) * 1000.0, double(handheld::Touch::kNewThrough) * 1000.0);
    }
    sideWas = side;
    lastZ = z;
    lastOver = te.over;
    if (std::chrono::steady_clock::now() - since > std::chrono::seconds(10)) {
        since = std::chrono::steady_clock::now();
        if (touches || misses || sides)
            LOG("[vr touch] (10 s) %d touches (%.0f ms on average), %d near misses, %d not taken from the side or behind",
                touches, touches ? heldSum / touches * 1000.0 : 0.0, misses, sides);
        touches = misses = sides = 0;
        heldSum = 0;
    }
}
// the device's pose in the hand `h` (tracking space, unsmoothed): readable, facing the head, while it comes out; held
// rigidly from then on
Pose handheld_device(const handheld::HandheldConfig& hc, int h, const Pose& head) {
    return g_hhAttached ? handheld::attached_pose(hc, g_hhRealGrip[h], h ? 1 : -1, g_hhAttach)
                        : handheld::held_pose(hc, g_hhRealGrip[h], h ? 1 : -1, head);
}
// no swings measured for a hand (physical): it holds the device, or its finger is at the screen
bool g_hhNoSwing[2] = {};
// the touch into the game (filter_pad, after the rest of the pad's handling): while touching, where (0..1)
bool g_hhTouching = false;
// (2026-12-09, the owner: "the arrows are too sensitive i press it once and it scrolls down 10 items, 1 press should just
// move it 1 time"; the log: each press on a paging arrow beside the sea map's chart, held 230 to 430 ms as a VR touch is,
// paged 2 to 4 charts: one at the press, then one every ~3 pad reads (100 ms) while held, the game's own repeat; a
// GamePad tap is about 100 ms) a touch that begins on a paging arrow reaches the game for kArrowReads pad reads only:
// one press, one page. Set by update_handheld, read by filter_pad (the same thread, update first)
bool g_hhArrowPress = false;
constexpr int kArrowReads = 2;
float g_hhU = 0, g_hhV = 0;
// the sword hand's recent places (tracking space) and when, for its velocity (bombs thrown with it)
struct HandSample { Vec3 pos; float t = 0; };
constexpr int kHandTrail = 12;
constexpr float kThrowWindow = 0.1f;  // seconds the throwing hand's velocity is taken over
HandSample g_handTrail[kHandTrail];
int g_handTrailN = 0;
float g_handClock = 0;
// a bomb let go of (the pad's read): its throw's velocity, game units a second, applied at the game's throw
struct BombThrow { bool pending = false; uint32_t bomb = 0; Vec3 vel; uint64_t step = 0; } g_bombThrow;
constexpr uint16_t kItemBombBag = 0x31;          // dItemNo_BOMB_BAG_e: the bombs' item button
constexpr float kBombThrowGain = 3.2f;           // the hand's speed times this (the game's throw: 19 forward, 34 up a step)
constexpr float kBombLoft = 14.0f;               // game units a step added upwards: an arc, not a flat throw
constexpr float kBombMaxForward = 60.0f, kBombMaxUp = 60.0f, kBombMinUp = -20.0f;  // game units a step
constexpr float kAimStickFloor = 0.75f;          // aiming: a push past the dead zone counts from this
constexpr uint32_t kProcLeafSwing = 0x92;       // daPyProc_FAN_SWING_e: the Deku Leaf's fan swing
constexpr uint32_t kProcLeafGlide = 0x93;
constexpr float kGlideFadeSeconds = 0.45f;       // the arms into and out of the glide's pose       // daPyProc_FAN_GLIDE_e: gliding on the Deku Leaf
constexpr float kThrowSpeed = 2.2f, kThrowAcross = 1.0f;  // m/s: a throwing motion of the hand holding a bomb
constexpr uint8_t kDoStatusThrow = 0xE;          // dActStts_THROW_e: A throws what Link carries
constexpr uint64_t kCarryThrowGap = 15;          // logic steps between throwing motions of a carried thing (0.5 s)
constexpr float kBombInHand = 12.0f;             // game units out from the palm, along the controller
constexpr uint32_t kSpeed = 0x33C, kSpeedF = 0x370;  // fopAc_ac_c::speed, speedF
// the sword's state (vr_sword.h) and the shoulder draw: a draw asked for at an input read, taken at the next step
SwordMachine g_sword;
ShoulderReach g_reach;
bool g_drawRequested = false;

// ---- the item wheel (vr_item_wheel.h, docs/VR_ITEM_WHEEL.md): the sword hand's trigger or the off hand's grip over its
// shoulder opens it, the hand moved onto an item chooses it (vr.itemWheelHand; or the right stick), letting go puts the
// item on the item button vr.itemWheelButton, as the game's item menu does. Game thread (the pad filter), under g_mutex.
ItemWheel g_wheel;
uint8_t g_lastItem = kNoItem;  // the last item Link held out (the shoulder's pull takes it out again)
Baton g_baton;  // conducting with the Wind Waker (vr_baton.h)
std::vector<WheelPageItems> g_wheelPages;  // what it shows: the save read when it opened, and again while it is open
std::vector<int> g_wheelIcons;             // item number -> icon frame (the game's table, read when it opens)
uint64_t g_wheelVersion = 1;               // its picture's contents (vr_item_wheel_draw.cpp draws it again on a change)
Pose g_wheelPose;                          // tracking space: by hand, where it opened (still, to reach into); with the
                                           // stick, it follows the head's position and keeps the turn it opened with
float g_wheelYaw = 0;                      // the body's yaw when it opened
float g_wheelReadIn = 0;                   // s until the save is read again while it is open
bool g_wheelShown = false;                 // set_wheel_view's last visible
// its animation (docs/VR_ITEM_WHEEL.md "The picture"): each item's highlight rising and falling, the wheel growing in
// when it opens and shrinking away when it closes, the chosen item lit up as it goes
std::vector<float> g_wheelGrow;            // per item on the page shown, 0..1
float g_wheelOpenFor = 0;                  // s since it opened
float g_wheelClosing = -1;                 // s since it closed (shrinking away), -1 gone
bool g_wheelClosedChoice = false;          // it closed with a choice (lit up), not cancelled
bool g_wheelPointing = false, g_wheelByTrigger = false;  // how it was opened (kept for its closing)
// the wheel open by the sword hand's trigger: that hand chooses on it, so its moves are no swings (no swing, B press or
// physical cut), as the hand holding the GamePad's are not (g_hhNoSwing). Opened with the sword out since 2026-12-02
static bool wheel_sword_hand() { return g_wheel.open() && g_wheelByTrigger; }
int g_wheelHand = 0;                       // the controller choosing (0 left, 1 right)
float g_wheelPulseIn = 0;                  // s until another hover pulse may play
// (diagnostics) while it is open, choosing by hand: reads, the hand not tracked, the fingertip not out in front of the
// eyes (too near them), far through the wheel, over an item, over none (the middle or off it), the item changes, and
// how far out in front of the eyes the fingertip came at most; logged when it closes
struct WheelDiag {
    int reads = 0, untracked = 0, nearEye = 0, through = 0, overItem = 0, overNone = 0, changes = 0;
    float furthest = 0;  // (m: the fingertip's furthest out in front of the eyes towards the wheel)
};
WheelDiag g_wheelDiag;
bool g_wheelClickWas = false, g_wheelClickUsed = false;  // the right stick click: a cancel, never also the view toggle
// the logic steps during which the wheel's choice presses its button (the forward pull takes the item out), and the
// GamePad button
uint64_t g_wheelPressFrom = 0, g_wheelPressTo = 0;
uint32_t g_wheelPressBit = 0;

// the save (dSv_info_c's player, as mods/cheats.cpp and story_item_buttons.cpp read it)
const uint32_t kSavePtr = GD(0x101F84DC);
constexpr uint32_t kSaveMaxLife = 0x20, kSaveLife = 0x22, kSaveRupees = 0x24, kSaveSelectKeys = 0x29, kSaveMaxMagic = 0x33, kSaveMagic = 0x34, kSaveItems = 0x5C,
                   kSaveGot = 0x71, kSaveArrows = 0x89, kSaveBombs = 0x8A, kSaveBeast = 0x96, kSaveBait = 0x9E,
                   kSaveReserve = 0xA6, kSaveBeastNum = 0xBC, kSaveBaitNum = 0xC4;
#define kPlaySelectItems GI(0x5BBBu)  // play's mSelectItem[5]: the item numbers on X, Y, R as actors read them
// hdMenuItem itemForSlot's table (0262F880): 57 entries of 16 bytes, {item number, icon frame, ...}
const uint32_t kIconTable = GD(0x100E7AB8);
constexpr int kIconTableEntries = 57;

// the save of the game in play (0: none, or its values don't look like a save's)
uint32_t save_base() {
    const uint32_t b = ld32(kSavePtr);
    if (!b) return 0;
    const uint16_t max = ld16(b + kSaveMaxLife), life = ld16(b + kSaveLife);
    return max >= 12 && max <= 80 && life <= max ? b : 0;
}
WheelSave read_wheel_save(uint32_t b) {
    WheelSave s;
    for (int i = 0; i < 21; ++i) s.items[i] = ld8(b + kSaveItems + i), s.got[i] = ld8(b + kSaveGot + i);
    for (int i = 0; i < 8; ++i) {
        s.beast[i] = ld8(b + kSaveBeast + i);
        s.bait[i] = ld8(b + kSaveBait + i);
        s.reserve[i] = ld8(b + kSaveReserve + i);
        s.beastNum[i] = ld8(b + kSaveBeastNum + i);
        s.baitNum[i] = ld8(b + kSaveBaitNum + i);
    }
    s.arrows = ld8(b + kSaveArrows);
    s.bombs = ld8(b + kSaveBombs);
    s.magic = ld8(b + kSaveMagic);
    for (int i = 0; i < 3; ++i) s.buttons[i] = ld8(b + kSaveSelectKeys + i);
    return s;
}
std::vector<int> wheel_icon_frames() {
    std::vector<int> frames(256, -1);
    for (int i = 0; i < kIconTableEntries; ++i) {
        const uint32_t item = ld32(kIconTable + 16 * i), frame = ld32(kIconTable + 16 * i + 4);
        if (item < 256 && frame < uint32_t(item_icons::kGameFrames)) frames[item] = int(frame);
    }
    // the Wind Waker (0x22) is not in the table: its picture is the Quest screen's, kept after the game's frames
    // (item_icons::game_icons)
    if (frames[0x22] < 0) frames[0x22] = item_icons::kWindWakerIcon;
    return frames;
}
// the save key `key` on item button `button` (0 X, 1 Y, 2 R), as the game's item menu puts it there: the button that
// held it already takes the button's old key (hdIngameUi_c::assignItemSlot), and the play's item numbers follow
// (dComIfGp_setSelectItem: the item for the key, or none; a key that holds nothing is cleared)
void wheel_assign(int button, uint8_t key) {
    const uint32_t b = save_base();
    if (!b || button < 0 || button > 2) return;
    uint8_t before[3];
    for (int i = 0; i < 3; ++i) before[i] = ld8(b + kSaveSelectKeys + i);
    const ButtonKeys k = assign_button(before, button, key);
    for (int i = 0; i < 3; ++i) {
        if (k.keys[i] == before[i] && i != button) continue;
        st8(b + kSaveSelectKeys + i, k.keys[i]);
        uint8_t item = kNoItem;
        if (k.keys[i] != kNoItem) {
            const int at = story_item_buttons::save_item_offset(k.keys[i]);
            item = at < 0 ? kNoItem : ld8(b + uint32_t(at));
            if (item == kNoItem) st8(b + kSaveSelectKeys + i, kNoItem);
        }
        st8(play() + kPlaySelectItems + i, item);
    }
    // a mod item or the notebook on a button the game's item now holds comes off it (as after the game's own menu)
    story_item_buttons::game_assigned(before, unsigned(button));
}

// test aid (no headset needed): WWHD_VR_TEST_WHEEL=step[:page:index[:button]] logs the item wheel's pages as read from
// the save once a save is in play and, at that logic step, puts that entry (default: page 0's last item) on the button
// (default X) with the wheel's own assignment, logging the buttons' keys and the play's item numbers before and after,
// then Link's held item every 30 steps for 10 s (a scripted press of the button shows the item in use)
void test_wheel(uint32_t link) {
    // test aid (no headset needed): WWHD_VR_TEST_KEY=step:key:button[:item] puts the save key `key` (hex: the inventory
    // slot, 08 the Picto Boxes) on the button (0 X, 1 Y, 2 R) at that logic step, with the wheel's own assignment;
    // with `item` (hex: 23 the Picto Box, 26 the Deluxe Picto Box) the slot gets that item first
    if (static const char* keySpec = std::getenv("WWHD_VR_TEST_KEY"); keySpec && save_base()) {
        static bool done = false;
        unsigned long long at = 0;
        unsigned key = 0, item = 0xFF;
        int button = 0;
        if (!done && std::sscanf(keySpec, "%llu:%x:%d:%x", &at, &key, &button, &item) >= 2 && interp::logic_steps() >= at) {
            done = true;
            if (item != 0xFF && key < 21) {
                st8(save_base() + kSaveItems + key, uint8_t(item));
                st8(save_base() + kSaveGot + key, uint8_t(ld8(save_base() + kSaveGot + key) | 1));
            }
            wheel_assign(button, uint8_t(key));
            LOG("[vr] test: key %02X on button %d: the play's items X %02X Y %02X R %02X", key, button,
                ld8(play() + kPlaySelectItems), ld8(play() + kPlaySelectItems + 1), ld8(play() + kPlaySelectItems + 2));
        }
    }
    static const char* spec = std::getenv("WWHD_VR_TEST_WHEEL");
    static bool listed = false, assigned = false;
    static uint64_t assignedAt = 0;
    if (!spec) return;
    const uint32_t b = save_base();
    if (!b) return;
    unsigned long long at = 0;
    int page = 0, index = -1, button = 0;
    std::sscanf(spec, "%llu:%d:%d:%d", &at, &page, &index, &button);
    const std::vector<WheelPageItems> pages = wheel_pages(read_wheel_save(b));
    const uint64_t step = interp::logic_steps();
    // listed whenever what it reads changes (the title screen has placeholder save data; the real save comes later)
    std::string seen;
    for (const auto& pg : pages)
        for (const WheelEntry& e : pg.entries) seen += char(e.item), seen += char(e.key), seen += char(e.count & 0xFF);
    static std::string listedSeen;
    if (!listed || seen != listedSeen) {
        listed = true;
        listedSeen = seen;
        const std::vector<int> icons = wheel_icon_frames();
        LOG("[vr] item wheel test: the save offers %zu pages", pages.size());
        for (size_t p = 0; p < pages.size(); ++p)
            for (const WheelEntry& e : pages[p].entries)
                LOG("[vr] item wheel test: %s: %s (item %02X, key %02X, icon frame %d, count %d%s%s%s)", page_name(pages[p].page),
                    item_name(e.item), e.item, e.key, icons[e.item], e.count, e.empty ? ", empty" : "",
                    e.button >= 0 ? ", on a button" : "", e.detail.empty() ? "" : (", " + e.detail).c_str());
    }
    auto buttons = [&](const char* when) {
        LOG("[vr] item wheel test: %s: keys X %02X Y %02X R %02X, the play's items X %02X Y %02X R %02X, Link holds %04X", when,
            ld8(b + kSaveSelectKeys), ld8(b + kSaveSelectKeys + 1), ld8(b + kSaveSelectKeys + 2), ld8(play() + kPlaySelectItems),
            ld8(play() + kPlaySelectItems + 1), ld8(play() + kPlaySelectItems + 2), ld16(link + 0x69B0 /* mEquipItem */));
    };
    if (!assigned && step >= at && page < int(pages.size())) {
        assigned = true;
        assignedAt = step;
        const auto& entries = pages[page].entries;
        const WheelEntry& e = entries[index < 0 || index >= int(entries.size()) ? entries.size() - 1 : size_t(index)];
        buttons("before");
        wheel_assign(button, e.key);
        LOG("[vr] item wheel test: at step %llu (TV frame %llu) %s put on button %d", (unsigned long long)step,
            (unsigned long long)aspect::game_frame(), item_name(e.item), button);
        buttons("after");
    } else if (assigned && step > assignedAt && step <= assignedAt + 300 && (step - assignedAt) % 30 == 0) {
        buttons("later");
    }
}
// first-person play with motion controls: the sword's gates apply (third person plays as on the GamePad)
bool sword_gates() { return !g_thirdPerson.load() && aspect::gameplay_camera() && !subject_zoom_view() &&
                            !gfx::display_gamepad_menu_open(); }
// first-person normal play: the view at Link's eyes, the game's camera in charge (no event, menu or telescope)
bool first_person_play() {
    return running() && !g_thirdPerson.load() && aspect::gameplay_camera() && !subject_zoom_view() &&
           !gfx::display_gamepad_menu_open();
}
// Link conducts with the Wind Waker in first person: the metronome on and his action his own conducting (TactWait
// 0x9A, TactPlay 0x9B). The conducting corrections of the body (it faces where the hands are held) apply only then.
// (Not gfx::display_gamepad_menu_open: it counts the song list the game shows on the GamePad all through conducting,
// and the body kept the game's facing, which turns him round: backwards in VR, seen in the headset)
bool conducting_first_person(uint32_t link) {
    if (!link || !running() || g_thirdPerson.load() || !conducting()) return false;
    const uint32_t proc = ld32(link + kCurProc);
    return (proc == 0x9A || proc == 0x9B) && play_view();
}
// (vr.batonAutoStart, asked for 2026-11-14: "when the player loads in to windwaker or resets the song, allows it to wait
// 1.5s and then have the song note tracking process start") daPy_lk_c::procTactWait counts the song's beats only once it
// has started, and it starts on the first note (HD: "the first input starts the beat": m3624, the measure's beats left,
// set to the conductor's beat, mDoAud_tact_getBeat, and m35A0, the frames to the next beat, to a full beat, so the
// metronome sounds and the first note is taken at once). A new beat (the beat's hand or stick) or the end of a measure
// puts it back to waiting. In first person, after kAutoStartSteps waiting this does what the first note does, so the
// song starts by itself; a note played before then starts it as always. Once a logic step, on the game thread, before
// Link's step reads it
constexpr uint32_t kTactBeatsLeft = 0x6A7C;   // m3624 (u32): the measure's beats still to sound; 0: not started
constexpr uint32_t kTactBeatFrames = 0x69F8;  // m35A0 (f32): frames counted towards the next beat
constexpr uint32_t kTactBeat = 0x6920;        // mProcVar5 (s16): the measure's beat index
constexpr uint32_t kTactJudge = 0x6916;       // mProcVar0 (s16): frames to the beat's judgement; -1: none pending
constexpr uint32_t kTactEnd = 0x6918;         // mProcVar1 (s16): -1 conducting; above 0 a song's end; below -1 the HD count-up
constexpr uint32_t kTactMode = 0x69C0;        // mProcVar6 (s32): -5 and -4 are event modes (no player song)
static uint32_t tact_inst() { return GD(0x1048CDD0); }  // mTact (JAIZelInst): +7 mBeat (u8), +0x18 mBeatFrames (f32)
constexpr int kAutoStartSteps = 45;           // 1.5 s of 30 Hz steps
void baton_auto_start(uint32_t link, const Config& c) {
    static uint64_t lastStep = ~0ull;
    static int waited = 0;
    const uint64_t step = interp::logic_steps();
    if (step == lastStep) return;
    lastStep = step;
    const bool waiting = c.batonAutoStart && link && conducting_first_person(link) && ld32(link + kCurProc) == 0x9A &&
                         int32_t(ld32(link + kTactMode)) != -5 && int32_t(ld32(link + kTactMode)) != -4 &&
                         int16_t(ld16(link + kTactEnd)) == -1 && ld32(link + kTactBeatsLeft) == 0 &&
                         int16_t(ld16(link + kTactBeat)) == 0 && int16_t(ld16(link + kTactJudge)) == -1;
    if (!waiting) {
        waited = 0;
        return;
    }
    if (++waited < kAutoStartSteps) return;
    waited = 0;
    const uint32_t inst = tact_inst();
    const uint8_t beat = ld8(inst + 7);
    const float frames = float(ldf32(inst + 0x18));
    if (beat == 0 || !(frames > 0)) return;
    st32(link + kTactBeatsLeft, beat);
    stf32(link + kTactBeatFrames, frames);
    LOG("[vr] Wind Waker: the song started by itself (%u beats a measure, a beat %.1f frames; vr.batonAutoStart)",
        unsigned(beat), double(frames));
}
// the body follows the head (docs/VR_BODY_FOLLOW.md) in first-person play while Link stands, and while he conducts
// with the Wind Waker (conducting_first_person): the game holds his facing while he conducts, and with his arms
// on the controllers they reached across his body when you faced another way (reported in the headset)
// (a re-anchor owed: a new stage, until recenter. Set by body_follows_head, cleared by recenter)
bool g_anchorOwed = false;
const char* stage_name();
bool body_follows_head(uint32_t link) {
    if (conducting_first_person(link)) return true;
    // Not before the view is anchored again after an event or in a new stage (asked for, 2026-11-05: "Link walked into
    // the room and faced the door again"): the game's camera still on (an event, the door's entry: end_game_camera and
    // recenter come on the next camera frame), or a new stage not yet anchored. Followed then, the head's yaw went
    // through the old mapping, the old room's, and turned him 180 degrees to the door on the first steps in your hands
    // ("Link turned 180 degrees at once (action 0x4)" twice before "recentred" in the log); recenter then read his model
    // facing the door and anchored the view to it
    {
        static char lastStage[9] = {};
        static uint64_t owedAt = 0;
        const char* st = stage_name();
        const uint64_t now = interp::logic_steps();
        if (st && std::strncmp(st, lastStage, 8) != 0) {
            if (lastStage[0]) {
                g_anchorOwed = true;
                owedAt = now;
            }
            std::strncpy(lastStage, st, 8);
        }
        // (never held longer than 10 s: a recentre seen before this saw the stage would leave it owed)
        if (g_anchorOwed && now > owedAt + 300) g_anchorOwed = false;
    }
    if (g_head.game_camera() || g_anchorOwed) return false;
    // (the stick pushed backwards: the game turns him round to walk that way. Faced to the head again every step, he
    // never finished the turn and stood still: moving backwards did nothing, reported in the headset)
    if (g_stickBack) return false;
    return first_person_play() && body_follow_proc(ld32(link + kCurProc));
}
uint32_t g_trackHeld[2] = {}, g_trackLost[2] = {};  // tracking diagnostics (input summary)
uint32_t g_heldPlaced = 0;  // draw passes that placed a held item (input summary)

// the time the frame being built will be shown: the render thread's last predicted time plus the frames
// between (the game builds the next frame while the previous one is presented). The render thread predicts at each
// swap (xrWaitFrame): when the game goes on before the render thread has executed its last swap (PERF-07a: the swap's
// GX2DrawDone is skipped), that prediction is a frame older, and each swap still queued is one more frame between
std::atomic<uint64_t> g_cameraAhead[5] = {}, g_cameraAheadChanges{0};  // (take_camera_ahead)
XrTime display_time(int* aheadOut = nullptr) {
    static const int ahead = [] {
        const char* e = std::getenv("WWHD_VR_PREDICT_FRAMES");
        return e ? std::max(0, std::min(4, std::atoi(e))) : 1;
    }();
    auto& s = session();
    // (the swaps still queued, counted up to WWHD_VR_PREDICT_QUEUED_MAX, default 3: each makes the render thread's last
    // prediction a frame older, so the default keeps counting them all. A streaming runtime (Virtual Desktop, Link)
    // that already predicts far ahead can be tried with fewer, against the "camera ahead" counts in the log)
    static const uint64_t queuedMax = [] {
        const char* e = std::getenv("WWHD_VR_PREDICT_QUEUED_MAX");
        return uint64_t(e ? std::max(0, std::min(3, std::atoi(e))) : 3);
    }();
    // (2026-11-14, docs/VR_STREAMING_AUDIT.md finding 2) the swaps issued after the one the base display time belongs to:
    // the render thread sets that time in frame_begin, inside its swap, but counts the swap executed only after the swap
    // (the eye copies, the frame's end, Turn smoothing's frames), so a camera located in between took the new time and
    // still counted its swap as queued: a refresh too far. Without a paired swap (none yet) the swaps not yet executed,
    // as before. On by default (the owner's choice, 2026-11-14; not yet run in a headset); WWHD_VR_PREDICT_PAIRED=0:
    // the old count, for a comparison run
    static const bool paired = [] {
        const char* e = std::getenv("WWHD_VR_PREDICT_PAIRED");
        const bool on = !(e && *e == '0');
        if (!on) LOG("[vr] WWHD_VR_PREDICT_PAIRED=0: the camera's prediction counts the swaps not yet executed (as before)");
        return on;
    }();
    uint64_t baseSwap = 0;
    const int64_t realDisplay = vr::real_frame_display(&baseSwap);
    uint64_t queued = 0;
    if (paired && realDisplay && baseSwap) {
        const uint64_t issued = gx2::swaps_issued();
        queued = issued > baseSwap ? issued - baseSwap : 0;
    } else {
        queued = gx2::swaps_in_flight();
    }
    const int frames = std::min(4, ahead + int(std::min<uint64_t>(queued, queuedMax)));
    if (aheadOut) *aheadOut = frames;
    // each frame is shown for the headset's refreshes per drawn frame: 1 at 90 fps on 90 Hz, 2 at 45 fps, 3 at 30 (and
    // 1.5 on average at 60 fps). Counted as one period a frame, the pose at 45 fps was predicted a refresh (11 ms) before
    // the frame is shown, and the view lagged the head by that while it moved (jitter, reported in the headset)
    const XrDuration period = s.predicted_period();
    const int fps = interp::output_fps();
    const double perFrame = period > 0 && fps > 0 ? std::clamp(1e9 / double(period) / double(fps), 1.0, 4.0) : 1.0;
    // (2026-11-12) from the last real frame's display time: frames shown again or generated between the game's (turn
    // smoothing, generated frames) also wait for the runtime and move its last prediction on, and the camera read one or
    // the other: a headset run had real frames drawn 0 to 22 ms ahead of their own refresh, frame to frame, the real
    // frames themselves stepping unevenly ("more jittery")
    const XrTime base = realDisplay ? XrTime(realDisplay) : s.predicted_display_time();
    return base + XrTime(double(frames) * perFrame * double(period));
}
// The head's views at a display time, shared by the game thread's VR work: the pad's input, the camera, the pad filter
// and the arms each located them, three to four xrLocateViews and xrLocateSpace calls a frame for the same prediction
// (docs/VR_PERFORMANCE.md, "One head pose a frame"). The camera's, which is what the headset shows, is always located
// fresh (`fresh`) and kept; the others reuse the latest for that time, so they also agree with the view. The render
// thread locates its own (vr_vulkan.cpp)
bool game_views(XrTime time, xr::Views& out, bool fresh = false) {
    static std::mutex mutex;
    static XrTime located = 0;
    static xr::Views views;
    static bool valid = false;
    std::lock_guard<std::mutex> lock(mutex);
    if (fresh || time != located || !valid) {
        located = time;
        valid = session().locate_views(time, views);
    }
    out = views;
    return valid;
}

// the anchor of the tracking space in the game: Link's position (blended like his model) at eye height
Vec3 anchor() {
    const float t = interp::pass_t();
    const bool blend = t < 1.0f && g_link.eyeBlendSeeded;
    const Vec3 p = t < 1.0f ? lerp(g_link.prevPos, g_link.pos, t) : g_link.pos;
    const Vec3 offset = blend ? lerp(g_link.prevEyeOffset, g_link.eyeOffset, t) : g_link.eyeOffset;
    const float height = blend ? g_link.prevEyeHeight + (g_link.eyeHeight - g_link.prevEyeHeight) * t : g_link.eyeHeight;
    return p + offset + Vec3{0, height, 0};
}

void recenter(const xr::Views& v) {
    // facing the way Link's model faces (shape_angle), read from him now (docs/VR_CONTROLS.md, "Facing after a door"):
    // g_link.heading is his frame's heading as of his last step (his travel direction in some actions), and after a
    // door the view came back facing the door he walked in by, his body then turned to it with the head (the game's
    // "Open" prompt up): reported in the headset, 2026-11-04
    float facing = g_link.heading;
    if (const uint32_t l = g_link.link) {
        const float model = s16_to_radians(int16_t(ld16(l + kShapeAngleY)));
        if (std::isfinite(model)) facing = model;
    }
    g_head.recenter(v.head, facing, g_link.link);
    g_body.set(yaw_of(v.head.orientation));
    g_anchorOwed = false;  // (the body may follow the head again: body_follows_head)
    LOG("[vr] recentred: heading %.1f degrees", double(g_map.heading * 180.0f / kPi));
}

// the head's pose in the game world for located views (game units): first-person play (HeadController::first_person)
Pose head_in_game(const xr::Views& v, const Config& c) {
    const float t = interp::pass_t();  // (the anchor's blend of Link's position, the origin's with it)
    // test captures only: WWHD_VR_TEST_PITCH=degrees looks down that much (the headset may lie level on a desk)
    static const float testPitch = [] { const char* e = std::getenv("WWHD_VR_TEST_PITCH"); return e ? float(std::atof(e)) : 0.0f; }();
    Pose head = v.head;
    if (testPitch != 0) head.orientation = normalize(head.orientation * axis_angle({1, 0, 0}, -testPitch * kPi / 180.0f));
    // (VR fork) leaning back: at most kLeanBackMetres behind his eyes along the way he faces, still inside his head (the
    // eyes are about 20 units in front of the head joint at its back). Farther, the view left his head behind and
    // showed his body from behind it, without its head (hidden in first person). Forward and to the sides as before.
    // Along his facing as drawn this frame (blended between the steps like his model and the anchor): the step's own
    // facing turned the limit in 30 Hz steps, which pushed a leaning-back view sideways in steps while he turned. The
    // walls hold the lean short of one in front (the last step's check: wall_lean_update)
    const float facing = blend_heading(g_link.prevHeading, g_link.heading, std::clamp(t, 0.0f, 1.0f));
    const float leanBack = g_link.valid && testPitch == 0 ? kLeanBackMetres * world_scale() : 0.0f;
    // and never under the ground he stands on (hold_above_floor: a tracking glitch put the view 1.25 m low); crawling,
    // his eyes are low, so at most half their height above his feet
    const Vec3 eyes = anchor();
    const float feet = t < 1.0f ? g_link.prevPos.y + (g_link.pos.y - g_link.prevPos.y) * t : g_link.pos.y;
    float floor = g_link.valid && std::isfinite(feet) && eyes.y > feet
                      ? feet + std::min(kViewAboveFeet, 0.5f * (eyes.y - feet)) : -INFINITY;
    // and, in the water, above its surface (Steam Frame video, 2026-11-03: swimming, the eyes sat at the surface, half
    // the view a flat sheet of water, and dipped under it into the black the game never draws below the sea)
    if (g_link.valid) floor = above_water(floor, feet, g_link.waterY);
    const Pose fp = g_head.first_person(head, eyes, facing, t, c.heightOffset, c.maxHeadOffset, world_scale(), leanBack, floor);
    set_turn_pivot(g_map.origin, std::min(c.maxHeadOffset, g_head.wall_lean()));  // (generated frames: the turn's pivot)
    return fp;
}
const char* stage_name() { return reinterpret_cast<const char*>(mem::ptr(play() + kPlayStage)); }

void sync_input_locked(const Config& c) {
    const auto now = std::chrono::steady_clock::now();
    // the pad is read several times per frame: sync the actions at most every 4 ms
    if (now - g_lastInput < std::chrono::milliseconds(4)) return;
    const float dt = std::chrono::duration<float>(now - g_lastInput).count();
    g_lastInput = now;
    xr::InputState in;
    // the motion detectors (swings, the off hand's swings, the leaf's flaps) measure between the poses' own times: the
    // pad is read up to every 4 ms, more than once a frame, while the controllers' poses are predicted for the frame's
    // display time and change once a frame. Measured by the clock, every second read saw no movement (0 m/s, which
    // undid the start's count) and the next a frame's movement over 4 ms (7 to 11 m/s): no thrust or downward swing
    // started in a play test, 2026-11-04. A read with the same pose time updates none of them
    const XrTime poseTime = display_time();
    static XrTime lastPoseTime = 0;
    const float poseDt = lastPoseTime && poseTime > lastPoseTime ? float(double(poseTime - lastPoseTime) * 1e-9) : 0.0f;
    const bool newPose = poseTime != lastPoseTime;
    lastPoseTime = poseTime;
    if (!session().sync_input(poseTime, c.leftHanded, in)) {
        g_input = {};
        g_gripLatch[0] = g_gripLatch[1] = GripLatch{};  // no input: the hands open (no stuck fist)
        return;
    }
    // each controller's grip closes its own Link hand (physical sides; handedness only decides the sword hand)
    const int swordSide = dominant_side(c);
    const bool swordGripWas = g_gripLatch[swordSide].closed;
    for (int h = 0; h < 2; ++h) {
        if (!in.hand[h].active) g_gripLatch[h] = GripLatch{};
        else g_gripLatch[h].update(in.hand[h].grip_value);
        g_gripMax[h] = std::max(g_gripMax[h], in.hand[h].grip_value);
    }
    // the handheld GamePad: its own view of the grips and triggers first, then the hand holding it (or taking it out)
    // gives up its grip and trigger to it: the sword's draw, the item wheel, the bow's string, the shield and the
    // game's buttons on them see them released meanwhile
    for (int h = 0; h < 2; ++h) {
        g_hhRealGrip[h] = in.hand[h].grip;
        if (!in.hand[h].active) g_hhGrip[h] = GripLatch{};
        else g_hhGrip[h].update(in.hand[h].grip_value);
        g_hhTrigger[h] = in.hand[h].active && in.hand[h].trigger > 0.6f;
        if (g_hh.owns(h)) {
            g_gripLatch[h].closed = false;  // (and so Link's hand stays open on the device: apply_hands)
            in.hand[h].trigger = 0;
            const bool main = h == swordSide;
            in.held &= ~((1u << int(main ? Action::MainGrip : Action::OffGrip)) |
                         (1u << int(main ? Action::MainTrigger : Action::OffTrigger)));
        }
    }
    // the holding hand held to the device as the sword is to the hand (the owner's ask, 2026-11-21): its controller's
    // turn replaced by the open hand's on the device's near grip (vr_handheld.h holding_orientation), so Link's hand is
    // posed round the device at every stage that turns it from the controller (the step's arm, each frame's hand). Its
    // place stays the controller's (the device is placed from it). While it comes out of the holster the hand turns onto
    // it with the draw's progress
    if (const int h = g_hh.hand(); h >= 0 && g_hh.owns(h) && in.hand[h].active) {
        xr::Views hv;
        if (game_views(poseTime, hv)) {
            const handheld::HandheldConfig hc = handheld_config(c);
            const Pose device = handheld_device(hc, h, hv.head);
            Quat want = handheld::holding_orientation(device);
            if (!g_hh.held()) want = slerp(in.hand[h].grip.orientation, want, std::clamp(g_hh.progress(), 0.0f, 1.0f));
            const Quat change = normalize(want * conjugate(in.hand[h].grip.orientation));
            auto& hand = in.hand[h];
            hand.aim.position = hand.grip.position + rotate(change, hand.aim.position - hand.grip.position);
            hand.aim.orientation = normalize(change * hand.aim.orientation);
            hand.grip.orientation = normalize(want);
        }
    }
    // tracking diagnostics: reads a hand was held through a gap, and losses (every 10 s with the input summary)
    for (int h = 0; h < 2; ++h) {
        g_trackHeld[h] += in.hand[h].held;
        g_estimatedReads[h] += in.hand[h].estimated;
        g_trackLost[h] += g_input.hand[h].active && !in.hand[h].active;
    }
    g_input = in;
    // the controllers' pointing ray (aim pose) in their grip frame (fixed per controller and runtime): its pitch above
    // the line through the fist and its yaw, logged once per hand (docs/VR_HELD_ITEMS.md, the blade's direction)
    {
        static bool logged[2] = {};
        for (int h = 0; h < 2; ++h) {
            if (logged[h] || !in.hand[h].active) continue;
            const Vec3 aimInGrip = rotate(conjugate(in.hand[h].grip.orientation), rotate(in.hand[h].aim.orientation, {0, 0, -1}));
            const Vec3 offset = rotate(conjugate(in.hand[h].grip.orientation), in.hand[h].aim.position - in.hand[h].grip.position);
            if (!finite(aimInGrip)) continue;
            logged[h] = true;
            LOG("[vr] %s controller: its pointing ray is %.1f degrees above the line through the fist (yaw %.1f), "
                "starting %.3f, %.3f, %.3f m from the grip", h ? "right" : "left",
                double(std::atan2(aimInGrip.y, -aimInGrip.z) * 180.0f / kPi),
                double(std::atan2(aimInGrip.x, -aimInGrip.z) * 180.0f / kPi), double(offset.x), double(offset.y),
                double(offset.z));
        }
    }
    // the shoulder draw: the sword hand over its shoulder (behind the head, in the body's frame) and its grip pressed
    // (the press, not a held grip) while the sword is sheathed and nothing else is in the hand
    {
        xr::Views hv;
        const auto& sh = in.hand[swordSide];
        const bool haveHead = sh.active && game_views(display_time(), hv);
        const bool lost = sh.held || sh.estimated;  // (diagnostics: the runtime's own word on it)
        bool reach = false;
        Vec3 body{};
        if (haveHead) {
            body = rotate(conjugate(yaw_quat(g_bodyYaw)), sh.grip.position - hv.head.position);
            reach = g_reach.update(body, swordSide ? 1 : -1);
        } else {
            g_reach.inside = false;
        }
        // (2026-11-24, the owner: the grabs over the shoulder "missed" a couple of times) the grip may close on the way
        // up, a moment before the hand gets there: a press within kDrawGripGrace before the hand reached the shoulder,
        // the grip still closed, draws too (once a press). Not while the GamePad is out of its holster (a press that
        // grabbed it is its own)
        constexpr float kDrawGripGrace = 0.35f;
        static float sincePress = 1e9f;
        static bool pressUsed = true;
        const bool press = !swordGripWas && g_gripLatch[swordSide].closed;
        if (press) sincePress = 0, pressUsed = false;
        else sincePress += dt;
        const bool recent = !pressUsed && g_gripLatch[swordSide].closed && sincePress <= kDrawGripGrace &&
                            (press || g_hh.phase() == handheld::Phase::Holstered);
        const bool canDraw = g_sword.state == SwordState::Sheathed && g_held.gameHand < 0 && sword_gates() &&
                             !g_wheel.consumes_stick() && !conducting();  // (conducting: the hands play the Wind Waker)
        // (diagnostics) a press near the shoulder that drew nothing: where the hand was (the body's frame from the head)
        if (press && !reach && canDraw && haveHead) {
            const float d = length(body - shoulder_reach_point(swordSide ? 1 : -1));
            if (d < 0.5f)
                LOG("[vr] sword: grip pressed %.2f m from the shoulder's point (it reaches %.2f), at %.2f %.2f %.2f m%s: %s",
                    double(d), double(kShoulderReachEnter), double(body.x), double(body.y), double(body.z),
                    lost ? " (the runtime: not tracked)" : "", d >= kShoulderReachEnter ? "too far from it"
                    : !behind_shoulders(body, false, swordSide ? 1 : -1) ? (body.y < kShoulderBottom ? "below the armpit" : "in front of the head")
                    : "not drawn (another check)");
        }
        if (recent && reach && canDraw) {
            pressUsed = true;
            if (!press) LOG("[vr] sword: the grip closed %.0f ms before the hand reached the shoulder", double(sincePress) * 1000.0);
            g_drawRequested = true;
            const uint64_t st = interp::logic_steps();
            g_bFrom = st;
            g_bTo = st + 2;  // the game's own draw (B), its slash kept from hitting (link_executed)
            g_bHammer = g_bThrust = g_bParry = g_bVertical = g_bJump = g_bComboReset = false;
            LOG("[vr] sword: drawn from over the %s shoulder", swordSide ? "right" : "left");
        }
    }
    // swing detection: the sword hand's blade in the tracking space
    const int mainHand = dominant_side(c);
    // (and not while that hand holds the handheld GamePad or touches its screen: no swing from a tap or a drag)
    // (nor while it chooses on the item wheel opened by its trigger: wheel_sword_hand)
    if (in.hand[mainHand].active && !g_thirdPerson.load() && !g_hhNoSwing[mainHand] && !wheel_sword_hand()) {  // third person: no motion controls (swings)
        g_swing.configure(c);
        g_swing.set_locked_on(locked_on(g_link.link && g_link.valid ? g_link.link : 0) && first_person_play());
        const SwingEvent e = newPose ? g_swing.update(blade_from_grip(sword_base(in.hand[mainHand]), c), poseDt, g_bodyYaw)
                                     : SwingEvent{};
        if (e.started) g_ledger.begin_swing();
        // (stage 1) the sword's pose at the pose's own time: its velocity, angular velocity and blade points' speeds
        if (newPose && g_swordMotion.push(double(poseTime) * 1e-9, sword_pose_from_grip(sword_base(in.hand[mainHand]), c)) &&
            g_swordMotion.count() >= 2) {
            // a real swing: fast and far enough (BladeSwing), per headset frame
            const SwordSample& last = g_swordMotion.latest();
            const float sdt = float(last.time - g_swordMotion.sample(1).time);
            BladeSwingConfig bk;
            bk.speed = c.physicalSwordSpeed;
            bk.distance = c.swordSwingDistance;
            const BladeSwing::Event be = g_bladeSwing.update(SwordMotion::point_velocity(last, kArmAlong * c.bladeLength),
                                                             rotate(last.pose.orientation, Vec3{0, 0, -1}), sdt, bk);
            if (be.confirmed)
                LOG("[vr] swing: a real %s (the blade %.2f m at up to %.1f m/s)", be.thrust ? "thrust" : "swing",
                    double(be.travel), double(be.peak));
        }
        {
            static auto last = std::chrono::steady_clock::now();
            static uint64_t lastPushed = 0;
            static float peakTip = 0, peakAngular = 0;
            if (newPose && g_swordMotion.count() > 0) {
                const BladeImpact t = SwordMotion::impact_at(g_swordMotion.latest(), c.bladeLength);
                peakTip = std::max(peakTip, t.speed);
                peakAngular = std::max(peakAngular, t.angularSpeed);
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - last >= std::chrono::seconds(1)) {
                if (c.swordDebug)
                    LOG("[vr] sword motion (1 s): %llu samples, %.1f ms apart; the tip's fastest %.2f m/s, the sword's "
                        "fastest turn %.0f degrees/s; %llu glitches, %llu gaps so far",
                        (unsigned long long)(g_swordMotion.pushed() - lastPushed), double(g_swordMotion.mean_step() * 1000.0f),
                        double(peakTip), double(peakAngular * 180.0f / kPi), (unsigned long long)g_swordMotion.glitches(),
                        (unsigned long long)g_swordMotion.gaps());
                lastPushed = g_swordMotion.pushed();
                peakTip = peakAngular = 0;
                last = now;
            }
        }
        // (diagnostics, play tests: thrusts and chops that never started a swing) once a second at most, the sword hand's
        // fastest movement while no swing ran, when it came within half of the start speed but not to it, and where
        // it went (body frame)
        {
            static float peak = 0;
            static Vec3 peakV;
            static bool started = false;
            static auto last = std::chrono::steady_clock::now();
            started |= e.started;
            if (g_swing.phase() == SwingPhase::Idle && g_held.sword && e.speed > peak) {
                peak = e.speed;
                peakV = rotate(yaw_quat(-g_bodyYaw), g_swing.tip_velocity());
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - last >= std::chrono::seconds(1)) {
                if (!started && peak >= 0.5f * g_swing.start_speed())
                    LOG("[vr] swing: none started; the sword hand's fastest was %.2f m/s (start %.2f; thrusts %.2f): "
                        "%.2f across, %.2f up, %.2f forward", double(peak), double(g_swing.start_speed()),
                        double(g_swing.start_speed() * 0.6f), double(peakV.x / std::max(peak, 1e-3f)),
                        double(peakV.y / std::max(peak, 1e-3f)), double(-peakV.z / std::max(peak, 1e-3f)));
                peak = 0;
                started = false;
                last = now;
            }
        }
        if (e.started) {  // (the jump attack: a downward swing begun with the hand above the head)
            xr::Views sv;
            // (kJumpAttackAbove over the head: at head height, an ordinary overhead chop was taken for the jump attack
            // and the vertical slash Orca asked for never came; training test 2, 2026-11-04)
            g_swingHigh = game_views(display_time(), sv) &&
                          in.hand[mainHand].grip.position.y > sv.head.position.y + kJumpAttackAbove;
        }
        if (e.ended)
            LOG("[vr] swing: ended at step %llu: the blade turned %.0f degrees, the tip moved %.2f m across, %.2f m up, "
                "%.2f m forward%s", (unsigned long long)interp::logic_steps(), double(e.turned * 180.0f / kPi),
                double(e.moved.x), double(e.moved.y), double(-e.moved.z), e.wasFull ? " (full: attacked)" : " (no attack)");
        // the game's attack (its animation and sound) only for a full swing: down, left to right or right to left
        // (vr.swingFullDegrees; asked for in the headset: a swing's start, a thrust or a flick played them too).
        // B held for two logic steps, so the press lands on a logic step the game reads; only with the sword in the
        // hand (a swing with the sword sheathed neither draws it nor attacks)
        // A thrust (forward along the blade) is the game's forward thrust: B with the stick forward (thrust_press); not
        // with the hammer, which has none
        // (a parry's finishing cut, parry_cut_wait: from the swing's start, the jump's window from its height to the
        // landing being short; second player test, 2026-11-04)
        if (e.started || e.full) g_parry.lastSwing = interp::logic_steps();
        if (e.full) g_parry.lastFull = interp::logic_steps();
        // (easier, asked for after a play test, 2026-11-05: the parry from any swing's start in its window, any
        // direction, not only once it is a full one; A for three steps)
        // (and a flick: the sword hand at kParryFlick of the start speed in the window, no swing needed; 2026-11-05)
        constexpr float kParryFlick = 0.4f;
        if (kParryBySwing && !e.started && g_held.sword && e.speed >= kParryFlick * g_swing.start_speed() && g_parry.ready &&
            !g_held.hammer && !g_parry.inMove && !(g_bParry && interp::logic_steps() < g_bTo) &&
            aspect::gameplay_camera() && g_sword.can_swing()) {
            const uint64_t s = interp::logic_steps();
            g_bFrom = s;
            g_bTo = s + 3;
            g_bParry = true;
            g_bThrust = g_bVertical = g_bHammer = g_bJump = g_bComboReset = false;
            g_parry.lastSwing = s;
            LOG("[vr] parry: a flick of the sword hand (%.2f m/s) in the parry's window at step %llu: A", double(e.speed),
                (unsigned long long)s);
        }
        if (kParryBySwing && e.started && g_parry.ready && !g_held.hammer && !g_parry.inMove &&
            !(g_bParry && interp::logic_steps() < g_bTo) && aspect::gameplay_camera() && g_sword.can_swing()) {
            const uint64_t s = interp::logic_steps();
            g_bFrom = s;
            g_bTo = s + 3;
            g_bParry = true;
            g_bThrust = g_bVertical = g_bHammer = g_bJump = g_bComboReset = false;
            LOG("[vr] parry: a swing began in the parry's window at step %llu: A", (unsigned long long)s);
        }
        // (the player-only sword, vr.swordPlayerOnly) first person with the sword: a full swing presses nothing; the
        // tracked blade does the cutting (link_executed). Logged, as proof it ran
        const bool playerOnly = c.swordPlayerOnly && first_person_play() && !g_held.hammer;
        if (e.full && playerOnly)
            LOG("[vr] swing: a full %s at step %llu: your blade cuts, no game attack (vr.swordPlayerOnly)",
                e.fullKind == SwingKind::Thrust ? "thrust" : e.fullKind == SwingKind::Vertical ? "downward swing" : "side swing",
                (unsigned long long)interp::logic_steps());
        if (e.full && !playerOnly && !(e.fullKind == SwingKind::Thrust && g_held.hammer)) {
            const uint64_t s = interp::logic_steps();
            // (in a parry's move the swing finishes it, parry_cut_wait: no press of its own)
            // (not while a parry's A from the swing's start is being pressed: kept)
            const uint64_t sinceLast = g_lastFullSwing && s >= g_lastFullSwing ? s - g_lastFullSwing : ~uint64_t{0};
            const bool phantom = sinceLast <= kPhantomSteps && !g_parry.ready && !g_held.hammer;
            g_lastFullSwing = s;
            if (phantom)
                LOG("[vr] swing: a full %s at step %llu ignored: the hand coming back, %llu steps after the last",
                    e.fullKind == SwingKind::Thrust ? "thrust" : e.fullKind == SwingKind::Vertical ? "downward swing"
                                                                                                 : "side swing",
                    (unsigned long long)s, (unsigned long long)sinceLast);
            if (!phantom && aspect::gameplay_camera() && g_sword.can_swing() && !g_parry.inMove && !(g_bParry && s < g_bTo)) {
                g_bFrom = s;
                g_bTo = s + 2;
                g_bThrust = e.fullKind == SwingKind::Thrust;
                // (the vertical slash only locked on, as the game: daPy_lk_c::changeCutProc gives it only then, B with
                // the stick in the middle; not locked on a downward swing is the plain slash, B as it is; asked for,
                // 2026-11-04: "ensure vertical slicing requires lock on")
                g_bVertical = e.fullKind == SwingKind::Vertical && g_link.link && g_link.valid && locked_on(g_link.link) &&
                              !g_held.hammer && first_person_play();
                g_bSide = e.fullSide;
                // (the sword trail of any downward swing hidden in first person, locked on or not: sword_trail_hidden)
                if (e.fullKind == SwingKind::Vertical && first_person_play()) g_trailHiddenFrom = s + 1;
                g_bParry = kParryBySwing && g_parry.ready && !g_held.hammer;  // (A: the game's parry; docs/VR_CONTROLS.md)
                if (g_bParry) LOG("[vr] parry: a swing in the parry's window at step %llu: A", (unsigned long long)s);
                // locked on (docs/VR_CONTROLS.md, "Locked-on sword moves")
                const uint32_t lk = g_link.link && g_link.valid ? g_link.link : 0;
                const bool locked = locked_on(lk) && !g_held.hammer && first_person_play();
                const uint32_t pl = play();
                g_bJump = !g_bParry && locked && g_bVertical && g_swingHigh && pl &&
                          ld8(pl + kPlayDoStatus) == kDoStatusJumpAttack;
                // (a thrust starts the combo again locked on or not, so the 4th is a thrust too, not the finisher)
                g_bComboReset = !g_bParry && !g_bJump && !g_held.hammer && first_person_play() &&
                                (g_bThrust || (locked && g_bVertical));
                if (g_bJump) LOG("[vr] sword: a swing from above the head, locked on: the jump attack (A)");
                if (kParryBySwing && !g_bParry && locked && parry_window_near(lk)) {
                    g_bFrom = g_bTo = 0;  // (no press: held for the parry, kParryBuffer)
                    g_bJump = g_bComboReset = false;
                    LOG("[vr] parry: a swing just before the window opens at step %llu: held for the parry", (unsigned long long)s);
                }
                g_bHammer = g_held.hammer;  // the swing's weapon, kept for its press (never B for the hammer)
                // (queued: pressed again if it starts no sword move, swing_queue_step; not a parry, jump or the hammer)
                if (g_bTo && !g_bParry && !g_bJump && !g_held.hammer)
                    g_queued = {true, s + kQueueSteps, g_moveSerial, g_bThrust, g_bVertical, g_bComboReset, g_bSide};
                else
                    g_queued.active = false;
                if (g_held.hammer) {
                    g_hammerStick = hammer_swing_stick(e.fullKind == SwingKind::Horizontal, e.fullSide);
                    g_hammerPressStep = s;
                    g_hammerSkipped = false;
                }
            }
            LOG("[vr] swing: a full %s at step %llu%s: the hand %.2f m across, %.2f m up, %.2f m forward, the blade %.0f "
                "degrees up, turned %.0f since the start", e.fullKind == SwingKind::Thrust ? "thrust" : e.fullKind == SwingKind::Vertical ? "downward swing" : e.fullSide > 0 ? "swing to the right" : "swing to the left",
                (unsigned long long)s,
                g_link.link && g_link.valid && locked_on(g_link.link) ? " (locked on)" : " (not locked on)",
                double(e.fullPath.x), double(e.fullPath.y), double(-e.fullPath.z),
                double(std::asin(std::clamp(e.fullBladeUp, -1.0f, 1.0f)) * 180.0f / kPi),
                double(std::acos(std::clamp(e.fullBladeTurnCos, -1.0f, 1.0f)) * 180.0f / kPi));
        }
    } else {
        g_swing.reset();
    }
    // the boomerang (in the off hand, vr_sword.h off_hand_item): a full downward swing of that hand throws it, the
    // sword's swing detection run on it (its thresholds, its full-swing rule; asked for in the headset): its button
    // pressed for two logic steps and let go (the game throws on the release, checkNextActionBoomerangReady)
    {
        const int off = 0;  // the left hand either way (vr_sword.h fixed_item_side)
        const uint32_t l = g_link.link;
        // (aimed or only held: caught again, Link holds it without aiming)
        const bool boomerang = l && g_link.valid && ld16(l + 0x69B0) == kItemBoomerang;
        if (boomerang && in.hand[off].active && !g_thirdPerson.load() && aspect::gameplay_camera() && !g_hhNoSwing[off]) {
            g_offSwing.configure(c);
            const SwingEvent e = newPose ? g_offSwing.update(blade_from_grip(sword_base(in.hand[off]), c), poseDt, g_bodyYaw)
                                         : SwingEvent{};
            if (e.full && e.fullKind == SwingKind::Vertical) {
                const uint64_t st = interp::logic_steps();
                g_throwFrom = st;
                g_throwTo = st + 2;
                LOG("[vr] boomerang: thrown by a downward swing of the off hand at step %llu", (unsigned long long)st);
            }
        } else {
            g_offSwing.reset();
        }
        // the Deku Leaf (in the left hand either way, vr_sword.h fixed_item_side): a quick swing of that hand up or
        // down presses its button for two logic steps (asked for in the headset: a fan swing on the ground, the glide
        // opened in the air), as the left trigger does (filter_pad)
        const bool leaf = l && g_link.valid && ld16(l + 0x69B0) == kItemDekuLeaf;
        if (leaf && in.hand[off].active && !g_thirdPerson.load() && aspect::gameplay_camera()) {
            g_leafFlap.configure(c);
            if (const int f = newPose ? g_leafFlap.update(blade_from_grip(sword_base(in.hand[off]), c).tip, poseDt) : 0) {
                const uint64_t st = interp::logic_steps();
                g_throwFrom = st;
                g_throwTo = st + 2;
                LOG("[vr] Deku Leaf: used by a swing of the left hand %s at step %llu", f > 0 ? "up" : "down",
                    (unsigned long long)st);
            }
        } else {
            g_leafFlap.reset();
        }
        // the empty bottle (held out: hook_023EDD9C), in the hand the game's items take (aim_side): a full swing of that
        // hand, by the sword's swing detection, swings it (its button for two logic steps: checkNextActionFromButton's
        // procBottleSwing_init for the bottle in his hand, the catch the game's)
        const bool bottle = l && g_link.valid && ld16(l + 0x69B0) == kItemEmptyBottle;
        const int bh = aim_side(c, kItemEmptyBottle);
        if (bottle && in.hand[bh].active && !g_thirdPerson.load() && aspect::gameplay_camera() && !g_hhNoSwing[bh]) {
            g_bottleSwing.configure(c);
            const SwingEvent e = newPose ? g_bottleSwing.update(blade_from_grip(sword_base(in.hand[bh]), c), poseDt, g_bodyYaw)
                                         : SwingEvent{};
            if (e.full) {
                const uint64_t st = interp::logic_steps();
                g_bottleFrom = st;
                g_bottleTo = st + 2;
                LOG("[vr] empty bottle: swung by a full %s of the %s hand at step %llu",
                    e.fullKind == SwingKind::Thrust ? "thrust" : e.fullKind == SwingKind::Vertical ? "downward swing"
                    : e.fullKind == SwingKind::Rising ? "upward swing" : "sideways swing",
                    bh ? "right" : "left", (unsigned long long)st);
            }
        } else {
            g_bottleSwing.reset();
        }
    }
}
}  // namespace
void update_laser(const Config& c, const xr::Views* head);  // (the aiming laser, below: set every pass)

void request_recenter() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_head.request_recenter();
}
void take_camera_ahead(uint64_t (&ahead)[5], uint64_t& changes) {
    for (int i = 0; i < 5; ++i) ahead[i] = g_cameraAhead[i].exchange(0, std::memory_order_relaxed);
    changes = g_cameraAheadChanges.exchange(0, std::memory_order_relaxed);
}

// ---- camera
bool screen_blur_off() { return running() && !config().screenBlur; }
bool depth_of_field_off() { return running() && !config().depthOfField; }
bool lens_flare_off() { return running() && !config().lensFlare; }
float draw_distance() {
    // (2026-11-12) by the game's own state, not a time or a number: vr.drawDistance applies only while the game's camera
    // is its normal play camera (aspect::gameplay_camera) and Link does not look through the telescope or a Picto Box
    // (seeing far is their point); everywhere else (events, cutscenes, menus, those views and the frames the game
    // switches between cameras) the culling is the game's own. The share scales whatever distance the game asks for at
    // each call (aspect.cpp stereo_clipper), so it follows the game's own distance changes (20000 <-> 400000 units)
    if (!running() || !aspect::gameplay_camera() || subject_zoom_view()) return 1.0f;
    return std::clamp(config().drawDistance, 0.4f, 1.0f);
}
bool blur_head_turn(float a[6]) {
    Fov f;
    if (!running() || !projection(f)) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_head.blur_reprojection(f, a);
}

// ---- the boat (docs/VR_SAILING_VIEWS.md): the King of Red Lions (daShip_c), play's ship pointer (mpPlayerPtr[2]).
// Read only while Link rides it (player status 0 SHIP_RIDE): then it exists. Its frame is its actor's position and
// shape_angle (logic only, never blended in place), sampled once a logic step and blended as its model is drawn; its
// geometry (the mast, the figurehead's head, Link's seat) from its models in its own frame, until it holds still
#define kPlayShip GI(0x5B3Cu)
constexpr uint32_t kShipRide = 0x10000;
constexpr uint32_t kShipShapeAngle = 0x328;                    // fopAc_ac_c::shape_angle (x, y, z)
constexpr uint32_t kShipBodyAnm = 0x3B4, kShipHeadAnm = 0x3B8;  // mpBodyAnm, mpHeadAnm (mDoExt_McaMorf)
constexpr uint32_t kMorfModel = 0x90;                          // mDoExt_McaMorf::mpModel
constexpr uint32_t kShipCurMode = 0x635;                       // daShip_c::mCurMode
// daShip_c::mStateFlag (decomp include/d/actor/d_a_ship.h, WWHD_OFFSET 0x644) and its flying bit daSFLG_FLY_e: without
// it, the boat's own step (daShip_c::setYPos 024754D8, from its execute) holds its height between 60 below and 40 above
// the sea every step; with it (its hop), not, and it lands by itself once it is down at the water (the flag cleared)
constexpr uint32_t kShipStateFlag = 0x644, kShipFlyFlag = 0x00000001, kShipLandFlag = 0x00000080;
constexpr int kShipMastJoint = 6, kShipHeadJoint = 8;          // FN_BODY J_FN_MAST, FN_HEAD_H J_FN_ATAMA
BoatFrames g_boat;
BoatMeasure g_boatMeasure;
// the Free Roam Camera (vr_sail_view.h): its zoom and slide, reset each time the view begins; moved each frame by the
// triggers and the right stick (CameraOverride), over the time between the frames' display times
FreeRoamCamera g_freeRoam;
XrTime g_freeRoamShown = 0;
// (2026-11-12, a player's request with a video: "going to the map and exiting will reset the free roam view back to
// default") the Free Roam Camera taken back after a pause of sailing (the map, a menu, a talk: ViewCycle::resume) keeps
// the zoom and slide it had; only a view chosen with the click starts again from its first place
bool g_freeRoamResumed = false;
bool g_freeRoamHeadTurnWas = false;  // (the right stick turned the view about the head last frame: free_roam_head_turn)
uint32_t riding_ship() {
    if (ld32(play() + kPlayPlayerStatus0) & kShipRide) return ld32(play() + kPlayShip);
    return g_ghLinkSession.load() ? ld32(play() + kPlayShip) : 0;  // (Link in a God Hand: the boat is still his)
}
SailState sail_state() {
    SailState s;
    const uint32_t ship = riding_ship();
    s.riding = (ld32(play() + kPlayPlayerStatus0) & kShipRide) != 0 || g_ghLinkSession.load();
    s.godHandLink = g_ghLinkSession.load();
    s.ship = ship && finite(ld_vec(ship + kPos));
    s.shipMode = s.ship ? ld8(ship + kShipCurMode) : 0xFF;
    s.greatSea = boat_view_stage(stage_name());  // (the Great Sea, and the Tower of the Gods)
    s.playCamera = aspect::gameplay_camera();
    s.menu = gfx::display_gamepad_menu_open();
    s.zoomView = subject_zoom_view();
    // (the metronome on in his conducting actions, or their event: gameplay_or_conducting without normal play)
    if (const uint32_t l = g_link.valid ? g_link.link : 0; l && s.riding && aspect::gameplay_or_conducting()) {
        const uint32_t proc = ld32(l + kCurProc);
        s.conducting = !s.playCamera || ((proc == 0x9A || proc == 0x9B) && conducting());
    }
    return s;
}
// Link conducts on the boat in one of its views (conducting_on_boat): the sticks, triggers and hands are the Wind
// Waker's, so nothing of the view's or the Cyclos Hands' takes them
bool boat_view_conducting() { return boat_view_mode(g_view.mode) && conducting_on_boat(sail_state()); }
// a joint's position (world) from a model's joint matrices
bool model_joint_pos(uint32_t model, int joint, Vec3& out) {
    const uint32_t block = model ? ld32(model + kMtxBlock) : 0;
    const uint32_t mtx = block ? ld32(block + kMtxBlockMatrices) : 0;
    if (!mtx || ld16(block + 0x2C) <= joint) return false;
    out = {float(ldf32(mtx + joint * 48 + 12)), float(ldf32(mtx + joint * 48 + 28)), float(ldf32(mtx + joint * 48 + 44))};
    return finite(out);
}
// the mast, the figurehead's head and Link in the boat's own frame: from its body model's base matrix (the frame the
// joints were calculated in, so the two always agree)
bool measure_boat(uint32_t ship, Vec3 linkPos, BoatGeometry& g) {
    const uint32_t bodyAnm = ld32(ship + kShipBodyAnm), headAnm = ld32(ship + kShipHeadAnm);
    const uint32_t body = bodyAnm ? ld32(bodyAnm + kMorfModel) : 0, head = headAnm ? ld32(headAnm + kMorfModel) : 0;
    if (!body || !head) return false;
    float m[12];
    for (int i = 0; i < 12; ++i) m[i] = float(ldf32(body + kModelBaseMtx + i * 4));
    const Vec3 x{m[0], m[4], m[8]}, y{m[1], m[5], m[9]}, z{m[2], m[6], m[10]}, at{m[3], m[7], m[11]};
    auto local = [&](Vec3 w) { const Vec3 d = w - at; return Vec3{dot(x, d), dot(y, d), dot(z, d)}; };
    Vec3 mast, top;
    if (!finite(at) || !model_joint_pos(body, kShipMastJoint, mast) || !model_joint_pos(head, kShipHeadJoint, top) ||
        !finite(linkPos))
        return false;
    g.mast = local(mast);
    g.head = local(top);
    g.seat = local(linkPos);
    return true;
}
// each frame: the boat's frame at a new logic step, its geometry until measured
void update_boat() {
    const uint32_t ship = riding_ship();
    if (!ship) {
        g_boat.reset();
        return;
    }
    const Vec3 pos = ld_vec(ship + kPos);
    if (!finite(pos)) return;
    const uint64_t step = interp::logic_steps();
    if (g_boat.valid && g_boat.ship == ship && g_boat.step == step) return;
    g_boat.sample(ship, step, {pos, int16_t(ld16(ship + kShipShapeAngle)), int16_t(ld16(ship + kShipShapeAngle + 2)),
                               int16_t(ld16(ship + kShipShapeAngle + 4))});
    BoatGeometry g;
    if (g_boatMeasure.kept.measured && g_boatMeasure.ship == ship) return;
    if (!g_link.valid || !measure_boat(ship, g_link.pos, g)) return;
    if (g_boatMeasure.add(ship, g))
        LOG("[vr] boat: measured in its own frame: the mast at %.0f,%.0f,%.0f, the figurehead's head at %.0f,%.0f,%.0f, "
            "Link at %.0f,%.0f,%.0f (units: +x left, +y up, +z the bow)", double(g.mast.x), double(g.mast.y),
            double(g.mast.z), double(g.head.x), double(g.head.y), double(g.head.z), double(g.seat.x), double(g.seat.y),
            double(g.seat.z));
}
// ---- God Hands on the boat (vr_god_hands.h, docs/VR_GOD_HANDS_PLAN.md stage 2): in the Free Roam Camera a hand swung
// through the boat as seen pushes it; the grip with a hand over it takes it, and it follows the hand as seen; let go,
// it goes with the hand's speed, which fades. The boat's own logic runs as always underneath: its position (and turn,
// while held) are written over each frame only while held or drifting. While the boat is held or drifts the Free Roam
// Camera stays where it was (it follows the boat otherwise, which would drag the view along with the boat), then
// eases back to following it. Each frame in the Free Roam view's pass (god_hands_boat)
std::mutex g_ghMu;
god_hands::WorldGrab g_ghGrab;
// the boat picked up as Link is (the owner, 2026-11-23: "the boat when we pick it up in God mode It doesn't get picked up
// the same way link does and it doesn't get thrown either. Also when we pick up the boat and link, link should stay on
// the boat not fall off"): pulled into the hand's hold (g_ghBoatDraw), held there, thrown with the hand's peak speed
// into a flight under gravity down to the water (g_ghBoatFlight), then gliding on (g_ghDrift). Link on it when taken
// rides with it, at his place on its deck, until it is down on the water again (g_ghBoatRide)
god_hands::DrawIn g_ghBoatDraw;
god_hands::Flight g_ghBoatFlight;
bool g_ghBoatRide = false;
Vec3 g_ghRideLocal, g_ghRideTarget;  // his place on the deck (the boat's frame), and in the world now
float g_ghRideYaw0 = 0, g_ghRideShip0 = 0, g_ghRideYaw = 0;  // his and the boat's yaw when taken, his now (radians)
constexpr float kGhBoatLiftOff = 120.0f;  // (units) taken: lifted this far off the water at once
constexpr float kGhBoatHoldOut = 180.0f;  // (units) held this much further out from the hand than Link (it is larger)
// each God Hand on something or holding it (the camera's pass): the handheld GamePad not taken by that hand meanwhile
std::atomic<bool> g_ghHandBusy[2] = {false, false};
// each hand's targeting (vr_god_hands.h Targeter: idle, acquiring, locked, switching, lost, interacting), its last drawn
// ray (shown thinning out while its target is lost), and a target the world was found in the way of (skipped a moment:
// the line check runs for the chosen target only, so without this the choice went back and forth)
god_hands::Targeter g_ghTarget[2];
LaserView g_ghLastRay[2];
uint32_t g_ghBlockedId[2] = {0, 0};
int64_t g_ghBlockedUntil[2] = {0, 0};
constexpr int64_t kGhBlockedNs = 300000000LL;
constexpr float kGhRayStart = 0.5f;  // (metres at the Free Roam view's scale) the ray judged from this far out (ray_seen_over)
// (development, off in play: WWHD_GH_TARGET_LOG=1) every targeting change: the state, the target, its fit, the latency
bool gh_target_log() {
    static const bool on = [] { const char* e = std::getenv("WWHD_GH_TARGET_LOG"); return e && *e == '1'; }();
    return on;
}
god_hands::Drift g_ghDrift;
float g_ghWaterY = 0;         // the boat's height when taken (the water)
bool g_ghCamHold = false;     // the Free Roam Camera held where it was
float g_ghCamEase = 1;        // 0..1: back to following the boat after a hold
Vec3 g_ghCamAt;
// the God Hands' zoom (the owner, 2026-11-23: "When God hands are on in 3rd person views let the triggers zoom in and
// out the camera, when you turn off God hands the zoom resets"): units the camera is moved along its line to what it
// looks at (out positive), on top of where it would be; set from the triggers at each pad read (update_god_hands),
// used by the camera's pass; 0 again once they are off. Its limits from the camera's pass (the view's own)
std::atomic<float> g_ghZoom{0.0f}, g_ghZoomMin{-1.0e9f}, g_ghZoomMax{1.0e9f};
// (the owner, 2026-11-23: "When God mode turns off the triggers go back to their old mapping") they do, each once it has
// been let go: a trigger still held as the God Hands go off (zooming) doesn't become R, or the Free Roam Camera's own
// zoom, mid-pull
std::atomic<bool> g_ghTriggerWait[2] = {false, false};
constexpr float kGhZoomDeadZone = 0.15f;  // (a trigger's travel before it zooms)
constexpr float kGhZoomPerSecond = 600.0f;  // (units a second at a full pull: the Free Roam Camera's own, kFreeRoam.zoomPerSecond)
constexpr float kGhThirdNearest = 60.0f;    // (units) third person: the camera no nearer what it looks at than this
constexpr float kGhThirdFarthest = 2000.0f; // (units) and no farther out than this beyond where it is
float g_ghCamHeading = 0;
XrTime g_ghLastTime = 0;
bool g_ghGripWas[2] = {};
god_hands::HeldGrip g_ghHeld[2];  // each hand's grip for taking: pressed, then held onto a target (god_hands::HeldGrip)
float g_ghPushCooldown[2] = {};
// each hand's last world positions and their display times (the release speed: an average over them, never one frame)
struct GhTrail {
    Vec3 at[8], tracking[8];
    XrTime when[8] = {};
    int n = 0, head = 0;
    void add(Vec3 w, Vec3 t, XrTime time) { at[head] = w, tracking[head] = t, when[head] = time, head = (head + 1) % 8, n = std::min(n + 1, 8); }
    void clear() { n = head = 0; }
    // the average velocity over the last span (world units, and tracking metres, per second)
    bool velocity(Vec3& world, float& metresPerSecond) const {
        if (n < 3) return false;
        const int newest = (head + 7) % 8, oldest = (head + 8 - std::min(n, 6)) % 8;
        const float dt = float(double(when[newest] - when[oldest]) * 1e-9);
        if (!(dt > 1e-3f)) return false;
        world = (at[newest] - at[oldest]) * (1.0f / dt);
        metresPerSecond = length(tracking[newest] - tracking[oldest]) / dt;
        return true;
    }
    // the fastest the hand moved between two of its last places (world units a second; a throw's speed: the hand slows
    // just before it lets go)
    bool peak_velocity(Vec3& out) const {
        if (n < 3) return false;
        float best = -1;
        // (over spans of three places, about 33 ms: one frame's span counted the hand's jitter as speed, and every
        // release, a gentle one too, went at the cap, 2026-11-22)
        for (int k = 0; k + 3 < std::min(n, 8); ++k) {
            const int a = (head + 7 - k) % 8, b = (head + 4 - k) % 8;
            const float dt = float(double(when[a] - when[b]) * 1e-9);
            if (!(dt > 1e-3f)) continue;
            const Vec3 v = (at[a] - at[b]) * (1.0f / dt);
            if (length(v) > best) best = length(v), out = v;
        }
        return best >= 0;
    }
    // the real hand's velocity (headset space, metres per second) over the same span (a throwing motion)
    bool tracking_velocity(Vec3& v) const {
        if (n < 3) return false;
        const int newest = (head + 7) % 8, oldest = (head + 8 - std::min(n, 6)) % 8;
        const float dt = float(double(when[newest] - when[oldest]) * 1e-9);
        if (!(dt > 1e-3f)) return false;
        v = (tracking[newest] - tracking[oldest]) * (1.0f / dt);
        return true;
    }
} g_ghTrail[2];
// Link in a God Hand (stage 4): taken off the boat by his own jump off it (procShipGetOff_init, called in his
// execute: link_executed), then held under the hand as seen (his position written each frame, his speed zeroed after
// each step so his fall doesn't build up); let go, he goes with the hand's speed in the game's units and his own fall
// carries on: onto the boat he lands back in his seat (the game's checkJumpRideShip), into the sea he swims
god_hands::WorldGrab g_ghLink;
bool g_ghLinkGetOff = false;        // his jump off the boat asked for (done in his execute)
Vec3 g_ghLinkTarget;                // where he is held (his position)
god_hands::DrawIn g_ghLinkDraw;     // drawn into the palm while held (his centre, world)
float g_ghLinkWaterY = 0;           // the water's height when he was taken (his hold stays over it)
// the boat held where it was while Link is in their care (the headset, 2026-11-22: "the camera keeps moving when the
// character gets picked up": the camera was held still, but the boat rode 150 units up once he was off it)
bool g_ghShipHold = false;
Vec3 g_ghShipHoldPos;
int16_t g_ghShipHoldYaw = 0;
// a character in the God Hands' care, from capture to landing (vr_god_hands.h CaptureLifecycle; under g_ghMu), and its
// state for the pad read's checks (the toggle, the view's click: God Mode isn't left while he's in their care)
god_hands::CaptureLifecycle g_ghLife;
std::atomic<int> g_ghLifeState{0};
void gh_life_changed(const char* why) {
    const int s = int(g_ghLife.state);
    if (g_ghLifeState.exchange(s) != s) LOG("[vr god hands] %s (%s)", god_hands::god_state_name(g_ghLife.state), why);
}
bool gh_may_exit() {
    const auto s = god_hands::GodState(g_ghLifeState.load());
    return !(s >= god_hands::GodState::Captured && s <= god_hands::GodState::Landing);
}
// the palms' rays (god_hands::palm_dir): the one drawn (the aiming laser has one beam). Handed to update_laser (the
// frame's pass and the pad reads) without a lock: written into the copy not being read, then that copy's index
// published; shown while fresh
LaserView g_ghRayBuf[2], g_ghRay2Buf[2];  // (the second: the other palm's ray, the same index)
std::atomic<int> g_ghRayIdx{0};
std::atomic<int64_t> g_ghRayAtNs{0};
int64_t gh_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
// a value handed from one pass to another without a lock (written into the copy not being read, then published)
template <class T> struct GhHandoff {
    T buf[2];
    std::atomic<int> idx{0};
    std::atomic<int64_t> when{0};
    void put(const T& v) {
        const int next = 1 - idx.load(std::memory_order_relaxed);
        buf[next] = v;
        idx.store(next, std::memory_order_release);
        when.store(gh_now_ns(), std::memory_order_release);
    }
    T get() const { return buf[idx.load(std::memory_order_acquire)]; }
    int64_t at() const { return when.load(std::memory_order_acquire); }
};
// the world's line checks between each palm and what its ray is on (god_hands_boat asks, Link's logic checks once a
// step: god_hands_line_checks; a target behind the world isn't taken)
struct GhLineRequest {
    bool active[2] = {};
    Vec3 from[2], to[2];
};
struct GhLineResult {
    bool blocked[2] = {};
    Vec3 hit[2];
    Vec3 to[2];  // (the target it was checked against: a result counts only for the target the ray is on now)
};
// Link's body collider (daPy_lk_c::mCyl, dCcD_Cyl; its cM3dGCyl at +0x118: the base +0, radius +0xC, height +0x10, as
// the game's SetC 020182E0, SetR 020184DC and SetH 02018428 write them): the God Hands target his actual hitbox
constexpr uint32_t kLinkCylShape = 0x765C + 0x118, kCylRadius = 0xC, kCylHeight = 0x10;
// the game's own effects, shown at a capture, a release and a landing (common to every stage: editor/demo_names.cpp),
// made in Link's logic (god_hands_link_step: the game's emitter manager) from what the frame asked for
constexpr uint16_t kFxCapture = 0x0010, kFxRelease = 0x0016, kFxLandGround = 0x0014, kFxLandWater = 0x003D;
struct GhFx { uint16_t id = 0; Vec3 at; };
GhFx g_ghFx[4];
int g_ghFxN = 0;
void gh_fx(uint16_t id, Vec3 at) { if (g_ghFxN < 4 && finite(at)) g_ghFx[g_ghFxN++] = {id, at}; }
// his tilt with the hand while held (shape_angle x and z), put back at the release
constexpr uint32_t kShapeAngleX = 0x328, kShapeAngleZ = 0x32C;
float g_ghLinkTiltX = 0, g_ghLinkTiltZ = 0;
bool g_ghLinkTilted = false;
float g_ghLostTime[2] = {};    // (a hand holding Link untracked this long: he is let go at kGhLostRelease)
float g_ghPendingPress[2] = {};  // (a grip pressed on Link before the world check of that target came back)
GhHandoff<GhLineRequest> g_ghLineReq;
GhHandoff<GhLineResult> g_ghLineRes;
float g_ghLinkYaw = 0;
bool g_ghLinkThrow = false;         // his speed on release, given in his execute
Vec3 g_ghLinkThrowV;                // (units/s)
std::chrono::steady_clock::time_point g_ghLinkReleased;
constexpr float kGhLinkRadius = 70.0f, kGhLinkCentreUp = 55.0f;
constexpr float kGhLinkThrowBoost = 1.5f;  // a released Link's speed over the hand's as seen at his distance
constexpr float kGhHoldAboveWater = 60.0f;  // (units) a held Link's feet at least this over the water
constexpr float kGhLinkLiftOff = 150.0f;  // (units) taken: lifted this far off the boat at once (out of the water)
constexpr float kGhLinkSession = 2.5f;  // s after the release: sailing's views carry on that long, or until he lands on the boat
constexpr uint32_t kStepsPerSecond = 30;  // (the game's logic steps: speeds are per step)
// objects at sea in a God Hand (stage 5): the whitelist's things (vr_god_hands.h kGrabbables) found in the game's
// actor list only when a grip is pressed, held under the hand as seen, and thrown with a flight of the mod's own
// (Flight: down to where it was picked up, then its own logic again). While held or flying it is checked against the
// actor list each frame: gone (a bomb burst), it is let go
constexpr float kGhGrabMarginObj = 0.05f;  // (radians) beyond a thing's outline as seen
const uint32_t kGhActorQueue = GD(0x101F3328);  // g_fopAcTg_Queue: the game's actor list (as mods/story_notebook.cpp)
god_hands::WorldGrab g_ghObj;
uint32_t g_ghObjActor = 0;
float g_ghObjRadius = 0, g_ghObjFloor = 0;
god_hands::Flight g_ghFlight;
uint32_t g_ghFlightActor = 0;
bool gh_actor_live(uint32_t actor) {
    uint32_t n = ld32(kGhActorQueue);
    for (int k = 0; n && k < 2048; k++, n = ld32(n + 8)) {
        if (n < 0x10000000 || n >= 0x50000000) break;
        if (ld32(n + 0xC) == actor) return true;
    }
    return false;
}
// the whitelisted thing the hand is over as seen (the nearest to its line), 0 none
uint32_t gh_find_object(Vec3 eye, Vec3 hand, float& radius) {
    uint32_t best = 0;
    float bestAngle = 1e9f;
    uint32_t n = ld32(kGhActorQueue);
    for (int k = 0; n && k < 2048; k++, n = ld32(n + 8)) {
        if (n < 0x10000000 || n >= 0x50000000) break;
        const uint32_t a = ld32(n + 0xC);
        if (a < 0x10000000 || a >= 0x50000000) continue;
        const god_hands::Grabbable* g = god_hands::grabbable(int16_t(ld16(a + kActorName)));
        if (!g) continue;
        const Vec3 p = ld_vec(a + kPos) + Vec3{0, g->radius * 0.5f, 0};
        if (!finite(p) || length(p - eye) > 4000.0f) continue;
        const float angle = god_hands::seen_angle(eye, hand, p);
        if (angle <= god_hands::seen_radius(eye, p, g->radius) + kGhGrabMarginObj && angle < bestAngle)
            best = a, bestAngle = angle, radius = g->radius;
    }
    return best;
}
// the whitelisted thing a palm's ray points at (the nearest to the ray), 0 none (only on a grip's press: the actor list)
// the grabbable things near (the targeting's candidates, god_hands_boat): the actor list (up to 2048) walked at most every
// kGhObjScanNs, not every frame; each frame only these few are judged against the rays. A thing's liveness is checked
// again at the grip (gh_actor_live)
struct GhObjNear { uint32_t actor; float radius; };
constexpr int kGhObjMax = 24;
GhObjNear g_ghObjNear[kGhObjMax];
int g_ghObjNearN = 0;
int64_t g_ghObjScanAt = 0;
constexpr int64_t kGhObjScanNs = 100000000LL;
void gh_scan_objects(Vec3 eye, float within) {
    const int64_t now = gh_now_ns();
    if (now - g_ghObjScanAt < kGhObjScanNs) return;
    g_ghObjScanAt = now;
    g_ghObjNearN = 0;
    uint32_t n = ld32(kGhActorQueue);
    for (int k = 0; n && k < 2048 && g_ghObjNearN < kGhObjMax; k++, n = ld32(n + 8)) {
        if (n < 0x10000000 || n >= 0x50000000) break;
        const uint32_t a = ld32(n + 0xC);
        if (a < 0x10000000 || a >= 0x50000000) continue;
        const god_hands::Grabbable* g = god_hands::grabbable(int16_t(ld16(a + kActorName)));
        if (!g) continue;
        const Vec3 p = ld_vec(a + kPos);
        if (!finite(p) || length(p - eye) > within) continue;
        g_ghObjNear[g_ghObjNearN++] = {a, g->radius};
    }
}
constexpr float kGhBoatRadius = 220.0f;      // (units) the boat as a target: about its length's half
constexpr float kGhBoatCentreUp = 60.0f;     // its centre above its position (the deck)
constexpr float kGhGrabMargin = 0.06f;       // (radians) beyond its outline as seen: still close enough to take
// (m/s) the hand at least this fast to push (0.75 since 2026-11-26 with the slap's speed, 0.8 before: a 0.78 m/s slap
// across the boat was never judged)
constexpr float kGhPushSpeed = 0.75f;
constexpr float kGhMaxSpeed = 2500.0f;       // (units/s) the fastest push or throw
constexpr float kGhRayMiss = 2000.0f;        // (units) the palm's ray pointing at nothing: its length
constexpr float kGhBlockMargin = 20.0f;      // (units) a hit nearer than the target by this: the world in the way
constexpr float kGhCylMargin = 15.0f, kGhCylMarginPerUnit = 0.03f;  // (units, units per unit away) his collider widened
constexpr float kGhCylTight = 5.0f, kGhCylTightPerUnit = 0.01f;     // (his body itself: taken over the boat)
constexpr float kGhSeenMarginLink = 0.03f;   // (units per unit away) Link's outline as seen widened by this
constexpr float kGhBoatMargin = 0.12f;       // (radians) beyond the boat's outline as seen from the palm
constexpr float kGhCheckSame = 40.0f;        // (units) a world check's target this near the ray's: the same target
constexpr float kGhLostRelease = 0.5f;       // (s) the hand holding Link untracked this long: he is let go
constexpr float kGhPendingPress = 0.2f;      // (s) a grip on Link kept while the world check of him comes back
void god_hands_reset(const char* why) {
    std::lock_guard<std::mutex> lock(g_ghMu);
    if (g_ghGrab.held || g_ghDrift.active() || g_ghCamHold)
        LOG("[vr god hands] the boat let go (%s)", why);
    const bool boatUp = g_ghGrab.held || g_ghBoatFlight.active;
    g_ghGrab = {};
    g_ghDrift = {};
    // (the boat in a hand or in flight: put down on the water where it is, Link with it; never left in the air)
    if (boatUp) {
        if (const uint32_t pl = play(); pl)
            if (const uint32_t sh = ld32(pl + kPlayShip); sh && finite(ld_vec(sh + kPos))) {
                const Vec3 p = ld_vec(sh + kPos);
                st_vec(sh + kPos, Vec3{p.x, g_ghWaterY, p.z});
                LOG("[vr god hands] the boat put down on the water (%s)", why);
            }
    }
    g_ghBoatFlight = {};
    g_ghBoatDraw = {};
    g_ghBoatRide = false;
    if (g_ghObj.held && g_ghObjActor && gh_actor_live(g_ghObjActor)) {  // (let go: it falls back down)
        g_ghFlight.start(ld_vec(g_ghObjActor + kPos), {}, g_ghObjFloor);
        g_ghFlightActor = g_ghObjActor;
    }
    g_ghObj = {};
    g_ghObjActor = 0;
    // a thing still in flight (or just let go): put down at once where it would land (never left in the air: its own
    // logic doesn't move a thing at rest)
    if (g_ghFlight.active && g_ghFlightActor && gh_actor_live(g_ghFlightActor))
        st_vec(g_ghFlightActor + kPos, Vec3{g_ghFlight.pos.x, g_ghFlight.floorY, g_ghFlight.pos.z});
    g_ghFlight = {};
    g_ghFlightActor = 0;
    if (g_ghLink.held) {  // (let go where he is: his own fall carries on; his landing is still awaited)
        g_ghLink = {};
        g_ghLife.release();
        gh_life_changed("let go: the Cyclos Hands hidden");
        g_ghLinkThrowV = {};
        g_ghLinkThrow = true;
        g_ghLinkReleased = std::chrono::steady_clock::now();
    }
    g_ghCamHold = false;
    g_ghCamEase = 1;
    g_ghTrail[0].clear(), g_ghTrail[1].clear();
}
// the Free Roam Camera's place: as it follows the boat (at, heading), or held while the boat is held or drifts, easing
// back afterwards
// (2026-11-26) its height follows the boat's exactly with the hands on, as the Free Roam Camera's without them (the
// owner: "just made god hand camera for boat height tracking the same as in free roam", after a height lock and, before
// it, smoothing and averaging rules: docs/VR_GOD_HANDS_PLAN.md)
void god_hands_camera(Vec3& at, float& heading) {
    std::lock_guard<std::mutex> lock(g_ghMu);
    if (g_ghCamHold) {
        at = g_ghCamAt, heading = g_ghCamHeading;
    } else if (g_ghCamEase < 1) {
        at = lerp(g_ghCamAt, at, g_ghCamEase);
        heading = blend_heading(g_ghCamHeading, heading, g_ghCamEase);
    }
}
// the God Hands' view of the world: the headset's space to the game's world and back, for the boat's Free Roam Camera
// (its boat-view mapping) or third person (the game's camera turned by the head, the head's place not moving it: the
// hands placed from the head as the view is; asked for 2026-11-22: "add god hands to 3rd person view too")
struct GhView {
    bool third = false;
    WorldMapping map;       // (the Free Roam Camera)
    Quat rot;               // (third person: the game camera's turn on the headset's space)
    Vec3 eye, head;         // (third person: the camera's place in the world, the head's in the headset's space)
    float unitsPerMetre = 100;
};
Vec3 to_game_point(const GhView& g, Vec3 p) {
    return g.third ? g.eye + rotate(g.rot, p - g.head) * g.unitsPerMetre : to_game_point(g.map, p);
}
Vec3 to_game_dir(const GhView& g, Vec3 d) { return g.third ? rotate(g.rot, d) : to_game_dir(g.map, d); }
Vec3 to_xr_point(const GhView& g, Vec3 w) {
    return g.third ? g.head + rotate(conjugate(g.rot), (w - g.eye) * (1.0f / std::max(g.unitsPerMetre, 1.0f))) : to_xr_point(g.map, w);
}
// `camAt`: the camera's point before the hands' zoom (g_ghCamAt, held still while they hold or push the boat, is that
// point: the zoom is added to it afterwards; held with the zoom in it, the zoom went on twice, 2026-11-26: the camera
// jumped up 389 units at a take with the zoom at +608, or down towards the boat zoomed in)
void god_hands_boat(const Config& c, const xr::Views& v, const GhView& m, Vec3 at, float heading, Vec3 camAt) {
    const god_hands::GodHandsConfig gc = god_hands_config(c);
    const uint32_t ship = riding_ship();
    std::lock_guard<std::mutex> lock(g_ghMu);
    const float dt = g_ghLastTime && v.time > g_ghLastTime ? std::min(float(double(v.time - g_ghLastTime) * 1e-9), 0.1f) : 0.0f;
    const bool newFrame = v.time != g_ghLastTime;
    g_ghLastTime = v.time;
    static bool ghOnWas = false;
    if (gc.enabled && (!g_ghOn.load() || boat_view_conducting())) {
        // off (or the hands play the Wind Waker): no grabs; the grips followed still; no targets (none kept to flash back when they are turned on again)
        for (int h = 0; h < 2; ++h) g_ghGripWas[h] = g_hhGrip[h].closed, g_ghTarget[h] = {}, g_ghLastRay[h] = {}, g_ghHeld[h] = {};
        ghOnWas = false;
        return;
    }
    if (!ghOnWas) {
        // just turned on: the grips that turned them on are held now, and are no grab (each is let go first). The
        // toggle's second press comes between two frames, so the off branch above never saw it
        ghOnWas = true;
        for (int h = 0; h < 2; ++h) g_ghGripWas[h] = true;
        LOG("[vr god hands] on: the grips that turned them on are let go before they grab");
    }
    if (!gc.enabled || !g_input.valid || !newFrame) return;
    const Vec3 eye = to_game_point(m, v.head.position);
    // the boat: only while Link rides it (in third person on land there is none: Link and the things only)
    const bool haveShip = ship && finite(ld_vec(ship + kPos));
    // (diagnostics, the camera audit) the camera's height changing more than 15 units within a second while the God
    // Hands are on: by how much, and why (held still, easing back to the boat, or following the boat)
    {
        static float lastY = at.y;
        static auto since = std::chrono::steady_clock::now();
        // (not called for 2 s or more, a pause, another view: the last reading is stale, begun again; it had reported
        // the height "moved" from a session a minute before, 2026-11-26)
        if (std::chrono::steady_clock::now() - since > std::chrono::seconds(2)) {
            lastY = at.y;
            since = std::chrono::steady_clock::now();
        } else if (std::chrono::steady_clock::now() - since > std::chrono::seconds(1)) {
            if (std::fabs(at.y - lastY) > 15.0f)
                LOG("[vr god hands] the camera's height moved %+.0f units in a second (%s; the boat at %.0f, zoom %.0f)",
                    double(at.y - lastY), g_ghCamHold ? "held still" : g_ghCamEase < 1 ? "easing back to the boat" : "following the boat",
                    double(haveShip ? ld_vec(ship + kPos).y : 0.0f), double(g_freeRoam.distance));
            lastY = at.y;
            since = std::chrono::steady_clock::now();
        }
    }
    if (!finite(eye)) return;
    const Vec3 shipPos = haveShip ? ld_vec(ship + kPos) : eye - Vec3{0, 100000.0f, 0};  // (no boat: far out of reach)
    const Vec3 centre = shipPos + Vec3{0, kGhBoatCentreUp, 0};
    const float shipYaw = haveShip ? s16_to_radians(int16_t(ld16(ship + kShipShapeAngle + 2))) : 0.0f;
    const uint32_t link = g_link.link && g_link.valid ? g_link.link : 0;
    const Vec3 linkPos = link ? ld_vec(link + kPos) : Vec3{};
    const bool linkOk = link && finite(linkPos);
    const Vec3 linkCentre = linkPos + Vec3{0, kGhLinkCentreUp, 0};
    // his body collider: its base, radius and height as the game keeps them (believed within sane sizes)
    const Vec3 linkCylBase = link ? ld_vec(link + kLinkCylShape) : Vec3{};
    const float linkCylR = link ? ldf32(link + kLinkCylShape + kCylRadius) : 0.0f;
    const float linkCylH = link ? ldf32(link + kLinkCylShape + kCylHeight) : 0.0f;
    const bool linkCylOk = linkOk && god_hands::sane_cylinder(linkCylBase, linkCylR, linkCylH);
    const Vec3 linkMiddle = linkCylOk ? linkCylBase + Vec3{0, linkCylH * 0.5f, 0} : linkCentre;
    {
        static bool cylLogged = false;
        if (linkOk && !cylLogged) {
            cylLogged = true;
            LOG("[vr god hands] Link's body collider: %s (radius %.0f, height %.0f)", linkCylOk ? "read" : "not believable, the round fallback",
                double(linkCylR), double(linkCylH));
        }
    }
    // (Link's session, sailing's views kept while he is in the God Hands' care, ends only at his landing:
    // god_hands_link_step, CaptureLifecycle; it ended 2.5 s after a release before, in the air or not)
    auto buzz = [&](int h, float amp, float secs) {
        if (c.gamepadHaptics) session().haptic(h, amp, secs);
    };
    // ---- the hands at their controllers (they don't stretch out: "reach" is how far away a God Hand can grab from, the
    // owner, 2026-11-22), and the palm's ray (the yellow glow) picking what the grip takes, within that grab distance
    // (vr.godHands.reachLeft/Right, metres at the Free Roam view's scale) and not through the world
    struct Proj {
        bool on = false;     // tracked
        Vec3 world;          // the finger's ray's start in the world (the God Hand's index fingertip)
        Vec3 dir;            // the finger's ray (world)
        Vec3 tip;            // its start in the headset's space (the ray drawn from it)
        bool pointing = false;  // the hand turned forward, pointing (only then a ray)
        float reach = 0;     // the grab distance (game units)
        bool checked = false;  // the world between the palm and this target checked (clear unless blocked)
        bool blocked = false;  // the world between the palm and its target
        Vec3 blockedAt;
    } proj[2];
    enum class On { None, Link, Boat, Object };
    On on[2] = {On::None, On::None};
    Vec3 onAt[2];
    uint32_t onObj[2] = {0, 0};
    float onRadius[2] = {0, 0};
    {
        // (the owner's targeting spec, 2026-11-25: vr_god_hands.h Targeter) each hand's candidates as its ray sees them:
        // Link (his body collider), the boat, the grabbable things near; each hand's targeter picks, holds and switches;
        // the world in the way (the game's own line check, for the target chosen) and the hands' exclusions decide too
        const GhLineResult lr = g_ghLineRes.get();
        const bool lrFresh = gh_now_ns() - g_ghLineRes.at() < 200000000LL;
        const int64_t nowNs = gh_now_ns();
        GhLineRequest req;
        const float linkBodyR = linkCylOk ? std::max(linkCylR, linkCylH * 0.5f) : kGhLinkRadius;
        gh_scan_objects(eye, std::max(gc.reachMax[0], gc.reachMax[1]) * m.unitsPerMetre + 500.0f);
        constexpr int kMaxCand = 2 + kGhObjMax;
        god_hands::TargetCandidate cand[2][kMaxCand];
        struct Where { Vec3 at; float radius; };
        Where where[2][kMaxCand];
        int nc[2] = {0, 0};
        bool interacting[2];
        uint32_t heldId[2];
        for (int h = 0; h < 2; ++h) {
            interacting[h] = (g_ghLink.held && g_ghLink.hand == h) || (g_ghGrab.held && g_ghGrab.hand == h) ||
                             (g_ghObj.held && g_ghObj.hand == h);
            heldId[h] = !interacting[h] ? 0u : g_ghLink.held && g_ghLink.hand == h ? god_hands::kTargetLink
                                              : g_ghGrab.held && g_ghGrab.hand == h ? god_hands::kTargetBoat : g_ghObjActor;
        }
        for (int h = 0; h < 2; ++h) {
            const auto& hand = g_input.hand[h];
            if (!hand.active || hand.held) continue;
            Proj& p = proj[h];
            p.on = true;
            // the finger's ray (the owner, 2026-11-22: "they should cast from your finger and only cast out when you rotate
            // your hand forward and point"): from the God Hand's index fingertip, along the pointing finger
            // (tilted down from the line through the fist by vr.godHands.rayPitch, 2026-11-26: "You have to angle your hand
            // slightly down to highlight them"; the controller's own pointer is 60 degrees below that line on PS VR2)
            const Vec3 fingerT = god_hands::finger_dir(g_hhRealGrip[h].orientation, gc.rayPitch);
            p.tip = god_hands::index_tip(g_hhRealGrip[h], h ? 1 : -1, gc);
            p.world = to_game_point(m, p.tip);
            p.dir = normalize(to_game_dir(m, fingerT));
            p.reach = gc.reachMax[h ? 1 : 0] * m.unitsPerMetre;
            // pointing (the rule that selected in the 21:02 log), never from a hand in the GamePad's grab zones (at the
            // holster, the side or the lap: g_hhInZone, the holster's own zones; its ray made the hand "busy" and the
            // GamePad's grip took the boat). Not pointing, holding something or holding the GamePad: no candidates
            p.pointing = !g_hhInZone[h].load() && god_hands::pointing(fingerT, rotate(v.head.orientation, {0, 0, -1}));
            if (!p.pointing || interacting[h] || g_hh.hand() == h) continue;
            // the world found in the way of this hand's chosen target (its line check): that target skipped a moment
            if (lrFresh && lr.blocked[h] && g_ghTarget[h].id) {
                p.blocked = true;
                p.blockedAt = lr.hit[h];
            }
            const float slack = length(p.world - eye) + 50.0f;  // (the hand's offset from the eye: the cheap test's give)
            auto add = [&](uint32_t id, Vec3 at, float radius) {
                if (nc[h] >= kMaxCand || !finite(at)) return;
                // (cheap first: well off the ray's line, or past the grab distance, it can't be on it as seen)
                const Vec3 d = at - p.world;
                const float side = length(cross(d, p.dir)), dist = length(at - eye);
                if (length(d) - radius > p.reach || side > radius + 0.4f * dist + slack) return;
                god_hands::TargetCandidate c;
                c.id = id;
                float along = 0;
                // (judged from kGhRayStart out: up close the hand itself is seen in front of the boat, and the ray's first
                // centimetres took it wherever the finger pointed)
                god_hands::ray_seen_over(eye, p.world, p.dir, p.reach, at, radius, along, &c.seen, kGhRayStart * m.unitsPerMetre);
                c.distance = dist;
                // (a line check's hit nearer than the target by its size and a margin: the world in the way; a hit on
                // the target itself is reaching it, the boat's centre being inside its own hull)
                const bool checkedHere = lrFresh && length(lr.to[h] - at) < kGhCheckSame;
                if (checkedHere && lr.blocked[h] && length(lr.hit[h] - p.world) < length(at - p.world) - radius - kGhBlockMargin)
                    g_ghBlockedId[h] = id, g_ghBlockedUntil[h] = nowNs + kGhBlockedNs;
                c.valid = !(g_ghBlockedId[h] == id && nowNs < g_ghBlockedUntil[h]);
                cand[h][nc[h]] = c;
                where[h][nc[h]] = {at, radius};
                ++nc[h];
            };
            if (linkOk) add(god_hands::kTargetLink, linkMiddle, linkBodyR);
            if (haveShip) add(god_hands::kTargetBoat, centre, kGhBoatRadius);
            for (int i = 0; i < g_ghObjNearN; ++i) {
                const GhObjNear& o = g_ghObjNear[i];
                add(o.actor, ld_vec(o.actor + kPos) + Vec3{0, o.radius * 0.5f, 0}, o.radius);
            }
        }
        // the two hands' choices (one target a hand at a time: the other hand takes its next best; nor one the other
        // hand holds), then each hand's step
        int best[2];
        const god_hands::TargetCandidate* cp[2] = {cand[0], cand[1]};
        const uint32_t exclude[2] = {heldId[1], heldId[0]};
        for (int h = 0; h < 2; ++h) g_ghTarget[h].cfg = gc.targeting;
        god_hands::choose_both(g_ghTarget, cp, nc, exclude, best);
        for (int h = 0; h < 2; ++h) {
            god_hands::Targeter& t = g_ghTarget[h];
            const god_hands::TargetState before = t.state;
            const uint32_t idBefore = t.id;
            const float latency = t.since;
            t.step(cand[h], nc[h], best[h], dt, interacting[h], heldId[h]);
            int at = -1;
            for (int i = 0; i < nc[h]; ++i)
                if (t.id && cand[h][i].id == t.id) at = i;
            if (t.locked() && at >= 0) {
                const uint32_t id = t.id;
                on[h] = id == god_hands::kTargetLink ? On::Link : id == god_hands::kTargetBoat ? On::Boat : On::Object;
                onAt[h] = where[h][at].at;
                onRadius[h] = where[h][at].radius;
                if (on[h] == On::Object) onObj[h] = id;
            }
            if (gh_target_log() && (t.state != before || t.id != idBefore)) {
                const god_hands::TargetFit f = at >= 0 ? god_hands::target_fit(cand[h][at], t.cfg, false) : god_hands::TargetFit{};
                LOG("[vr god hands target] %s hand: %s -> %s, target %s (%u candidates; on it %.2f of its outline %.2f "
                    "degrees, tier %d, %.0f units away; %.0f ms in the state before)", h ? "right" : "left",
                    god_hands::target_state_name(before), god_hands::target_state_name(t.state),
                    t.id == god_hands::kTargetLink ? "Link" : t.id == god_hands::kTargetBoat ? "the boat" : t.id ? "a thing" : "none",
                    unsigned(nc[h]), at >= 0 ? double(cand[h][at].seen.angle / std::max(cand[h][at].seen.outline, 1e-6f)) : 0.0,
                    at >= 0 ? double(cand[h][at].seen.outline * 180.0f / kPi) : 0.0, f.tier,
                    at >= 0 ? double(cand[h][at].distance) : 0.0, double(latency) * 1000.0);
            }
            // the world in the way (the game's own line check, once a step from Link's logic: god_hands_line_checks),
            // for the target this hand is on; a result counts for the target it was made for
            Proj& p = proj[h];
            p.checked = false;
            if (on[h] != On::None) {
                req.active[h] = true;
                req.from[h] = p.world;
                req.to[h] = onAt[h];
                p.checked = lrFresh && length(lr.to[h] - onAt[h]) < kGhCheckSame;
                p.blocked = false;
            }
        }
        g_ghLineReq.put(req);
    }
    // targeting Link (either hand on him): the lifecycle's GOD_TARGETING, and a light buzz as a hand comes onto him
    {
        static On onWas[2] = {On::None, On::None};
        bool onLink = false;
        for (int h = 0; h < 2; ++h)
            g_ghHandBusy[h] = on[h] != On::None || (g_ghGrab.held && g_ghGrab.hand == h) || (g_ghLink.held && g_ghLink.hand == h);
        for (int h = 0; h < 2; ++h) {
            if (on[h] == On::Link && onWas[h] != On::Link && !g_ghLink.held) buzz(h, 0.12f, 0.02f);
            onWas[h] = on[h];
            onLink = onLink || on[h] == On::Link;
        }
        g_ghLife.target(onLink && !g_ghLink.held);
        gh_life_changed(onLink ? "a Cyclos Hand on Link" : "no hand on Link");
    }
    for (int h = 0; h < 2; ++h) {
        const auto& hand = g_input.hand[h];
        g_ghPushCooldown[h] = std::max(0.0f, g_ghPushCooldown[h] - dt);
        // (not the hand holding the GamePad, nor one reaching or pulling it out at a shoulder)
        const bool grip = g_hhGrip[h].closed && g_hh.hand() != h;
        const bool press = grip && !g_ghGripWas[h];
        g_ghGripWas[h] = grip;
        // (2026-11-25, "holding grip when link or the boat is selected doesn't pull them into your hand") a grip pressed
        // takes the locked target then or while it is still held (god_hands::HeldGrip; not the toggle's grips)
        g_ghHeld[h].step(grip, press);
        const bool take = g_ghHeld[h].takes();
        if (!proj[h].on) {
            g_ghTrail[h].clear();
            if (g_ghGrab.held && g_ghGrab.hand == h) {
                g_ghGrab = {};
                LOG("[vr god hands] the boat let go (the hand lost tracking)");
            }
            // Link held by an untracked hand: let go after kGhLostRelease (he falls and lands as any release: never left
            // frozen in the air)
            if (g_ghLink.held && g_ghLink.hand == h && (g_ghLostTime[h] += dt) >= kGhLostRelease) {
                g_ghLink = {};
                g_ghLinkThrowV = {};
                g_ghLinkThrow = true;
                g_ghLinkReleased = std::chrono::steady_clock::now();
                g_ghLife.release();
                gh_life_changed("let go: the hand holding him lost tracking");
                gh_fx(kFxRelease, linkMiddle);
            }
            continue;
        }
        g_ghLostTime[h] = 0;
        const Vec3 handW = proj[h].world;
        const Vec3 prevW = g_ghTrail[h].n ? g_ghTrail[h].at[(g_ghTrail[h].head + 7) % 8] : handW;
        g_ghTrail[h].add(handW, hand.grip.position, v.time);
        Vec3 velW, velT;
        float speed = 0;
        const bool haveVel = g_ghTrail[h].velocity(velW, speed);
        const bool haveVelT = g_ghTrail[h].tracking_velocity(velT);
        // a throwing motion of the hand while holding (as the bombs'): let go with the hand's speed
        const bool thrown = haveVelT && god_hands::throw_motion(velT, kThrowSpeed, kThrowAcross);
        const Vec3 fwd = to_game_dir(m, rotate(hand.grip.orientation, {0, 0, -1}));
        const float handYaw = game_heading({fwd.x, 0, fwd.z});
        const char* why = !grip ? "let go" : "a throwing motion";
        if (g_ghObj.held && g_ghObj.hand == h) {
            if (!grip || thrown) {  // its flight from the hand's averaged speed, as seen at its distance
                const Vec3 p = ld_vec(g_ghObjActor + kPos);
                Vec3 throwV;
                if (haveVel) throwV = god_hands::seen_velocity(velW, length(handW - eye), length(p - eye), kGhMaxSpeed);
                g_ghFlight.start(p, throwV, g_ghObjFloor);
                g_ghFlightActor = g_ghObjActor;
                g_ghObj = {};
                g_ghObjActor = 0;
                buzz(h, 0.3f, 0.04f);
                LOG("[vr god hands] thrown by the %s hand (%s) at %.0f units/s", h ? "right" : "left", why, double(length(throwV)));
            }
            continue;
        }
        if (g_ghLink.held && g_ghLink.hand == h) {
            if (!grip || thrown) {  // let go: his own fall carries the hand's speed (he is in it; its share: throwScale)
                g_ghLink = {};
                // the throw (the headset, 2026-11-22: "the throw doesn't work", a release of 21 units/s): the hand's peak
                // speed over its last moments (a hand slows just before it lets go), as seen at his distance (he is held out
                // from the hand: the boat's throw does the same), times kGhLinkThrowBoost and throwScale
                Vec3 throwV, peak;
                if (g_ghTrail[h].peak_velocity(peak))
                    throwV = god_hands::seen_velocity(peak, std::max(length(handW - eye), 1.0f), length(linkMiddle - eye), kGhMaxSpeed) *
                             (kGhLinkThrowBoost * gc.throwScale);
                if (length(throwV) > kGhMaxSpeed) throwV = normalize(throwV) * kGhMaxSpeed;
                g_ghLife.release();
                gh_life_changed(thrown ? "thrown" : "let go");
                g_ghLinkThrowV = throwV;
                g_ghLinkThrow = true;
                g_ghLinkReleased = std::chrono::steady_clock::now();
                gh_fx(kFxRelease, linkMiddle);
                buzz(h, 0.3f, 0.04f);
                LOG("[vr god hands] Link let go by the %s hand (%s) at %.0f units/s", h ? "right" : "left", why, double(length(throwV)));
            }
            continue;
        }
        if (g_ghGrab.held && g_ghGrab.hand == h) {
            if (!grip || thrown) {  // thrown as Link is: the hand's peak speed, as seen at its distance, boosted; then its flight
                Vec3 throwV, peak;
                if (g_ghTrail[h].peak_velocity(peak))
                    throwV = god_hands::seen_velocity(peak, std::max(length(handW - eye), 1.0f), length(centre - eye), kGhMaxSpeed) *
                             (kGhLinkThrowBoost * gc.throwScale);
                if (length(throwV) > kGhMaxSpeed) throwV = normalize(throwV) * kGhMaxSpeed;
                g_ghBoatFlight.start(shipPos, throwV, g_ghWaterY);  // (down to the water it was on)
                // (no slap from the hand that just threw it: the headset, 049530e, logged a push at 2500 units/s right
                // after the throw, the throwing hand sweeping through it)
                g_ghPushCooldown[h] = 1.0f;
                g_ghBoatDraw = {};
                g_ghGrab = {};
                gh_fx(kFxRelease, centre);
                buzz(h, 0.3f, 0.04f);
                LOG("[vr god hands] the boat %s by the %s hand at %.0f units/s%s", thrown ? "thrown" : "let go", h ? "right" : "left",
                    double(length(throwV)), g_ghBoatRide ? " (Link on it)" : "");
            }
            continue;
        }
        if (g_ghGrab.held || g_ghLink.held || g_ghObj.held) continue;  // (one thing held at a time)
        // the target this hand is locked on (the targeting, above): a grabbable thing, Link, or the boat. Targeting takes
        // nothing; the grip does
        if (take && on[h] == On::Object && onObj[h] && gh_actor_live(onObj[h]) &&
            god_hands::grabbable(int16_t(ld16(onObj[h] + kActorName)))) {
            g_ghHeld[h].use();
            const uint32_t obj = onObj[h];
            const Vec3 p = ld_vec(obj + kPos);
            g_ghObj.take(h, eye, handW, p, 0, handYaw);
            g_ghObj.floor = false;
            g_ghObjActor = obj;
            g_ghObjRadius = onRadius[h];
            g_ghObjFloor = p.y;
            if (g_ghFlightActor == obj) g_ghFlight = {}, g_ghFlightActor = 0;  // (caught in flight)
            buzz(h, 0.4f, 0.04f);
            LOG("[vr god hands] a %s taken by the %s hand (%.0f units away)", god_hands::grabbable(int16_t(ld16(obj + kActorName)))->name,
                h ? "right" : "left", double(length(p - eye)));
            continue;
        }
        // a grip on Link before the world between the palm and him was checked: kept a moment (taken once checked clear)
        if (take && on[h] == On::Link && !proj[h].checked) g_ghPendingPress[h] = kGhPendingPress;
        bool pressLink = take && on[h] == On::Link && proj[h].checked;
        if (g_ghPendingPress[h] > 0) {
            g_ghPendingPress[h] -= dt;
            if (!grip || on[h] != On::Link) g_ghPendingPress[h] = 0;
            else if (proj[h].checked) pressLink = true, g_ghPendingPress[h] = 0;
        }
        if (pressLink && linkOk && !g_ghLife.capture()) {
            g_ghHeld[h].use();  // (once: a held grip doesn't retry, and log, each frame)
            LOG("[vr god hands] Link not captured: %s (still in the Cyclos Hands' care)", god_hands::god_state_name(g_ghLife.state));
            continue;
        }
        if (pressLink && linkOk) {
            g_ghHeld[h].use();
            gh_life_changed("the grip on Link");
            gh_fx(kFxCapture, linkMiddle);
            const float linkYaw = s16_to_radians(int16_t(ld16(link + kShapeAngleY)));
            g_ghLink.take(h, eye, handW, linkCentre, linkYaw, handYaw);
            g_ghLink.floor = false;  // (he can be lifted anywhere while held)
            // the telekinetic pull: from where he is to the hold, its time by the distance (a far one travels visibly),
            // its path arcing up kGhLinkLiftOff at once (out of the water his jump off the boat would put him in, with no
            // instant lift: the headset, 2026-11-22, swimming (action 0x35) held him at the surface)
            g_ghLinkDraw.start(linkCentre, god_hands::pull_duration(length(handW - linkCentre)), kGhLinkLiftOff);
            g_ghLife.pulling();
            gh_life_changed("pulled towards the hand");
            g_ghLinkGetOff = (ld32(play() + kPlayPlayerStatus0) & kShipRide) != 0;
            g_ghLinkTarget = linkPos;
            // (the water's height, kept while he is held; on land none)
            g_ghLinkWaterY = !haveShip ? -1.0e9f : g_ghDrift.active() ? g_ghWaterY : shipPos.y;
            g_ghShipHold = haveShip;
            g_ghShipHoldPos = shipPos;
            // (no boat: none. The crash in third person on foot, 2026-11-22, captures/crash-20261122-234253.log: read of
            // guest 0x32A, the boat's turn read from boat 0 + 0x328 + 2 in this line, symbolized on the build that crashed)
            g_ghShipHoldYaw = haveShip ? int16_t(ld16(ship + kShipShapeAngle + 2)) : int16_t(0);
            g_ghLinkYaw = linkYaw;
            g_ghLinkSession = true;
            g_ghDrift = {};
            if (!g_ghCamHold) g_ghCamAt = camAt, g_ghCamHeading = heading;
            g_ghCamHold = true;
            buzz(h, 0.5f, 0.05f);
            LOG("[vr god hands] Link taken by the %s hand (%.0f units away)%s", h ? "right" : "left",
                double(length(linkCentre - eye)), g_ghLinkGetOff ? ": off the boat" : "");
            continue;
        }
        if (take && on[h] == On::Boat) {
            g_ghHeld[h].use();
            g_ghGrab.take(h, eye, handW, centre, shipYaw, handYaw);
            g_ghWaterY = g_ghDrift.active() || g_ghBoatFlight.active ? g_ghWaterY : shipPos.y;
            g_ghGrab.baseY = g_ghWaterY + kGhBoatCentreUp;
            g_ghGrab.floor = false;  // (lifted anywhere over the water, as Link)
            g_ghDrift = {};
            g_ghBoatFlight = {};  // (caught in flight)
            g_ghBoatDraw.start(centre, god_hands::pull_duration(length(handW - centre)), kGhBoatLiftOff);
            // Link on it: he rides with it, at his place on its deck
            const bool onBoat = linkOk && (ld32(play() + kPlayPlayerStatus0) & kShipRide) != 0;
            if (onBoat && !g_ghBoatRide) {
                g_ghRideLocal = rotate(conjugate(boat_rotation(0.0f, shipYaw, 0.0f)), linkPos - shipPos);
                g_ghRideYaw0 = s16_to_radians(int16_t(ld16(link + kShapeAngleY)));
                g_ghRideShip0 = shipYaw;
                g_ghRideTarget = linkPos;
                g_ghRideYaw = g_ghRideYaw0;
                g_ghBoatRide = finite(g_ghRideLocal);
                if (g_ghBoatRide)
                    LOG("[vr god hands] Link rides with the boat (%.0f, %.0f, %.0f on its deck)", double(g_ghRideLocal.x),
                        double(g_ghRideLocal.y), double(g_ghRideLocal.z));
            }
            if (!g_ghCamHold) g_ghCamAt = camAt, g_ghCamHeading = heading;
            g_ghCamHold = true;
            buzz(h, 0.5f, 0.05f);
            LOG("[vr god hands] the boat taken by the %s hand (%.0f units away)", h ? "right" : "left", double(length(centre - eye)));
            continue;
        }
        if (press && proj[h].blocked) {
            buzz(h, 0.15f, 0.02f);
            LOG("[vr god hands] the %s palm's ray is blocked by the world: nothing taken", h ? "right" : "left");
        }
        // a slap: a hand swung through the boat as seen (the grip open), as before
        // (2026-11-25, "when you pull out the tablet it throws the boat into the ocean"): never the hand reaching for,
        // pulling out or holding the GamePad (`grip` is false for it, so it counted as an open hand and its pull up
        // through the boat pushed it), and never a hand in the GamePad's grab zones (g_hhInZone: going to the holster)
        // (2026-11-25, "the boat just kept getting pushed away" while selecting it or Link: the hand reaching out to point
        // swept across it as seen) a swing sideways, down or up, not a reach forward (god_hands::slap_swing; 2026-11-26,
        // "slapping the boat around is too hard now": refusing every hand pointing or with its ray on a target refused
        // nearly every slap)
        const god_hands::SlapSwing swing = haveVelT ? god_hands::slap_swing(velT, rotate(v.head.orientation, {0, 0, -1}),
                                                                            gc.slapSpeed, gc.slapAcross)
                                                    : god_hands::SlapSwing{};
        const bool slapHand = god_hands::slap_allowed(swing.swing, g_hh.hand() == h, g_hhInZone[h].load());
        const bool sweep = haveShip && !grip && haveVel && g_ghPushCooldown[h] <= 0 &&
                           god_hands::swept_through(eye, prevW, handW, centre, kGhBoatRadius, speed, kGhPushSpeed);
        if (sweep && !slapHand) {
            // (a hand through the boat as seen, not pushing it: why, at most twice a second a hand)
            static int64_t refusedAt[2] = {};
            if (const int64_t t = gh_now_ns(); t - refusedAt[h] > 500000000) {
                refusedAt[h] = t;
                LOG("[vr god hands] the %s hand crossed the boat without pushing it: %s (across %.2f m/s, forward/back %.2f; a "
                    "slap takes %.2f across and %.2f times the forward/back)", h ? "right" : "left",
                    g_hh.hand() == h ? "it holds the tablet" : g_hhInZone[h].load() ? "in the tablet's grab zone"
                    : !haveVelT ? "no speed yet" : swing.across < gc.slapSpeed ? "too slow across the view" : "moving forward or back more than across (a reach)",
                    double(swing.across), double(swing.out), double(gc.slapSpeed), double(gc.slapAcross));
            }
        }
        if (sweep && slapHand) {
            const Vec3 pushV = god_hands::seen_velocity(velW, length(handW - eye), length(centre - eye), kGhMaxSpeed);
            if (!g_ghDrift.active()) g_ghWaterY = shipPos.y;
            g_ghDrift.kick(pushV);
            g_ghPushCooldown[h] = 0.3f;
            if (!g_ghCamHold) g_ghCamAt = camAt, g_ghCamHeading = heading;
            g_ghCamHold = true;
            buzz(h, 0.35f, 0.03f);
            LOG("[vr god hands] the boat pushed by the %s hand at %.0f units/s (the hand %.2f m/s across, %.2f forward/back%s)",
                h ? "right" : "left", double(length(pushV)), double(swing.across), double(swing.out),
                on[h] == On::Boat ? "; its ray on the boat" : on[h] != On::None ? "; its ray on another target" : "");
        }
        // a thrust (2026-11-26, the owner: "in and out motion (reference sword thrusting) with god hands should push the
        // boat forward"): the open hand pushed forward fast (god_hands::thrust_push), over the boat as seen or its ray on
        // it, pushes it away along the hand's push. A thrust hardly crosses the boat as seen (it moves along the line of
        // sight), so it is judged by the hand over it, not swept_through. Never the tablet's hand or one in its zones
        const god_hands::ThrustPush thrust = haveVelT ? god_hands::thrust_push(velT, rotate(v.head.orientation, {0, 0, -1}),
                                                                                gc.thrustSpeed, gc.thrustForward)
                                                      : god_hands::ThrustPush{};
        const bool aimedAtBoat = haveShip && (on[h] == On::Boat || god_hands::over(eye, handW, centre, kGhBoatRadius, kGhGrabMargin));
        const bool thrustReady = haveShip && !grip && haveVel && g_ghPushCooldown[h] <= 0 && aimedAtBoat &&
                                 g_hh.hand() != h && !g_hhInZone[h].load();
        if (thrustReady && thrust.thrust) {
            const Vec3 pushV = god_hands::seen_velocity(velW, length(handW - eye), length(centre - eye), kGhMaxSpeed);
            if (!g_ghDrift.active()) g_ghWaterY = shipPos.y;
            g_ghDrift.kick(pushV);
            g_ghPushCooldown[h] = 0.3f;
            if (!g_ghCamHold) g_ghCamAt = camAt, g_ghCamHeading = heading;
            g_ghCamHold = true;
            buzz(h, 0.35f, 0.03f);
            LOG("[vr god hands] the boat thrust away by the %s hand at %.0f units/s (the hand %.2f m/s forward of %.2f%s)",
                h ? "right" : "left", double(length(pushV)), double(thrust.forward), double(thrust.total),
                on[h] == On::Boat ? "; its ray on the boat" : "");
        } else if (thrustReady && haveVelT && thrust.forward >= 0.8f) {
            // (a hand moving forward over the boat at a reach's speed or more, not thrusting it: why, at most twice a
            // second a hand)
            static int64_t refusedAt[2] = {};
            if (const int64_t t = gh_now_ns(); t - refusedAt[h] > 500000000) {
                refusedAt[h] = t;
                LOG("[vr god hands] the %s hand moved forward over the boat without thrusting it: %s (forward %.2f m/s of "
                    "%.2f; a thrust takes %.2f forward and %.2f of the whole)", h ? "right" : "left",
                    thrust.forward < gc.thrustSpeed ? "too slow" : "not forward enough",
                    double(thrust.forward), double(thrust.total), double(gc.thrustSpeed), double(gc.thrustForward));
            }
        }
    }
    // the palms' rays drawn (the yellow glow), both hands at once (the laser's two pairs, asked for 2026-11-22): each free
    // hand's to its target's centre (the bright dot; on Link the glowing ring round him), else out to its grab distance
    // (the dim dot), or short at what blocks it; a hand holding Link: the tether to him and the ring round him
    {
        auto holding = [&](int h) {
            return (g_ghGrab.held && g_ghGrab.hand == h) || (g_ghLink.held && g_ghLink.hand == h) || (g_ghObj.held && g_ghObj.hand == h);
        };
        auto ray_of = [&](int h) {
            LaserView r;
            const auto& hand = g_input.hand[h];
            r.from = proj[h].tip;
            r.eye = v.head.position;
            r.glow = true;
            (void)hand;
            const float ringH = (linkCylOk ? linkCylH : 2.0f * kGhLinkCentreUp) / std::max(m.unitsPerMetre, 1.0f);
            if (g_ghLink.held && g_ghLink.hand == h && linkOk) {
                r.from = hand.grip.position;  // (the tether from the hand holding him)
                r.to = to_xr_point(m, linkMiddle);
                r.valid = true;
                r.ring = ringH * 1.2f;
            } else if (holding(h) || g_hh.hand() == h) {
                return LaserView{};  // (holding the boat or a thing, or the GamePad: no ray)
            } else if (on[h] != On::None && g_ghTarget[h].ray_shown()) {
                // (the owner's targeting spec, 2026-11-25: rays "only appear when a valid character or object is actively
                // being targeted") the locked target: the ray to it, growing in (Targeter fade), and its highlight ring
                r.to = to_xr_point(m, onAt[h]);
                r.valid = true;
                r.fade = g_ghTarget[h].fade;
                if (on[h] == On::Link) r.ring = ringH * 1.4f;  // (the highlight round him)
                // (and round the boat: "the boat never gets selected in the by the halo feature", 2026-11-22; a thing too)
                else r.ring = onRadius[h] * 2.2f / std::max(m.unitsPerMetre, 1.0f);
            } else if (g_ghTarget[h].state == god_hands::TargetState::Lost && g_ghTarget[h].ray_shown() && g_ghLastRay[h].visible) {
                // the target just lost: its last ray thinning out, then none
                r = g_ghLastRay[h];
                r.fade = g_ghTarget[h].fade;
                return r;
            } else {
                return LaserView{};  // (no target: no ray, at rest or moving, pointing or not)
            }
            r.visible = finite(r.from) && finite(r.to) && finite(r.eye);
            if (r.visible) g_ghLastRay[h] = r;
            return r;
        };
        const LaserView right = proj[1].on ? ray_of(1) : LaserView{}, left = proj[0].on ? ray_of(0) : LaserView{};
        const int next = 1 - g_ghRayIdx.load(std::memory_order_relaxed);
        g_ghRayBuf[next] = right.visible ? right : left;
        g_ghRay2Buf[next] = right.visible ? left : LaserView{};
        g_ghRayIdx.store(next, std::memory_order_release);
        g_ghRayAtNs.store(gh_now_ns(), std::memory_order_release);
        static On loggedOn[2] = {On::None, On::None};
        static bool loggedBlocked[2] = {};
        for (int h = 0; h < 2; ++h)
            if (proj[h].on && (on[h] != loggedOn[h] || proj[h].blocked != loggedBlocked[h])) {
                loggedOn[h] = on[h];
                loggedBlocked[h] = proj[h].blocked;
                LOG("[vr god hands] the %s finger's ray on %s (grab distance %.0f units)", h ? "right" : "left",
                    on[h] == On::Link ? "Link" : on[h] == On::Boat ? "the boat" : on[h] == On::Object ? "a thing" :
                    proj[h].blocked ? "the world: blocked" : "nothing",
                    double(proj[h].reach));
            }
    }
    // a held thing's place (under the hand as seen, as before), and a thrown one's flight
    if (g_ghObj.held) {
        if (!gh_actor_live(g_ghObjActor)) {
            LOG("[vr god hands] the held thing is gone");
            g_ghObj = {};
            g_ghObjActor = 0;
        } else if (proj[g_ghObj.hand].on) {
            Vec3 target;
            float yaw;
            g_ghObj.place(eye, proj[g_ghObj.hand].world, 0, target, yaw);
            st_vec(g_ghObjActor + kPos, target);
            st_vec(g_ghObjActor + kSpeed, {0, 0, 0});
            stf32(g_ghObjActor + kSpeedF, 0.0f);
        }
    }
    if (g_ghFlight.active) {
        if (!gh_actor_live(g_ghFlightActor)) {
            g_ghFlight = {};
            g_ghFlightActor = 0;
        } else {
            st_vec(g_ghFlightActor + kPos, g_ghFlight.step(dt));
            st_vec(g_ghFlightActor + kSpeed, {0, 0, 0});
            stf32(g_ghFlightActor + kSpeedF, 0.0f);
            if (!g_ghFlight.active) g_ghFlightActor = 0;  // (down: its own logic again)
        }
    }
    // Link's place while held (written here, before and after each of his steps: god_hands_link_before/_step): drawn into
    // the hand's palm, turned with the hand
    if (g_ghLink.held && linkOk && proj[g_ghLink.hand].on) {
        const auto& hand = g_input.hand[g_ghLink.hand];
        const Vec3 palmW = proj[g_ghLink.hand].world;
        const Vec3 fwd = to_game_dir(m, rotate(hand.grip.orientation, {0, 0, -1}));
        const bool was = g_ghLinkDraw.arrived();
        // the hold: out from the hand away from the eyes (holdOut: he is the game's size, and at the hand itself he
        // filled the view and went through the hand) and under it (holdDrop), tilted with the hand
        const Vec3 away = normalize(Vec3{palmW.x - eye.x, 0, palmW.z - eye.z});
        Vec3 holdAt = palmW + (finite(away) ? away * gc.holdOut : Vec3{}) - Vec3{0, gc.holdDrop, 0};
        // (never under the water: the headset, 2026-11-22, a hand lowered put the hold under the surface, the game made
        // him swim, and swimming held him at the surface, 97 to 133 units from the hold) his feet at least
        // kGhHoldAboveWater over it (the water: the boat's height, or where it was when taken)
        const float waterY = g_ghLinkWaterY;  // (measured at the take: the boat rides up and down without him, the
                                               // headset 2026-11-22, and the hold went up and down with it)
        const float lowest = waterY + kGhHoldAboveWater + kGhLinkCentreUp;
        if (holdAt.y < lowest) {
            holdAt.y = lowest;
            static int logged = 0;
            if (logged++ < 5) LOG("[vr god hands] Link's hold kept over the water (the hand lowered under it)");
        }
        {
            const Vec3 up = to_game_dir(m, rotate(hand.grip.orientation, {0, 1, 0}));
            const Vec3 fw = normalize(Vec3{fwd.x, 0, fwd.z});
            const Vec3 right{-fw.z, 0, fw.x};
            g_ghLinkTiltX = god_hands::clamp_tilt(-std::asin(std::clamp(fwd.y, -1.0f, 1.0f)));
            g_ghLinkTiltZ = god_hands::clamp_tilt(std::atan2(dot(up, right), std::max(up.y, 1e-3f)));
            g_ghLinkTilted = true;
        }
        const Vec3 centreNow = g_ghLinkDraw.step(holdAt, dt);
        if (g_ghLinkDraw.arrived() && !was) {
            LOG("[vr god hands] Link in the %s hand's palm (%.0f units from the eye, pulled %.2f s)", g_ghLink.hand ? "right" : "left",
                double(length(palmW - eye)), double(g_ghLinkDraw.duration));
            g_ghLife.arrived();
            gh_life_changed("in the hand");
            buzz(g_ghLink.hand, 0.3f, 0.04f);
        }
        g_ghLinkTarget = centreNow - Vec3{0, kGhLinkCentreUp, 0};
        // (diagnostics, "the god hands and camera keep going up and down when we hold link") once a second while held:
        // the Free Roam Camera's height (held still), the eye's in the world, his hold's and where he is
        {
            static auto last = std::chrono::steady_clock::now();
            if (std::chrono::steady_clock::now() - last > std::chrono::seconds(1)) {
                last = std::chrono::steady_clock::now();
                LOG("[vr god hands] holding Link: camera at height %.0f (held %s), eye %.0f, hold %.0f, Link %.0f (water %.0f)",
                    double(at.y), g_ghCamHold ? "still" : "NOT still", double(eye.y), double(holdAt.y - kGhLinkCentreUp),
                    double(linkPos.y), double(waterY));
            }
        }
        g_ghLinkYaw = wrap_radians(g_ghLink.yaw0 + wrap_radians(game_heading({fwd.x, 0, fwd.z}) - g_ghLink.handYaw0));
        st_vec(link + kPos, g_ghLinkTarget);
    }
    // the boat's place: held (under the hand as seen, as before), drifting (its own sailing plus the drift), or its own
    if (!haveShip) {
        if (g_ghGrab.held) g_ghGrab = {};  // (no boat any more)
        g_ghDrift = {};
    }
    // (the headset, 049530e: "the boats height never changed it's locked to the sea level and can't get higher that it's
    // jump distance": the height written here was put back between 60 below and 40 above the sea by the boat's own
    // step, daShip_c::setYPos, every step; its place across stayed) held or flying, the boat is in its own flying state
    // (its hop's), which that step leaves alone, and has no speed of its own; down at the water, it lands by itself
    if (haveShip && (g_ghGrab.held || g_ghBoatFlight.active)) {
        const uint32_t flags = ld32(ship + kShipStateFlag);
        if (!(flags & kShipFlyFlag)) {
            static int logged = 0;
            if (logged++ < 10) LOG("[vr god hands] the boat in its flying state (its sea-level hold off) while %s", g_ghGrab.held ? "held" : "thrown");
        }
        st32(ship + kShipStateFlag, (flags | kShipFlyFlag) & ~kShipLandFlag);
        st_vec(ship + kSpeed, {0, 0, 0});
        stf32(ship + kSpeedF, 0.0f);
        static auto lastH = std::chrono::steady_clock::now();
        if (std::chrono::steady_clock::now() - lastH > std::chrono::seconds(1)) {
            lastH = std::chrono::steady_clock::now();
            LOG("[vr god hands] the boat %s: %.0f units above the water it was on", g_ghGrab.held ? "held" : "in flight",
                double(shipPos.y - g_ghWaterY));
        }
    }
    if (!haveShip) {
        // (no boat: let go above)
    } else if (g_ghGrab.held && proj[g_ghGrab.hand].on) {
        // held as Link is: pulled into the hand's hold (out from the hand away from the eyes, further than his as it is
        // larger, under it), never under the water, turned with the hand
        const auto& hand = g_input.hand[g_ghGrab.hand];
        const Vec3 fwd = to_game_dir(m, rotate(hand.grip.orientation, {0, 0, -1}));
        const Vec3 palmW = proj[g_ghGrab.hand].world;
        const Vec3 away = normalize(Vec3{palmW.x - eye.x, 0, palmW.z - eye.z});
        Vec3 holdAt = palmW + (finite(away) ? away * (gc.holdOut + kGhBoatHoldOut) : Vec3{}) - Vec3{0, gc.holdDrop, 0};
        holdAt.y = std::max(holdAt.y, g_ghWaterY + kGhBoatCentreUp);
        const bool was = g_ghBoatDraw.arrived();
        const Vec3 target = g_ghBoatDraw.step(holdAt, dt);
        if (g_ghBoatDraw.arrived() && !was) {
            LOG("[vr god hands] the boat in the %s hand (pulled %.2f s)", g_ghGrab.hand ? "right" : "left", double(g_ghBoatDraw.duration));
            buzz(g_ghGrab.hand, 0.3f, 0.04f);
        }
        const float yaw = wrap_radians(g_ghGrab.yaw0 + wrap_radians(game_heading({fwd.x, 0, fwd.z}) - g_ghGrab.handYaw0));
        st_vec(ship + kPos, target - Vec3{0, kGhBoatCentreUp, 0});
        const int16_t a = radians_to_s16(yaw);
        st16(ship + kShipShapeAngle + 2, uint16_t(a));
        st16(ship + kHeading, uint16_t(a));
        stf32(ship + kSpeedF, 0.0f);
    } else if (g_ghBoatFlight.active) {
        // thrown: its flight down to the water, then gliding on with its speed across (the drift), as a landing
        const Vec3 p = g_ghBoatFlight.step(dt);
        st_vec(ship + kPos, p);
        stf32(ship + kSpeedF, 0.0f);
        if (!g_ghBoatFlight.active) {
            const Vec3 v = g_ghBoatFlight.velocity;
            g_ghDrift.kick({v.x, 0, v.z});
            g_ghDrift.lift = 0;
            gh_fx(kFxLandWater, p);
            for (int h = 0; h < 2; ++h) buzz(h, 0.25f, 0.05f);
            LOG("[vr god hands] the boat landed on the water (gliding on at %.0f units/s)%s", double(std::sqrt(v.x * v.x + v.z * v.z)),
                g_ghBoatRide ? ", Link with it" : "");
        }
    } else if (g_ghShipHold && haveShip && (g_ghLink.held || g_ghLinkSession.load())) {
        st_vec(ship + kPos, g_ghShipHoldPos);  // (still while he is held, flying or landing)
        st16(ship + kShipShapeAngle + 2, uint16_t(g_ghShipHoldYaw));
        st16(ship + kHeading, uint16_t(g_ghShipHoldYaw));
        stf32(ship + kSpeedF, 0.0f);
    } else if (g_ghDrift.active()) {
        const Vec3 move = g_ghDrift.step(dt);
        Vec3 p = shipPos + Vec3{move.x, 0, move.z};
        p.y = g_ghWaterY + g_ghDrift.lift;
        st_vec(ship + kPos, p);
    }
    // Link riding with the carried or flying boat: at his place on its deck, turned with it (here, and before and after
    // each of his steps: god_hands_link_before/_step), until it is down on the water again
    if (g_ghBoatRide) {
        if (!haveShip || !linkOk || g_ghLink.held || (!g_ghGrab.held && !g_ghBoatFlight.active)) {
            g_ghBoatRide = false;
            LOG("[vr god hands] Link's ride with the boat ends (%s; his action 0x%X)", !haveShip ? "no boat" : !linkOk ? "no Link"
                : g_ghLink.held ? "taken himself" : "the boat is down", linkOk ? ld32(link + kCurProc) : 0u);
        } else {
            const float boatYaw = s16_to_radians(int16_t(ld16(ship + kShipShapeAngle + 2)));
            const Vec3 boatPos = ld_vec(ship + kPos);
            g_ghRideTarget = boatPos + rotate(boat_rotation(0.0f, boatYaw, 0.0f), g_ghRideLocal);
            g_ghRideYaw = wrap_radians(g_ghRideYaw0 + wrap_radians(boatYaw - g_ghRideShip0));
            if (finite(g_ghRideTarget)) st_vec(link + kPos, g_ghRideTarget);
        }
    }
    if (g_ghCamHold && !g_ghGrab.held && !g_ghDrift.active() && !g_ghBoatFlight.active && !g_ghLink.held && !g_ghLinkSession.load()) {
        g_ghCamHold = false;  // settled: the camera eases back to following the boat
        g_ghCamEase = 0;
    }
    if (g_ghShipHold && !g_ghLink.held && !g_ghLinkSession.load()) {
        g_ghShipHold = false;
        LOG("[vr god hands] the boat free again (Link landed)");
    }
    if (!g_ghCamHold && g_ghCamEase < 1) g_ghCamEase = std::min(1.0f, g_ghCamEase + dt / 1.0f);
}

// in Link's execute (after his logic): his jump off the boat when he is taken from it, held still in the hand, and
// his speed given on release (stage 4)
// before Link's execute: while held, his place is set before his own logic as well (the headset, 2026-11-22: "it doesn't
// pull link into your hand when you hold grip it throws him": set only after his logic and in the camera's pass, his
// model was placed by his own logic first, his jump off the boat, and drawn there; the palm's ray still found him by
// the boat while "held"). His old place too (his collision moves from old to new), his speed none
constexpr uint32_t kOldPos = 0x300;  // fopAc_ac_c::old.pos
// (2026-11-24, a headset log: Link let go 0.2 s after he was taken off the boat, still in his own jump off it, SHIP_GET_OFF
// 0x90: "in the air, vertical speed 0.0", he hung there in GOD_FALLING for good, the 12 s recovery putting him back over
// the boat again and again, the view and the God Hands kept for him: "he never came back ... I was just stuck with the
// boat") a boat procedure (SHIP_READY 0x86 to SHIP_RESTART 0x91) with Link not riding it has no fall of its own: put in
// the game's fall (daPy_lk_c::procFall_init 023F6564, type 1, morf 6), as swimming is while held. True: done
bool gh_fall_from_ship_proc(uint32_t link, Cpu* cpu, const char* when) {
    const uint32_t proc = ld32(link + kCurProc);
    if (!cpu || !ship_ride_proc(proc) || (ld32(play() + kPlayPlayerStatus0) & kShipRide)) return false;
    const Cpu saved = *cpu;
    cpu->f[1].ps0 = 6.0;
    guest_call(cpu, GC(0x023F6564), {link, 1});
    *cpu = saved;
    LOG("[vr god hands] Link %s in a boat action off the boat (0x%X): put in his fall (0x%X)", when, proc, ld32(link + kCurProc));
    return true;
}
constexpr uint32_t kNormalSpeed = 0x6A14;  // daPy_lk_c::mNormalSpeed (his speed across: the fall moves him by it)
// (2026-11-22, the cause of "links not coming in towards the hands") daPy_lk_c::execute starts with
// current.pos = l_debug_keep_pos and the angles from l_debug_shape_angle / l_debug_current_angle, saved at its end
// (decomp d_a_player_main_04.cpp 4084 and 4625; mods/jump.cpp kHeldPos): a place written before his logic was thrown
// away, and he went on falling from the saved one. The held place is written there too
const uint32_t kLinkKeepPos = GD(0x1046CD48), kLinkKeepShapeAngle = GD(0x1046CD10), kLinkKeepAngle = GD(0x1046CD08);
void gh_hold_link_place(uint32_t link, Vec3 pos, int16_t yaw, int16_t tiltX, int16_t tiltZ) {
    st_vec(link + kPos, pos);
    st_vec(link + kOldPos, pos);
    st_vec(kLinkKeepPos, pos);
    st16(link + kShapeAngleY, uint16_t(yaw));
    st16(link + kHeading, uint16_t(yaw));
    st16(link + kShapeAngleX, uint16_t(tiltX));
    st16(link + kShapeAngleZ, uint16_t(tiltZ));
    st16(kLinkKeepShapeAngle + 0, uint16_t(tiltX));
    st16(kLinkKeepShapeAngle + 2, uint16_t(yaw));
    st16(kLinkKeepShapeAngle + 4, uint16_t(tiltZ));
    st16(kLinkKeepAngle + 2, uint16_t(yaw));
}
bool line_hit(Cpu* cpu, uint32_t link, Vec3 from, Vec3 to, Vec3& at);  // (the game's line check, below)
void god_hands_link_before(uint32_t link, Cpu* cpu) {
    std::lock_guard<std::mutex> lock(g_ghMu);
    if (!g_ghLink.held && g_ghBoatRide && finite(g_ghRideTarget)) {  // (riding with the carried boat: on its deck)
        gh_hold_link_place(link, g_ghRideTarget, radians_to_s16(g_ghRideYaw), 0, 0);
        st_vec(link + kSpeed, {0, 0, 0});
        stf32(link + kSpeedF, 0.0f);
        return;
    }
    if (!g_ghLink.held || !finite(g_ghLinkTarget)) return;
    // the pull's path through the world: where the next place is behind something solid, he stops this side of it
    // (the game's line check from where he is; the path goes on once the hand moves to a clear line)
    if (g_ghLife.state == god_hands::GodState::Pulling && cpu) {
        const Vec3 from = ld_vec(link + kPos) + Vec3{0, kGhLinkCentreUp, 0}, to = g_ghLinkTarget + Vec3{0, kGhLinkCentreUp, 0};
        Vec3 hit;
        if (length(to - from) > 1.0f && line_hit(cpu, link, from, to, hit)) {
            const Vec3 dir = normalize(to - from);
            const Vec3 stop = hit - dir * kGhBlockMargin;
            if (finite(stop)) {
                g_ghLinkTarget = stop - Vec3{0, kGhLinkCentreUp, 0};
                static int logged = 0;
                if (logged++ < 10) LOG("[vr god hands] Link's pull stopped short of the world (%.0f units from the hit)", double(kGhBlockMargin));
            }
        }
    }
    gh_hold_link_place(link, g_ghLinkTarget, radians_to_s16(g_ghLinkYaw), g_ghLinkTilted ? radians_to_s16(g_ghLinkTiltX) : 0,
                       g_ghLinkTilted ? radians_to_s16(g_ghLinkTiltZ) : 0);
    st_vec(link + kSpeed, {0, 0, 0});
    stf32(link + kSpeedF, 0.0f);
}
void god_hands_link_step(uint32_t link, Cpu* cpu) {
    std::lock_guard<std::mutex> lock(g_ghMu);
    // after a release: his landing (vr_god_hands.h CaptureLifecycle), from what he stands in this step. Sailing's views
    // (and God Mode in them) carry on until it is confirmed; then his own state again
    if (g_ghLife.airborne() || g_ghLife.state == god_hands::GodState::Landed || g_ghLife.state == god_hands::GodState::Exiting) {
        const uint32_t proc = ld32(link + kCurProc);
        const uint32_t pl = play();
        const uint32_t ship = pl ? ld32(pl + kPlayShip) : 0;
        const Vec3 pos = ld_vec(link + kPos), shipPos = ship ? ld_vec(ship + kPos) : Vec3{};
        static Vec3 prevPos, prevShip;
        static bool havePrev = false;
        god_hands::LandingFacts f;
        f.onBoat = pl && (ld32(pl + kPlayPlayerStatus0) & kShipRide);
        // his ground collider's flags (dBgS_Acch m_flags, Link + 0x834): GROUND_HIT 0x20 (ground, a platform, terrain:
        // contact, whatever he is doing), WATER_HIT 0x800 / WATER_IN 0x1000; the swimming actions a second word
        const uint32_t acch = ld32(link + 0x834);
        f.onGround = (acch & 0x20) != 0;
        f.inWater = (acch & (0x800 | 0x1000)) != 0 || (proc >= 0x34 && proc <= 0x38);
        f.vy = ldf32(link + kSpeed + 4);
        f.moved = havePrev ? length((pos - prevPos) - (f.onBoat && ship ? shipPos - prevShip : Vec3{})) : 0.0f;
        f.belowWorld = ship && finite(shipPos) && pos.y < shipPos.y - 3000.0f;
        prevPos = pos, prevShip = shipPos, havePrev = true;
        static uint32_t loggedProc = 0xFFFFFFFF;
        if (g_ghLife.airborne() && proc != loggedProc) {
            loggedProc = proc;
            LOG("[vr god hands] released Link: action 0x%X (%s%s%s), vertical speed %.1f", proc, f.onBoat ? "on the boat" : "",
                f.onGround ? "on his feet" : "", f.inWater ? "in the water" : !f.onBoat && !f.onGround ? "in the air" : "",
                double(f.vy));
        }
        const god_hands::GodState before = g_ghLife.state;
        g_ghLife.step(f, 1.0f / float(kStepsPerSecond));
        if (g_ghLife.recover) {  // (still falling after kFallTimeout, or out of the world: put over the boat, still falling)
            g_ghLife.recover = false;
            if (ship && finite(shipPos)) {
                st_vec(link + kPos, shipPos + Vec3{0, 150.0f, 0});
                st_vec(link + kOldPos, shipPos + Vec3{0, 150.0f, 0});
                st_vec(link + kSpeed, {0, 0, 0});
                stf32(link + kSpeedF, 0.0f);
                LOG("[vr god hands] Link still falling after %.0f s or out of the world: put back over the boat to land there",
                    double(god_hands::CaptureLifecycle::kFallTimeout));
            }
            gh_fall_from_ship_proc(link, cpu, "still falling");  // (a boat action has no fall: his own, so he lands)
        }
        if (g_ghLife.state != before) {
            if (g_ghLife.state == god_hands::GodState::Landed) {
                gh_fx(f.inWater ? kFxLandWater : kFxLandGround, pos);  // (shown at his next step)
                g_ghLinkSession = false;  // (his own state again: sailing's views as the game has them)
                g_ghLinkThrow = false;
                havePrev = false;
                loggedProc = 0xFFFFFFFF;
                gh_life_changed(f.inWater ? "landed in the water" : f.onBoat ? "landed on the boat" : "landed on his feet");
                for (int h = 0; h < 2; ++h) session().haptic(h, 0.25f, 0.05f);
            } else {
                gh_life_changed(g_ghLife.state == god_hands::GodState::Falling && before == god_hands::GodState::Landing
                                    ? "off again: still in the air"
                                : g_ghLife.state == god_hands::GodState::Landing ? "touching down"
                                : g_ghLife.state == god_hands::GodState::Exiting ? "his own state again"
                                                                                 : "released");
            }
        }
    }
    // (diagnostics) while held: how far his own logic moved him from where he was set, once a second
    if (g_ghLink.held) {
        static auto lastLog = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - lastLog > std::chrono::seconds(1)) {
            lastLog = now;
            const uint32_t proc = ld32(link + kCurProc);
            LOG("[vr god hands] Link held: his own logic moved him %.0f units from the palm this step (action 0x%X%s)",
                double(length(ld_vec(link + kPos) - g_ghLinkTarget)), proc,
                proc >= 0x2B && proc <= 0x3F ? ": swimming, held at the water" : "");
        }
    }
    if (g_ghLinkGetOff) {
        g_ghLinkGetOff = false;
        if (ld32(play() + kPlayPlayerStatus0) & kShipRide) {
            const uint32_t kProcShipGetOffInit = GC(0x02430EC0);  // daPy_lk_c::procShipGetOff_init()
            guest_call(cpu, kProcShipGetOffInit, {link});
            LOG("[vr god hands] Link off the boat (his own jump off it: action 0x%X)", ld32(link + kCurProc));
        }
    }
    if (!g_ghLink.held && g_ghLinkTilted) {  // (let go: upright again, his saved angles too)
        g_ghLinkTilted = false;
        st16(link + kShapeAngleX, 0);
        st16(link + kShapeAngleZ, 0);
        st16(kLinkKeepShapeAngle + 0, 0);
        st16(kLinkKeepShapeAngle + 4, 0);
    }
    // the effects asked for this frame (a capture, a release, a landing): the game's own, made by its emitter manager
    if (g_ghFxN && cpu) {
        static const uint32_t posMem = mem::host_alloc(16, 16);
        const uint32_t manager = ld32(GD(0x1047B2D4));
        if (manager && posMem) {
            const Cpu saved = *cpu;
            for (int i = 0; i < g_ghFxN; ++i) {
                st_vec(posMem, g_ghFx[i].at);
                guest_call(cpu, GC(0x02821448), {manager, posMem, g_ghFx[i].id, 0, uint32_t((g_ghFx[i].id >> 14) & 1), 0, 0});
            }
            *cpu = saved;
            static int logged = 0;
            if (logged++ < 20) LOG("[vr god hands] %d of the game's effects shown (0x%04X first)", g_ghFxN, g_ghFx[0].id);
        }
        g_ghFxN = 0;
    }
    if (!g_ghLink.held && g_ghBoatRide && finite(g_ghRideTarget)) {  // (riding with the carried boat: kept on its deck)
        gh_hold_link_place(link, g_ghRideTarget, radians_to_s16(g_ghRideYaw), 0, 0);
        st_vec(link + kSpeed, {0, 0, 0});
        stf32(link + kSpeedF, 0.0f);
        static auto lastRide = std::chrono::steady_clock::now();
        if (std::chrono::steady_clock::now() - lastRide > std::chrono::seconds(1)) {
            lastRide = std::chrono::steady_clock::now();
            LOG("[vr god hands] Link riding the carried boat (action 0x%X, %s)", ld32(link + kCurProc),
                (ld32(play() + kPlayPlayerStatus0) & kShipRide) ? "still riding it in the game" : "off it in the game");
        }
    }
    if (g_ghLink.held) {
        // swimming while held (in the water when taken, or before the hold kept over it): his swimming put him back on
        // the water's surface each step and he went up and down between it and the hand (the headset, 2026-11-22: his
        // joints 122, 141, then 18 units high). Put in a fall instead (daPy_lk_c::procFall_init 023F6564, type 1, morf
        // 6), the state the hold's place sticks to
        const uint32_t proc = ld32(link + kCurProc);
        if (cpu && proc >= 0x34 && proc <= 0x38) {
            const Cpu saved = *cpu;
            cpu->f[1].ps0 = 6.0;
            guest_call(cpu, GC(0x023F6564), {link, 1});
            *cpu = saved;
            static int logged = 0;
            if (logged++ < 10) LOG("[vr god hands] Link held: out of the water's swimming (action 0x%X -> 0x%X)", proc, ld32(link + kCurProc));
        }
        st_vec(link + kSpeed, {0, 0, 0});
        stf32(link + kSpeedF, 0.0f);
        gh_hold_link_place(link, g_ghLinkTarget, radians_to_s16(g_ghLinkYaw), g_ghLinkTilted ? radians_to_s16(g_ghLinkTiltX) : 0,
                           g_ghLinkTilted ? radians_to_s16(g_ghLinkTiltZ) : 0);
    } else if (g_ghLinkThrow) {
        // the throw (the headset, 2026-11-22: "he just get dropped ... there is no velocity in the throw": logged at
        // 2,500 units/s and dropped all the same): his fall moves him across by his own mNormalSpeed (daPy_lk_c +0x6A14,
        // eased down in procFall) along current.angle.y, and his execute starts by taking his angles back from
        // l_debug_current_angle; speedF and a heading alone were thrown away. All three are given, and speed.y
        g_ghLinkThrow = false;
        gh_fall_from_ship_proc(link, cpu, "let go");  // (his jump off the boat not finished: a fall, so he lands)
        const Vec3 v = g_ghLinkThrowV * (1.0f / float(kStepsPerSecond));  // (units per step)
        const float flat = std::sqrt(v.x * v.x + v.z * v.z);
        stf32(link + kSpeedF, flat);
        stf32(link + kNormalSpeed, flat);
        st_vec(link + kSpeed, {v.x, v.y, v.z});
        if (flat > 0.5f) {
            const uint16_t a = uint16_t(radians_to_s16(game_heading({v.x, 0, v.z})));
            st16(link + kHeading, a);
            st16(kLinkKeepAngle + 2, a);
        }
        if (length(v) > 0.5f)
            LOG("[vr god hands] Link thrown: %.0f units a step across, %.0f up (his own speed and heading set)", double(flat), double(v.y));
    }
}

// the boat's views end as soon as sailing does (a cutscene, a talk, a menu, getting off, another stage...): third
// person, the game's camera. Called each frame and at each pad read
void end_boat_view_unless_sailing() {
    // (2026-11-12, a player's request: "when he exits the menu on the ship he turns to third person, not the view he
    // was using when sailing") a pause of sailing with Link still on the boat (a menu, a talk, a cutscene) keeps the
    // boat's view, and sailing again takes it back (vr_sail_view.h ViewCycle::resume)
    if (g_view.resume_pending()) {
        const SailState s = sail_state();
        if (g_view.resume(sailing_eligible(s), s.riding)) {
            g_freeRoamResumed = g_view.mode == ViewMode::FreeRoam;
            g_head.end_game_camera();
            view_mode_changed("(the boat's view again: sailing resumed)");
        }
        return;
    }
    if (!boat_view_mode(g_view.mode)) return;
    const SailState s = sail_state();
    if (!g_view.update(boat_view_kept(s), s.riding)) return;
    g_head.end_game_camera();
    char why[160];
    std::snprintf(why, sizeof why, "(the boat's views end: %s)", sail_blocker(s));
    view_mode_changed(why);
}

// A conversation's text held in the world in first person (docs/VR_CUTSCENE_TEXT.md, "Conversations in first person";
// asked for in the headset). The game draws it as a flat layout at the centre of the picture, so it followed the head.
// Its direction is taken where the view looks when the conversation begins (game space, so the stick's and the
// view's turns are in it too); each frame the layouts are moved across and up (layout_offset_x / _y, in the picture's
// half widths) to where that direction is in the view now, as a sign at a great distance would be (they are drawn
// alike in both eyes). vr.textHeight still moves it from there. Looking far away moves it out of view
// With the eyes' own projections (the game's UI in its own layer) the layouts stay centred in the UI image and the UI
// layer's quad itself is held in that direction (docs/VR_CUTSCENE_TEXT.md, "Dialogue in the UI layer"): the direction is
// handed over in the headset's tracking space (the game-to-headset turn of this pass: the stick's turns stay in it), and
// the compositor holds the quad there at the display's own head pose. The layouts' offsets had moved the text in the
// picture once a game pass, with the layouts' clip moved apart from it each draw: through Virtual Desktop the text
// showed cut off, then not at all while its box's arrow stayed
struct TalkText { bool active = false; Vec3 dir; } g_talkText;
void talk_text_anchor(const Pose& head, const Quat& headTracking, const Config& c) {
    if (!talk_first_person()) {
        if (g_talkText.active) LOG("[vr] conversation in first person: ended");
        g_talkText.active = false;
        set_talk_text_dir(false);
        return;
    }
    const Vec3 forward = rotate(head.orientation, Vec3{0, 0, -1});
    if (!g_talkText.active) {
        if (!finite(forward)) return;
        g_talkText = {true, normalize(forward)};
        LOG("[vr] conversation in first person: the view stays at Link's eyes, the text %s",
            c.talkTextFollow ? "follows your head" : "held where you look");
    }
    // (vr.talkTextFollow) head-locked, where every other conversation's and cutscene's text is
    if (c.talkTextFollow) {
        set_talk_text_dir(false);
        set_layout_offset_x(0.0f);
        set_layout_offset_y(c.textHeight);
        return;
    }
    if (own_eye_projection()) {
        set_talk_text_dir(true, rotate(headTracking * conjugate(head.orientation), g_talkText.dir));
        set_layout_offset_x(0.0f);
        set_layout_offset_y(c.textHeight);
        return;
    }
    Fov f;
    if (!projection(f)) f = Fov{};
    const Vec3 local = rotate(conjugate(head.orientation), g_talkText.dir);  // (x right, y up, -z ahead)
    float x = 4.0f, y = 0.0f;  // (behind you: out of view)
    if (local.z < -0.05f) {
        const float tx = local.x / -local.z, ty = local.y / -local.z;
        const float l = std::tan(f.left), r = std::tan(f.right), u = std::tan(f.up), d = std::tan(f.down);
        x = (2.0f * tx - (r + l)) / (r - l);
        y = (2.0f * ty - (u + d)) / (u - d);
    }
    set_layout_offset_x(x);
    set_layout_offset_y(y + c.textHeight);
}

namespace {
// (drawn_head_eye) the last camera_draw's head eye, per the camera drawn; the stamp: interp's pass count then
uint32_t g_headEyeCam = 0;
uint64_t g_headEyePass = 0;
bool g_headEyeValid = false;
Vec3 g_headEye{};
}  // namespace
bool drawn_head_eye(uint32_t cam, uint64_t pass, float out[3]) {  // (pass: interp::pass_count)
    if (!g_headEyeValid || !cam || cam != g_headEyeCam || pass > g_headEyePass + 1 || !finite(g_headEye)) return false;
    out[0] = g_headEye.x;
    out[1] = g_headEye.y;
    out[2] = g_headEye.z;
    return true;
}

// the Free Roam Camera with the Cyclos Hands on (2026-11-26, the owner: "when the god hands are out in free roam boat
// view ... the R-stick camera control should go around the players head similar to how first person VR mode works and
// not the boat any more. When hands turn off then the R-stick control camera goes back"): the right stick turns the view
// about the head as in the neck view (HeadController::boat_turn, smooth or snap by vr.turn), not the camera's slide;
// when they go off the view faces the bow again (boat_turn_reset) and the stick slides it as before
bool free_roam_head_turn(const Config& c) {
    return g_view.mode == ViewMode::FreeRoam && aspect::gameplay_camera() && g_ghOn.load() && god_hands_config(c).enabled;
}

CameraOverride::CameraOverride(uint32_t cam) {
    GameWorkTimer workTimer(GameWork::Camera);  // (docs/VR_PERFORMANCE.md: the VR work on the game thread)
    if (cam && cam == g_headEyeCam) g_headEyeValid = false;  // (set again below when the head draws it)
    if (!running() || !cam) return;
    xr::Views v;
    int ahead = 0;
    // the runtime moved the tracking space's origin (a recentre on the headset): recentre the game on it too
    if (session().take_space_changed()) request_recenter(), g_head.end_lean();  // (a cutscene's lean begins again)
    if (!game_views(display_time(&ahead), v, true)) return;
    // (diagnostics, 2026-11-12, "[vr] camera calls per frame (10 s)") the head pose each camera call of a frame locates:
    // located fresh at every call, a frame whose camera is set more than once is drawn with one call's pose and sent with
    // the last one's (the views stored at the end of this function go with its swap). Headset sequence captures had real
    // frames 0.3 to 0.7 degrees off their generated neighbours while the head turned
    {
        static XrTime frameTime = 0;
        static Quat first;
        static int calls = 0;
        static double frameMax = 0;
        static uint64_t frames = 0, multi = 0, callSum = 0;
        static double maxAngle = 0, angleSum = 0;
        static auto since = std::chrono::steady_clock::now();
        auto finish = [&] {
            if (!calls) return;
            ++frames, callSum += uint64_t(calls);
            if (calls > 1) ++multi, angleSum += frameMax, maxAngle = std::max(maxAngle, frameMax);
        };
        if (v.time == frameTime && calls) {
            ++calls;
            const double d = std::min(1.0, std::fabs(double(first.x * v.head.orientation.x + first.y * v.head.orientation.y + first.z * v.head.orientation.z + first.w * v.head.orientation.w)));
            frameMax = std::max(frameMax, 2.0 * std::acos(d) * 57.29578);
        } else {
            finish();
            frameTime = v.time, first = v.head.orientation, calls = 1, frameMax = 0;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - since >= std::chrono::seconds(10) && frames) {
            LOG("[vr] camera calls per frame (10 s): %.2f on average over %llu frames; %llu frames set it more than once, "
                "their head poses apart by %.3f degrees on average, %.3f at most (one call a frame, or 0 apart: the pose "
                "drawn is the pose sent)", double(callSum) / double(frames), (unsigned long long)frames,
                (unsigned long long)multi, multi ? angleSum / double(multi) : 0.0, maxAngle);
            frames = multi = callSum = 0, maxAngle = angleSum = 0, since = now;
        }
    }
    {
        static int previous = -1;
        g_cameraAhead[ahead].fetch_add(1, std::memory_order_relaxed);
        if (previous >= 0 && ahead != previous) g_cameraAheadChanges.fetch_add(1, std::memory_order_relaxed);
        previous = ahead;
    }
    const Config c = config();
    std::lock_guard<std::mutex> lock(g_mutex);
    g_head.begin_frame(int64_t(v.time));  // (a new frame: its view is set below, when it is drawn from the head)
    // (turn smoothing, vr.h view_turn_rate) the view's turn since the last camera, per second of their display times: the
    // mapping's heading (the stick's smooth turn, the view following Link round). First person in play only (third person
    // and the boat's views draw the game's own camera); a change of 20 degrees or more at once is a snap, a recentre or a
    // cut, never smoothed
    {
        static float prevHeading = 0;
        static WorldMapping prevMap;
        static Vec3 prevEyes{};
        static XrTime prevTime = 0;
        static bool have = false;
        const bool play = first_person_play() && !g_thirdPerson.load() && !boat_view_mode(g_view.mode);
        float rate = 0;
        Vec3 velocity{};
        if (play && have && v.time > prevTime) {
            const double dt = double(v.time - prevTime) * 1e-9;
            const float turned = wrap_radians(g_map.heading - prevHeading);
            if (dt > 0 && dt < 0.2 && std::fabs(turned) < 0.35f) rate = float(double(turned) / dt);
            // (movement smoothing) the view's own movement through the game since the last camera: where the mapping puts
            // the head's tracked position now against where the last mapping put it (the head's own movement left out;
            // the room-scale step, which moves the anchor and the origin together, cancels), as metres a second in the
            // tracking space. Not on the boat (its deck moves with the view: shown again, it would slide), and a jump of
            // more than kJump (a door, a warp, a recentre) is none
            constexpr float kJump = 40.0f;  // game units in one camera frame (1.2 m: no walk or run covers it)
            const SailState s = sail_state();
            if (dt > 0 && dt < 0.2 && !s.riding && g_map.unitsPerMetre > 0) {
                // (the first-person view is placed from Link's eyes, anchor(), each frame, not from the mapping's own
                // anchor, which stays where it was calibrated: measured against that one the movement was always 0, a
                // headset run running about read "0.00 m/s" all session, 2026-11-12)
                const Vec3 eyesNow = anchor();
                auto at = [&](const WorldMapping& m, Vec3 eyes) {
                    return eyes + to_game_dir(m, v.head.position - m.origin) * m.unitsPerMetre;
                };
                // (2026-11-12) both at this frame's heading: a turn swings the head's offset from the origin, and measured
                // with the old heading that swing read as movement (up to 1 m of offset, vr.maxHeadOffset) and the generated
                // frames moved by it on top of turning; they now turn about the turn's own pivot (vr::turn_pivot)
                WorldMapping prevAtNow = prevMap;
                prevAtNow.heading = g_map.heading;
                const Vec3 moved = at(g_map, eyesNow) - at(prevAtNow, prevEyes);
                if (finite(moved) && length(moved) < kJump)
                    velocity = rotate(conjugate(game_rotation(g_map)), moved) * float(1.0 / (dt * g_map.unitsPerMetre));
            }
        }
        prevHeading = g_map.heading;
        prevMap = g_map;
        prevEyes = anchor();
        prevTime = v.time;
        have = play;
        // (2026-11-12, after the first generated-frames run showed no change) smoothed over kRateTau: the view's heading
        // and position may change on the game's 30 Hz steps while frames come at 45, so frame to frame the measure went
        // between nothing and one and a half times the turn, and the frames made from it turned unevenly. A snap, a cut or
        // leaving play resets it at once
        constexpr double kRateTau = 0.08;  // seconds
        static float smoothRate = 0;
        static Vec3 smoothVelocity{};
        static XrTime lastSmooth = 0;
        const double sdt = lastSmooth && v.time > lastSmooth ? double(v.time - lastSmooth) * 1e-9 : 0.0;
        lastSmooth = v.time;
        if (!play || !(sdt > 0) || sdt > 0.2) {
            smoothRate = rate;
            smoothVelocity = finite(velocity) ? velocity : Vec3{};
        } else {
            const float k = float(1.0 - std::exp(-sdt / kRateTau));
            smoothRate += (rate - smoothRate) * k;
            if (finite(velocity)) smoothVelocity = smoothVelocity + (velocity - smoothVelocity) * k;
        }
        set_view_turn_rate(smoothRate, v.time);
        set_view_velocity(smoothVelocity);
    }
    // the game camera's heading as its own logic left it (the left stick is relative to it)
    const Vec3 eye = ld_vec(cam + kCamEye), center = ld_vec(cam + kCamCenter);
    if (finite(eye) && finite(center) && length(center - eye) > 1e-3f) {
        g_cameraHeading = game_heading(center - eye);
        g_haveCameraHeading = true;
    }
    // the view at the session's start: vr.startThirdPerson (once; the right stick click toggles it from then on)
    static bool viewChosen = false;
    if (!viewChosen) {
        viewChosen = true;
        if (c.startThirdPerson && !g_thirdPerson.load()) {
            g_view.mode = ViewMode::ThirdPerson;
            view_mode_changed("at the start (vr.startThirdPerson)");
        }
    }
    // the boat (its frame each step) and the boat's views, which end as soon as sailing does
    update_boat();
    end_boat_view_unless_sailing();
    float eyeX[2];
    const xr::Views rendered = as_rendered(v, eyeX);
    const bool gameplay = play_view() && g_link.valid;
    Pose head;
    g_passHeadValid = false;
    ++g_passSerial;
    // smooth turning: this frame's share, over the time since the frame before (g_smoothTurn), before the view is built
    {
        const auto now = std::chrono::steady_clock::now();
        float dt = g_smoothTurn.lastFrame.time_since_epoch().count()
                       ? std::chrono::duration<float>(now - g_smoothTurn.lastFrame).count() : 0.0f;
        g_smoothTurn.lastFrame = now;
        // the frames' predicted display times (as the head's pose is predicted for): the time between them as shown.
        // The time these views were located for, not display_time() again: the render thread may have predicted
        // anew in between, and the turn then went by another interval than the head's pose
        const XrTime shown = v.time;
        if (g_smoothTurn.lastDisplay > 0 && shown >= g_smoothTurn.lastDisplay) {
            const float d = float(double(shown - g_smoothTurn.lastDisplay) * 1e-9);
            if (d < 0.1f) dt = d;  // (0: a second pass for the same frame turns nothing more)
        }
        g_smoothTurn.lastDisplay = shown;
        const bool fresh = std::chrono::duration<float>(now - g_smoothTurn.read).count() < kSmoothTurnStale;
        // the controllers of this frame (the stick for the smooth turn, the hands' poses for the arms below): read only
        // at the game's 30 Hz pad reads, the arms moved in 30 Hz steps in the headset (Quest 3 report: "arm movement
        // fps looks off"; 300 input syncs in 10 s in play against 900 in menus). Every frame while the pad is read in
        // first person (sync_input_locked reads at most every 4 ms)
        const bool padLive = std::chrono::duration<float>(now - g_padReadAt).count() < kSmoothTurnStale;
        // (the Free Roam Camera too: its triggers and stick move it every frame)
        if ((c.turn == Turn::Smooth && fresh && g_smoothTurn.allowed) ||
            (padLive && (!g_thirdPerson.load() || g_view.mode == ViewMode::FreeRoam)))
            sync_input_locked(c);
        const float stickX = g_input.valid ? g_input.hand[1].stickX : 0.0f;  // (the right controller's, as the pad read)
        // (2026-11-12, generated frames and turn smoothing) the frames between the game's (Capped 45, Steady 30) carry
        // on the last frame's turn rate for the refreshes before this one (vr_vulkan.cpp planned_repeats): this frame
        // turns by that for the time they showed and by the stick's new rate only for the rest (its own refresh). Turned
        // by the new rate over the whole interval, a stick let go showed the frames between running on two refreshes and
        // this one jumping back to where the last frame was (a bounce), and a stick pushed showed the view held and then
        // jumping three refreshes' worth at once
        float carried = 0, shownSpan = 0;
        {
            const vr::FrameRate rateMode = c.frameRate;
            const XrDuration period = session().refresh_period();
            const int fps = interp::mode() == 1 ? interp::output_fps() : 30;
            // (Auto Mode: by this frame's own interval, as Turn smoothing's frames are planned there: none while the game
            // keeps up with the headset)
            // (and Capped 90 at its even half, 2026-12-02: as Capped 45, interp::vr_capped_half)
            const bool fixedLow = rateMode == vr::FrameRate::Half || rateMode == vr::FrameRate::Original ||
                                  (rateMode == vr::FrameRate::Full && interp::vr_capped_half());
            const bool autoLow = rateMode == vr::FrameRate::Auto && period > 0 && dt > 0 &&
                                 std::lround(double(dt) * 1e9 / double(period)) >= 2;
            if ((fixedLow || autoLow) && c.turnSmoothing && period > 0 && fps > 0 && dt > 0 &&
                g_smoothTurn.lastRateValid) {
                const int repeats = fixedLow ? std::clamp(int(std::lround(1e9 / double(period) / double(fps))) - 1, 0, 3)
                                             : std::clamp(int(std::lround(double(dt) * 1e9 / double(period))) - 1, 0, 3);
                shownSpan = std::min(dt, float(double(repeats) * double(period) * 1e-9));
                carried = g_smoothTurn.lastRate * shownSpan;
            }
        }
        if (dt > 0) g_smoothTurn.lastRateValid = false;  // (a second pass of the same frame keeps it)
        // the view turned about its anchor, not Link: the neck view, and the Free Roam Camera with the Cyclos Hands on
        const bool boatTurn = g_view.mode == ViewMode::Neck || free_roam_head_turn(c);
        if (c.turn == Turn::Smooth && fresh && g_smoothTurn.allowed && stickX != 0) {
            // (the stick's rate: its turn over the whole interval, over the interval)
            const float full = g_turner.update(stickX, dt, c);
            const float rateNow = dt > 0 ? full / dt : 0.0f;
            const float turn = shownSpan > 0 ? carried + rateNow * (dt - shownSpan) : full;
            if (dt > 0 && !boatTurn) g_smoothTurn.lastRate = rateNow, g_smoothTurn.lastRateValid = true;
            if (boatTurn)
                g_head.boat_turn(turn);  // (the neck view, the Free Roam Camera with the hands: about its anchor, Link not)
            else
                g_head.turn(turn);  // (frame_correct: Link's body turns with it every pass)
            // (generated frames, turn smoothing) the stick's own turn rate for this frame, exactly: the stick and the Turn
            // speed setting (vr.smoothDegreesPerSecond) as the turn just applied, in place of the rate measured from the
            // heading at the frame's start (asked for, 2026-11-12: "make sure the settings are linked in case someone
            // changes their turning speed"; the frames made between the game's showed "the after image of the previous
            // spot you were looking")
            if (dt > 0 && !boatTurn) set_view_turn_rate(rateNow, v.time);
            // (log, every 10 s of turning) the frames turned and their steps: even when each frame turns its share
            static int frames = 0;
            static double sum = 0, most = 0;
            static auto since = now;
            const double deg = std::fabs(turn) * 180.0 / kPi;
            ++frames;
            sum += deg;
            most = std::max(most, deg);
            if (now - since > std::chrono::seconds(10)) {
                LOG("[vr] smooth turn: %d frames turned in 10 s, %.2f degrees a frame on average, %.2f at most", frames,
                    sum / frames, most);
                frames = 0;
                sum = most = 0;
                since = now;
            }
        }
        else if (c.turn == Turn::Smooth && fresh && g_smoothTurn.allowed && !boatTurn && dt > 0) {
            // the stick let go: the turn the frames between already showed kept, not taken back; and the frames after this
            // one hold still (the rate measured from the headings, smoothed, would carry them on for a few frames more and
            // the game's frames would take it back), unless a ladder, ledge or lock-on turns the view
            if (carried != 0) g_head.turn(carried);
            if (!g_head.rig_turn().active) set_view_turn_rate(0.0f, v.time);
        }
        // a ladder, a ledge or a lock-on: the view's base turns to Link by this frame's share (HeadController's rig
        // turn); not while the pad is not read (a pause), as the smooth turn
        if (gameplay && !g_thirdPerson.load() && padLive && g_head.advance_rig_turn(dt) && g_head.rig_turn().lockOn)
            g_body.set(body_yaw_of(g_link.heading, g_map.heading));
    }
    // third person: conducting begun or ended, the head's forward is taken again, so looking ahead shows the game's
    // own camera for it (the Wind Waker's, in front of Link), as an event's does
    static bool wasConducting = false;
    const bool conductingNow = conducting();
    const bool conductingChanged = conductingNow != wasConducting;
    wasConducting = conductingNow;
    if (gameplay && g_view.mode == ViewMode::FreeRoam && g_boat.valid) {
        // the Free Roam Camera (docs/VR_SAILING_VIEWS.md): the tracking space above and behind the boat, moved by the
        // triggers (zoom: left in, right out) and the right stick (slide), following the boat's position and turn as
        // drawn but not its pitch or roll; facing the bow; the head's own pose added in full. Each time it begins it
        // starts again from its first place
        const float t = std::clamp(interp::pass_t(), 0.0f, 1.0f);
        if (g_head.boat_view() != int(ViewMode::FreeRoam)) {
            const bool kept = g_freeRoamResumed;
            g_freeRoamResumed = false;
            if (!kept) g_freeRoam.reset();
            g_freeRoamShown = v.time;
            g_head.begin_boat_view(v.head, int(ViewMode::FreeRoam));
            g_freeRoamHeadTurnWas = false;
            const Vec3 at = g_freeRoam.local(g_boatMeasure.geometry());
            LOG("[vr] free roam: %s at %.0f,%.0f,%.0f in the boat's frame (%s geometry), %.0f units from its middle, slid "
                "%.0f across and %.0f along",
                kept ? "back after the pause, its zoom and slide kept," : "begins", double(at.x), double(at.y), double(at.z),
                g_boatMeasure.kept.measured ? "its measured" : "the default", double(g_freeRoam.distance),
                double(g_freeRoam.slideX), double(g_freeRoam.slideZ));
        }
        // this frame's share of the triggers and the stick: the time between the frames' predicted display times (a
        // second pass of the same frame moves nothing); not while the pad is not read (a pause)
        const bool padLive = std::chrono::duration<float>(std::chrono::steady_clock::now() - g_padReadAt).count() <
                             kSmoothTurnStale;
        if (v.time > g_freeRoamShown) {
            const float dt = std::min(float(double(v.time - g_freeRoamShown) * 1e-9), 0.1f);
            g_freeRoamShown = v.time;
            // (audit, 2026-11-22: "why the god mode camera keep moving up and down on it own when we try to do
            // interactions") the triggers zoom this camera along its diagonal (behind and above the boat: up and down)
            // and the right stick slides it; a full hand on the grip presses the trigger too (the log: "zoomed in as far
            // as it goes" twice in an interaction run), and while a hold kept the camera still the zoom went on unseen
            // and the camera glided to it after. With the God Hands on, the camera stays where it is: zoom and slide wait
            // until they are off
            const bool ghCamStill = g_ghOn.load() && god_hands_config(c).enabled;
            // the Cyclos Hands gone off: the right stick's turns about the head taken back (facing the bow again)
            // (conducting: kept as it was, the view not turned back to the bow by the event)
            const bool conductingHere = boat_view_conducting();
            const bool headTurn = conductingHere ? g_freeRoamHeadTurnWas : free_roam_head_turn(c);
            if (g_freeRoamHeadTurnWas && !headTurn && g_head.boat_turn_reset())
                LOG("[vr] free roam: the Cyclos Hands off: the view faces the bow again, the right stick slides the camera");
            else if (!g_freeRoamHeadTurnWas && headTurn)
                LOG("[vr] free roam: the Cyclos Hands on: the right stick turns the view about your head");
            g_freeRoamHeadTurnWas = headTurn;
            {
                static bool loggedStill = false;
                if (ghCamStill && !loggedStill && (g_input.hand[0].trigger > 0.1f || g_input.hand[1].trigger > 0.1f)) {
                    loggedStill = true;
                    LOG("[vr] free roam: the stick's slide waits while the Cyclos Hands are on; the triggers zoom with their own zoom (reset when they go off)");
                }
                if (!ghCamStill) loggedStill = false;
            }
            if (padLive && g_input.valid && !ghCamStill && !conductingHere) {
                // (the right stick aims an item meanwhile: no slide, g_boatAimStick)
                const Stick slide = g_boatAimStick ? Stick{}
                                                   : dead_zone({g_input.hand[1].stickX, g_input.hand[1].stickY}, c.stickDeadZone);
                const float before = g_freeRoam.distance;
                g_freeRoam.update(g_ghTriggerWait[0].load() ? 0.0f : g_input.hand[0].trigger,
                                  g_ghTriggerWait[1].load() ? 0.0f : g_input.hand[1].trigger, slide.x, slide.y, dt);
                // (log) the zoom's ends, once each time one is reached
                const FreeRoamOffsets& o = kFreeRoam;
                if (before != g_freeRoam.distance &&
                    (g_freeRoam.distance == o.minDistance || g_freeRoam.distance == o.maxDistance))
                    LOG("[vr] free roam: zoomed %s (%.0f units)", g_freeRoam.distance == o.minDistance ? "in as far as it goes"
                                                                                                      : "out as far as it goes",
                        double(g_freeRoam.distance));
            }
        }
        Vec3 at = boat_level_to_world(g_boat, g_freeRoam.local(g_boatMeasure.geometry()), t);
        float heading = wrap_radians(g_boat.heading(t));
        god_hands_camera(at, heading);  // (held still while the God Hands hold or push the boat)
        const Vec3 camAt = at;           // (before the hands' zoom: what is held still)
        {
            // the God Hands' zoom: along the camera's own diagonal (behind and above the boat), within its limits
            const FreeRoamOffsets& o = kFreeRoam;
            g_ghZoomMin = o.minDistance - g_freeRoam.distance;
            g_ghZoomMax = o.maxDistance - g_freeRoam.distance;
            const float z = std::clamp(g_ghZoom.load(), g_ghZoomMin.load(), g_ghZoomMax.load());
            if (z != 0.0f && g_ghOn.load()) {
                const float len = std::sqrt(o.back * o.back + o.up * o.up);
                at = at + rotate(boat_rotation(0.0f, heading, 0.0f), Vec3{0, o.up / len, -o.back / len}) * z;
            }
        }
        if (!finite(at) || !std::isfinite(heading)) return;
        head = g_head.boat_view_pose(v.head, at, heading, c.maxHeadOffset, world_scale());
        GhView gv;
        gv.map = g_head.boat_view_mapping(at, heading, world_scale());
        gv.unitsPerMetre = gv.map.unitsPerMetre;
        god_hands_boat(c, v, gv, at, heading, camAt);
    } else if (gameplay && boat_view_mode(g_view.mode) && g_boat.valid) {
        // one of the boat's views (docs/VR_SAILING_VIEWS.md): the tracking space at its anchor on the boat, blended
        // with the boat as drawn, facing the boat's heading plus the view's; the head's own pose added in full
        const float t = std::clamp(interp::pass_t(), 0.0f, 1.0f);
        const SailAnchor a = sail_anchor(g_view.mode, g_boatMeasure.geometry());
        const Vec3 at = g_boat.to_world(a.local, t);
        const float heading = wrap_radians(g_boat.heading(t) + a.yaw);
        if (g_head.boat_view() != int(g_view.mode)) {
            g_head.begin_boat_view(v.head, int(g_view.mode));
            LOG("[vr] boat view: anchored at %.0f,%.0f,%.0f in the boat's frame (%s geometry), facing %.0f degrees from "
                "its bow", double(a.local.x), double(a.local.y), double(a.local.z),
                g_boatMeasure.kept.measured ? "its measured" : "the default", double(a.yaw * 180.0f / kPi));
        }
        if (!finite(at) || !std::isfinite(heading)) return;
        head = g_head.boat_view_pose(v.head, at, heading, c.maxHeadOffset, world_scale());
    } else if (gameplay && g_thirdPerson.load()) {
        // third person: the game's own camera (its follow, framing and collision), turned by the head relative to
        // where it looked when the view was switched (as in events); the head's position does not move it
        if (!g_head.game_camera() || conductingChanged) g_head.begin_game_camera(yaw_of(v.head.orientation));
        g_head.end_lean();  // (a cutscene after this begins its head movement from where the head is then)
        Vec3 up = ld_vec(cam + kCamUp);
        if (!finite(eye) || !finite(center) || !finite(up) || length(center - eye) < 1e-3f) return;
        // the God Hands in third person: while Link (whom this camera follows) is in their care, the camera stays where
        // it was when they took him (else it went after him round the hand)
        Vec3 camEye = eye, camCenter = center;
        {
            static bool held = false;
            static Vec3 heldEye, heldCenter, heldUp;
            bool holdNow;
            {
                std::lock_guard<std::mutex> lock(g_ghMu);
                holdNow = g_ghOn.load() && g_ghCamHold;
            }
            if (holdNow && !held) heldEye = eye, heldCenter = center, heldUp = up;
            held = holdNow;
            if (held) camEye = heldEye, camCenter = heldCenter, up = heldUp;
        }
        {
            // the God Hands' zoom: the camera along its line to what it looks at (Link), nearer or farther
            const Vec3 line = camEye - camCenter;
            const float d = length(line);
            g_ghZoomMin = -std::max(0.0f, d - kGhThirdNearest);
            g_ghZoomMax = kGhThirdFarthest;
            const float z = std::clamp(g_ghZoom.load(), g_ghZoomMin.load(), g_ghZoomMax.load());
            if (z != 0.0f && g_ghOn.load() && d > 1e-3f) camEye = camCenter + line * ((d + z) / d);
        }
        head = g_head.game_camera_view(camEye, camCenter, up, v.head.orientation);
        if (g_ghOn.load()) {
            GhView gv;
            gv.third = true;
            gv.rot = g_head.game_camera_rotation(camEye, camCenter, up);
            gv.eye = camEye;
            gv.head = v.head.position;
            gv.unitsPerMetre = world_scale();
            god_hands_boat(c, v, gv, camEye, 0.0f, camEye);
        }
    } else if (gameplay) {
        // (a re-anchor waiting for Link to be in your hands after a door, an event or a new stage: below)
        static uint64_t pendingSince = 0;
        if (g_head.end_game_camera()) {
            // first person again after an event, a cutscene or third person (docs/VR_CONTROLS.md, "Tracking"): the
            // event may have moved and turned Link, and you may have walked or turned in the room meanwhile. The view
            // is anchored again at your head, facing his way, as TPVR calibrates at every first-person activation;
            // with the mapping left as it was, his arms reached for controllers away from his body and the hands no
            // longer matched them until a recentre. The camera cuts here anyway, so nothing jumps in view.
            if (g_head.calibrated_for(g_link.link)) {
                recenter(v);
                ++g_reanchors;
                LOG("[vr] first person again: the view anchored at your head, facing Link's way");
                // (a door within a stage is an event: anchored once more when he is in your hands, below)
                pendingSince = std::max<uint64_t>(interp::logic_steps(), 1);
            }
        }
        // a new stage (a door, a cave, a load): anchored again facing Link's model on its first first-person frame,
        // whether or not an event came between (docs/VR_CONTROLS.md, "Facing after a door")
        {
            // (and again once he is first in your hands there, standing or walking in normal play, the door's or the
            // entry's walk over: on the first frame he could still stand as the door left him, facing it, and the view
            // and his body faced the door; asked for, 2026-11-05: "he should enter facing forward towards the open room
            // not back facing the door")
            static char lastStage[9] = {};
            const char* st = stage_name();
            const uint64_t nowStep = interp::logic_steps();
            if (std::strncmp(st, lastStage, 8) != 0) {
                const bool had = lastStage[0] != 0;
                std::strncpy(lastStage, st, 8);
                if (had && g_head.calibrated_for(g_link.link)) {
                    recenter(v);
                    ++g_reanchors;
                    LOG("[vr] new stage %s: the view anchored at your head, facing Link's way", lastStage);
                }
                if (had) pendingSince = nowStep ? nowStep : 1;
            }
            if (pendingSince) {
                const uint32_t l = g_link.link;
                const uint32_t pr = l && g_link.valid ? ld32(l + kCurProc) : 0;
                if (nowStep > pendingSince + 300) {
                    pendingSince = 0;  // (10 s: never in your hands; left as it is)
                } else if (play_view() && (pr == 4 || pr == 6) && g_head.calibrated_for(l)) {
                    pendingSince = 0;
                    recenter(v);
                    ++g_reanchors;
                    LOG("[vr] in your hands (action 0x%X, stage %s): the view and body face his way",
                        pr, lastStage);
                }
            }
        }
        if (!g_head.calibrated_for(g_link.link)) recenter(v);
        {
            // (diagnostics, the input summary) how far the head is from where the view is anchored, horizontally
            const Vec3 d = v.head.position - g_map.origin;
            g_maxLean = std::max(g_maxLean, std::sqrt(d.x * d.x + d.z * d.z));
        }
        head = head_in_game(v, c);
        // the aiming laser every pass (2026-11-15, a player's report: "when you are moving around the laser doesn't keep
        // up with the hook shot location"): it was set only at the game's 30 Hz pad reads (filter_pad_controllers), from
        // the controller and the mapping of that moment, and held for the frames between, while the hookshot in the hand
        // is drawn every frame from the controller of that frame (frame_correct). Now from this pass's controllers (read
        // above) and this pass's mapping (head_in_game just set it), as the hand is drawn
        g_laserPassAt = std::chrono::steady_clock::now();
        update_laser(c, &v);
        g_passHead = head;
        g_passXrHead = v.head;
        g_passHeadValid = true;
        talk_text_anchor(head, v.head.orientation, c);
        {
            // the hands every frame (frame_correct): each controller's wrist target now (this pass's eyes plus its
            // offset, as link_arms aims) against the blend of the two steps' targets the drawn arm is at, and its turn
            const float t = std::clamp(interp::pass_t(), 0.0f, 1.0f);
            for (int side = 0; side < 2; ++side) {
                FrameHand& f = g_frameHand[side];
                const auto& lag = g_lag[side];
                f.valid = false;
                if (!lag.valid || !g_input.valid || !g_input.hand[side].active) continue;
                const Vec3 offset = to_game_dir(g_map, g_input.hand[side].grip.position - v.head.position) * world_scale();
                const Vec3 now = head.position + offset * lag.k;
                const Vec3 drawn = lerp(lag.prev, lag.cur, t);
                f.delta = now - drawn;
                const Quat ctrlNow = to_game_orientation(g_map, g_input.hand[side].aim.orientation);
                f.turn = normalize(ctrlNow * conjugate(slerp(lag.prevRot, lag.curRot, t)));
                f.haveHandNow = lag.haveHand;
                if (lag.haveHand) f.handNow = normalize(ctrlNow * conjugate(lag.curRot) * lag.handRot);
                // (more: a cut or a teleport, not a lag. At 40, running while turning the view went past it (68 to 70
                // units measured in the headset), and those passes drew the hand, and the sword in it, as the animation
                // has it: the sword flickered; cuts and teleports are hundreds of units and more)
                f.valid = finite(f.delta) && length(f.delta) < kFrameHandCut;
                if (!f.valid && finite(f.delta)) {  // (diagnostics: such passes draw the hand as the animation has it)
                    ++g_frameHandFar;
                    g_frameHandFarMax = std::max(g_frameHandFarMax, length(f.delta));
                }
                f.serial = g_passSerial;
            }
        }
        // (diagnostics) WWHD_VR_TRACE_LAG=1: the controller's target now against the drawn one, every 2 s
        if (static const bool traceLag = [] { const char* e = std::getenv("WWHD_VR_TRACE_LAG"); return e && *e == '1'; }();
            traceLag && g_input.valid) {
            static double sum[2] = {}, worst[2] = {};
            static int frames = 0;
            static auto last = std::chrono::steady_clock::now();
            const float t = interp::pass_t();
            for (int side = 0; side < 2; ++side) {
                const auto& lag = g_lag[side];
                if (!lag.valid || !g_input.hand[side].active) continue;
                const Vec3 offset = to_game_dir(g_map, g_input.hand[side].grip.position - v.head.position) * world_scale();
                const Vec3 now = head.position + offset * lag.k;
                const Vec3 drawn = t < 1.0f ? lerp(lag.prev, lag.cur, t) : lag.cur;
                const double m = double(length(now - drawn) / std::max(1.0f, world_scale()));
                sum[side] += m;
                worst[side] = std::max(worst[side], m);
            }
            ++frames;
            if (std::chrono::steady_clock::now() - last > std::chrono::seconds(2)) {
                last = std::chrono::steady_clock::now();
                LOG("[vr] hand lag: the drawn hand's target behind the controller's: left mean %.1f max %.1f cm, right mean "
                    "%.1f max %.1f cm (%d frames)", sum[0] / frames * 100.0, worst[0] * 100.0, sum[1] / frames * 100.0,
                    worst[1] * 100.0, frames);
                sum[0] = sum[1] = worst[0] = worst[1] = 0;
                frames = 0;
            }
        }
    } else {
        // events, title, file select: the game's camera position, turned by the head relative to where it
        // looked when the event began (a cut is a cut; no motion of the game camera is added to the head).
        // Menu scenes (title, file select) are seen from 50 % farther (vr.menuZoomOut) along the same line.
        if (!c.cutsceneFollow) return;
        // Your head's movement is added too (2026-11-16, "the player can't move their head, they are locked into the
        // view"): leaning in, to the side, up or down moves the view from the game's camera, at most kCutsceneLean
        // metres (the set's edges stay out of sight), from where your head was when the event began
        if (!g_head.game_camera()) g_head.begin_game_camera(yaw_of(v.head.orientation));
        if (!g_head.lean_begun()) g_head.begin_lean(v.head.position);
        const Vec3 up = ld_vec(cam + kCamUp);
        if (!finite(eye) || !finite(center) || !finite(up) || length(center - eye) < 1e-3f) return;
        const bool menu = camera_kind(false, stage_name()) == CameraKind::Menu;
        head = g_head.game_camera_view(eye, center, up, v.head.orientation);
        head.position = menu_eye(eye, center, menu ? c.menuZoomOut : c.cutsceneZoomOut);
        constexpr float kCutsceneLean = 0.5f;
        const Vec3 lean = g_head.game_camera_head_offset(eye, center, up, v.head.position, kCutsceneLean, world_scale());
        if (finite(lean)) head.position = head.position + lean;
    }
    if (gameplay && !g_thirdPerson.load()) {
        static bool loggedNear = false;
        if (!loggedNear) {
            loggedNear = true;
            LOG("[vr] first person: the game camera's near plane %.2f, far %.0f units", double(ldf32(cam + 0xCC)),
                double(ldf32(cam + 0xD0)));
        }
    }
    const LookAt la = look_at(head, 100.0f);
    if (!finite(la.eye) || !finite(la.center) || !finite(la.up)) return;
    // (docs/VR_DLSS.md, "History resets") a jump of the drawn view no head or walk makes in a frame (a recentre, a snap
    // turn, an event camera taking over, a teleport): DLSS starts new histories on this frame. Only while DLSS runs
    if (render::view_cuts_wanted()) {
        static Pose lastDrawn{};
        static uint32_t lastCam = 0;
        if (lastCam && (cam != lastCam || motion::view_jump(length(head.position - lastDrawn.position),
                                                            angle_between(lastDrawn.orientation, head.orientation),
                                                            g_map.unitsPerMetre > 0 ? g_map.unitsPerMetre : world_scale())))
            render::note_view_cut();
        lastDrawn = head;
        lastCam = cam;
    }
    for (int i = 0; i < 9; ++i) saved_[i] = ld32(cam + kCamEye + 4 * i);
    saved_[9] = ld16(cam + kCamBank);
    st_vec(cam + kCamEye, la.eye);
    st_vec(cam + kCamCenter, la.center);
    st_vec(cam + kCamUp, la.up);
    st16(cam + kCamBank, 0);
    cam_ = cam;
    written_ = true;
    g_headEyeCam = cam;
    g_headEyePass = interp::pass_count();
    g_headEye = la.eye;
    g_headEyeValid = true;
    g_head.drawn(head.orientation);
    // these views are what this frame shows: they go with its swap to the compositor
    xr::Views stored = rendered;
    stored.heading = g_map.heading;  // (diagnostics: the frames' evenness, vr_vulkan.cpp note_shown)
    stored.hasHeading = true;
    set_frame_views(store_views(stored, double(interp::logic_steps()) + double(interp::pass_t())));
}

CameraOverride::~CameraOverride() {
    GameWorkTimer workTimer(GameWork::Camera);  // (docs/VR_PERFORMANCE.md: the VR work on the game thread)
    if (!written_) return;
    // the game's camera logic continues from its own state, never from the head
    for (int i = 0; i < 9; ++i) st32(cam_ + kCamEye + 4 * i, saved_[i]);
    st16(cam_ + kCamBank, uint16_t(saved_[9]));
}

// ---- Link
// diagnostics (WWHD_VR_TRACE_HELD=1, at most once a second per stage): the held item (mpEquipItemModel) against
// Link's hand joints, and whether its matrices changed between his execute and his draw
uint32_t g_heldHash = 0;
// diagnostics (WWHD_VR_TRACE_HAND=1): Link's right hand joint at his execute and at each draw pass, against his
// position; once a second: how far the hand had moved at the draws since the execute, and how far Link had
void trace_hand_joint(uint32_t link, bool draw) {
    static const bool on = [] { const char* e = std::getenv("WWHD_VR_TRACE_HAND"); return e && *e == '1'; }();
    if (!on || !link) return;
    const uint32_t body = ld32(link + kBodyModel);
    const uint32_t bb = body ? ld32(body + kMtxBlock) : 0;
    const uint32_t bm = bb ? ld32(bb + kMtxBlockMatrices) : 0;
    if (!bm) return;
    const Vec3 hand{float(ldf32(bm + 12 * 48 + 12)), float(ldf32(bm + 12 * 48 + 28)), float(ldf32(bm + 12 * 48 + 44))};
    const Vec3 pos = ld_vec(link + kPos);
    static Vec3 execHand, execPos;
    static int draws = 0, moved = 0;
    static double handMove = 0, posMove = 0, eyeDelta = 0;
    if (!draw) {
        execHand = hand;
        execPos = pos;
        return;
    }
    ++draws;
    const float d = length(hand - execHand);
    moved += d > 0.01f;
    handMove += d;
    posMove += length(pos - execPos);
    const float t = interp::pass_t();
    eyeDelta += double(t);
    static auto last = std::chrono::steady_clock::now();
    if (std::chrono::steady_clock::now() - last < std::chrono::seconds(1)) return;
    last = std::chrono::steady_clock::now();
    LOG("[vr] hand joint: %d draws, %d with the hand moved since the execute (%.2f units on average); Link moved %.2f; "
        "mean pass fraction %.2f", draws, moved, handMove / std::max(1, draws), posMove / std::max(1, draws),
        eyeDelta / std::max(1, draws));
    draws = moved = 0;
    handMove = posMove = eyeDelta = 0;
}
void trace_held(uint32_t link, const char* stage) {
    static const bool on = [] { const char* e = std::getenv("WWHD_VR_TRACE_HELD"); return e && *e == '1'; }();
    if (!on || !link) return;
    const uint32_t model = held_model(link);
    const uint32_t block = model ? ld32(model + kMtxBlock) : 0;
    const uint32_t mtx = block ? ld32(block + kMtxBlockMatrices) : 0;
    const uint16_t count = block ? ld16(block + 0x2C) : 0;
    uint32_t hash = 0;
    for (uint32_t i = 0; mtx && i < uint32_t(count) * 12 && i < 32 * 12; ++i) hash = hash * 31 + ld32(mtx + i * 4);
    const bool draw = stage[0] == 'd';
    static int drawn = 0, changed = 0;
    if (draw) {
        ++drawn;
        changed += hash != g_heldHash;
    } else {
        g_heldHash = hash;
    }
    static auto last = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (draw || now - last < std::chrono::seconds(1)) return;
    last = now;
    const uint32_t body = ld32(link + kBodyModel);
    const uint32_t bb = body ? ld32(body + kMtxBlock) : 0;
    const uint32_t bm = bb ? ld32(bb + kMtxBlockMatrices) : 0;
    auto jp = [](uint32_t m, int j) { return Vec3{float(ldf32(m + j * 48 + 12)), float(ldf32(m + j * 48 + 28)), float(ldf32(m + j * 48 + 44))}; };
    if (!mtx || !bm) {
        LOG("[vr] held: none (equip model %08X)", model);
        return;
    }
    const Vec3 root = jp(mtx, 0);
    const int d = dominant_side(config());
    LOG("[vr] held: model %08X, %u joints, root %.1f from hand 8, %.1f from hand 12; game's hand %d, %s, drawn in hand "
        "%d (%s-handed); sword tip %.1f / root %.1f from it; matrices changed between execute and draw in %d of %d draws",
        model, unsigned(count), double(length(root - jp(bm, 8))), double(length(root - jp(bm, 12))), g_held.gameHand,
        g_held.sword ? "a sword" : "not a sword", g_held.gameHand < 0 ? -1 : kArmJoints[g_jointSet[d]][2],
        d ? "right" : "left", double(length(ld_vec(link + kSwordTop) - root)), double(length(ld_vec(link + kSwordRoot) - root)),
        changed, drawn);
    drawn = changed = 0;
}

// game functions for the physical sword (TPVR's startVrPhysicalSwordCut / updateVrPhysicalSwordCut)
const uint32_t kGameInfo = GC(0x025200D4);            // dComIfG_getGameInfo: + 0x26A4 the collision (cCcS),
constexpr uint32_t kCcS = 0x26A4, kMassS = 0x4EF8;   // + 0x4EF8 the mass collision (grass, bushes)
const uint32_t kCcSSet = GC(0x0200E240);              // cCcS::Set(ccs, obj)
const uint32_t kMassSet = GC(0x02516C14);             // dCcMassS_Mng::Set(mass, obj, 1): as Link's own attacks
const uint32_t kResetAtHit = GC(0x02516138);          // dCcD_GObjInf::ResetAtHit(obj)
const uint32_t kNormalCutAtParam = GC(0x023E5B0C);    // daPy_lk_c::setNormalCutAtParam(link, cutType)
const uint32_t kEnemyWeaponAtParam = GC(0x023ED2CC);  // daPy_lk_c::setEnemyWeaponAtParam(link, strong)
const uint32_t kDeleteEquipItem = GC(0x023DC7AC);     // daPy_lk_c::deleteEquipItem(link, sound)
constexpr uint32_t kCutRight = 3, kCutLeft = 4, kCutThrust = 2;  // procCutR_init / procCutL_init's cut types; 2: procCutF's (CUT_TYPE_CUT_F)

// ---- the Skull Hammer's swing (vr_sword.h, docs/VR_SKULL_HAMMER.md)
constexpr uint32_t kFrameCtrlUnder = 0x5898;  // daPy_lk_c::mFrameCtrlUnder[0] (J3DFrameCtrl: mRate +0, mFrame +4)
constexpr uint32_t kCutType = 0x3AC;          // daPy_py_c::mCutType (0x11 the side swing, 0x12 the front swing)
// after Link's execute: the procedure the hammer's button started for a swing the hand made, its windup skipped once
// (hammer_windup_skip). Not for the button pressed on the controller (the game's own timing) or after 8 steps
void hammer_windup(uint32_t link, uint64_t step) {
    {
        // each of the hammer's swing procedures as it starts (and the attack set), at most a few lines per swing
        static uint32_t loggedProc = 0;
        static bool loggedAttack = false;
        const uint32_t proc = ld32(link + kCurProc);
        const bool attack = (ld32(link + kAtCps) & 1) != 0;
        if ((proc != loggedProc || attack != loggedAttack) && (hammer_swing_proc(proc) || hammer_swing_proc(loggedProc)))
            LOG("[vr] hammer: procedure %X at step %llu (attack %s, cut type %02X)", unsigned(proc),
                (unsigned long long)step, attack ? "set" : "not set", unsigned(ld8(link + kCutType)));
        loggedProc = proc;
        loggedAttack = attack;
    }
    if (g_hammerSkipped) return;
    if (step > g_hammerPressStep + 8 || ld16(link + 0x69B0) != kItemSkullHammer) {
        g_hammerSkipped = true;
        LOG("[vr] hammer: no swing started for the press at step %llu (procedure %X)",
            (unsigned long long)g_hammerPressStep, unsigned(ld32(link + kCurProc)));
        return;
    }
    const uint32_t proc = ld32(link + kCurProc), fc = link + kFrameCtrlUnder;
    const float frame = float(ldf32(fc + 4));
    const WindupSkip k = hammer_windup_skip(proc, frame);
    if (!k.apply) return;
    if (k.endAnimation) stf32(fc, 0.0f);
    else stf32(fc + 4, k.frame);
    g_hammerSkipped = true;
    LOG("[vr] hammer: %s at step %llu (pressed at %llu): %s", proc == kProcHammerSideSwing ? "side swing" : "front swing",
        (unsigned long long)step, (unsigned long long)g_hammerPressStep,
        k.endAnimation ? "its windup ended" : "moved to its hits");
}
// the hammer's button (and a side swing's stick) for the steps a swing presses it
void hammer_press(input::PadState& s, uint64_t step) {
    if (step < g_bFrom || step >= g_bTo) return;
    const uint32_t l = g_link.link;
    if (!l || !g_link.valid || game_item(l) != kItemSkullHammer) return;
    uint8_t items[3];
    for (int i = 0; i < 3; ++i) items[i] = ld8(play() + kPlaySelectItems + i);
    const int b = item_button(items, uint8_t(kItemSkullHammer));
    if (b < 0) {
        static uint64_t logged = ~0ull;
        if (logged != g_bFrom) LOG("[vr] hammer: on no item button (X, Y, R hold %02X %02X %02X): no swing", items[0], items[1], items[2]);
        logged = g_bFrom;
        return;
    }
    s.buttons |= b == 0 ? pad::kX : b == 1 ? pad::kY : pad::kR;
    if (g_hammerStick != 0) {
        s.lx = g_hammerStick;
        s.ly = 0;
    }
}
// a thrust's press (docs/VR_HELD_ITEMS.md, "Thrusts"): the stick held forward with its B, so the game's choice of cut
// (daPy_lk_c::changeCutProc: the stick's direction from Link's facing, or from the target when locked on) is its
// forward thrust (procCutF_init). After the movement, so the stick is that alone for its two steps
void thrust_press(input::PadState& s, uint64_t step) {
    if (step < g_bFrom || step >= g_bTo || !g_bThrust || g_bHammer) return;
    s.lx = 0;
    s.ly = 1.0f;
}
// a downward swing locked on to a target: the game's vertical slash (daPy_lk_c::changeCutProc: locked on, B with the stick
// in the middle, procCutA). The left stick is held in the middle for the press's two steps; walking while swinging gave
// the stick's direction, and with it a side or forward cut (asked for: a vertical swing locked on is the vertical
// slash; docs/VR_CONTROLS.md, "The vertical slash")
void vertical_press(input::PadState& s, uint64_t step) {
    if (step < g_bFrom || step >= g_bTo || g_bThrust || g_bHammer || g_bParry || g_bJump) return;
    const uint32_t l = g_link.link;
    if (!l || !g_link.valid || !ld32(l + kLockOnActor)) return;
    // (a side swing locked on: plain B with the stick as the player holds it, the game's normal combo slash; it held the
    // stick to the swing's side for the side cut until the user asked for the normal attack, 2026-11-04)
    if (g_bVertical) s.lx = s.ly = 0;
}
// test aid (no headset needed): WWHD_VR_TEST_HAMMER=step:kind[,step:kind...] (kind v: a downward swing, l / r: a swing
// to the left / right) makes a full swing of the hammer at those logic steps, as the sword hand's would
void test_hammer(uint64_t step) {
    struct Swing {
        uint64_t step;
        char kind;
    };
    static const std::vector<Swing> swings = [] {
        std::vector<Swing> out;
        const char* e = std::getenv("WWHD_VR_TEST_HAMMER");
        while (e && *e) {
            unsigned long long st = 0;
            char k = 0;
            if (std::sscanf(e, "%llu:%c", &st, &k) == 2 && (k == 'v' || k == 'l' || k == 'r')) out.push_back({st, k});
            e = std::strchr(e, ',');
            if (e) ++e;
        }
        return out;
    }();
    static size_t next = 0;
    while (next < swings.size() && step >= swings[next].step) {
        const Swing w = swings[next++];
        if (!g_held.hammer || g_held.gameHand < 0) {
            LOG("[vr] hammer test: no hammer in the hand at step %llu", (unsigned long long)step);
            continue;
        }
        g_bFrom = step;
        g_bTo = step + 2;
        g_bThrust = false;
        g_hammerStick = hammer_swing_stick(w.kind != 'v', w.kind == 'r' ? 1 : -1);
        g_hammerPressStep = step;
        g_hammerSkipped = false;
        LOG("[vr] hammer test: a full %s at step %llu",
            w.kind == 'v' ? "downward swing" : w.kind == 'r' ? "swing to the right" : "swing to the left", (unsigned long long)step);
    }
}

// A picked-up weapon's (a stick's) tracked base frame: its handle at Link's sword hand as the arm IK posed it
// (mirrored from the game's hand), turned as the controller holds it (g_swordRot), moved by vr.stickOffset*. The frame
// its draw puts it in (weapon_drawing), and, from Link's execute on, its base matrix (place_weapon_base). `rot`, `at`:
// the frame already chosen for the sword hand's grip; false (unchanged) when the handle is not known yet
bool weapon_target(uint32_t link, const Config& c, uint32_t body, Quat& rot, Vec3& at) {
    if (!g_held.handleKnown || !g_held.haveLast) return false;
    const int d = dominant_side(c);
    const int swordHand = kArmJoints[g_jointSet[d]][2];
    const Joint hand = read_joint(body, swordHand);
    if (!finite(hand.pos)) return false;
    const int set = swordHand == kArmJoints[1][2] ? 1 : 0;
    at = hand.pos + rotate(hand.rot, g_held.handleLocal[set]) - rotate(rot, g_held.baseLocal);
    // moved by vr.stickOffset* in the controller's grip space (a little right and towards you by default)
    if (!c.leftHanded && g_input.valid && g_input.hand[d].active)  // right-handed play: where they were set
        at = at + to_game_dir(g_map, rotate(g_input.hand[d].grip.orientation,
                                            Vec3{c.stickOffsetX, c.stickOffsetY, c.stickOffsetZ})) * world_scale();
    return finite(at);
}
// A picked-up weapon's base matrix at its tracked frame, right after Link's execute (whose setItemModel set it from
// his game hand). The weapon's own execute calculates its model from that base, and everything of it follows: its tip
// (daBoko_c's top), what touches fire there and lights it, its flame's particles, and the flame Link's
// getBokoFlamePos reports to torches. Only its draw had been moved to the hand: it caught fire, and showed its flame,
// where the game held it, not where it was seen (reported in the headset: a stick touched to a fire did not light)
void place_weapon_base(uint32_t link, const Config& c) {
    if (ld16(link + 0x69B0) != kItemEnemyWeapon || !g_held.sword || g_held.gameHand < 0 || !c.trackedSword || !c.armIK ||
        g_thirdPerson.load() || !play_view())
        return;
    const uint32_t actor = ld32(link + kKeptEquipActor);
    const uint32_t model = actor ? ld32(actor + kBokoModel) : 0;
    if (!model || model != g_held.model) return;
    uint16_t bn = 0;
    const uint32_t body = matrices_of(ld32(link + kBodyModel), bn);
    if (!body || bn <= 12) return;
    const Grip& grip = g_grip[kArmJoints[g_jointSet[dominant_side(c)]][2] == kArmJoints[1][2] ? 1 : 0];
    if (!grip.valid) return;
    const Joint hand = read_joint(body, kArmJoints[g_jointSet[dominant_side(c)]][2]);
    Quat rot = g_swordRotValid ? g_swordRot : normalize(hand.rot * grip.rot);
    Vec3 at;
    if (!weapon_target(link, c, body, rot, at)) return;
    float m[12];
    for (int i = 0; i < 12; ++i) m[i] = float(ldf32(model + kModelBaseMtx + i * 4));
    Joint base = joint_from_matrix(m);  // (its own scale kept)
    if (!finite(base.pos)) return;
    base.rot = rot;
    base.pos = at;
    matrix_from_joint(base, m);
    for (int i = 0; i < 12; ++i) stf32(model + kModelBaseMtx + i * 4, m[i]);
    g_held.baseWritten = at;
    static uint32_t loggedActor = 0;
    if (loggedActor != actor) {
        loggedActor = actor;
        LOG("[vr] held weapon: its base at the tracked hand from Link's execute on (its tip, fire and flame follow it)");
    }
}

// after Link's step: the bomb he carries in the sword hand, or the one just thrown given the hand's velocity
// (docs/VR_HELD_ITEMS.md, "Bombs in the hand")
void bomb_step(uint32_t link) {
    static uint32_t lastBomb = 0;
    const bool fp = running() && !g_thirdPerson.load() && first_person_play();
    const uint32_t bomb = fp ? carried_bomb(link) : 0;
    // thrown this step (Link's procGrabThrow set the game's lob, 19 forward and 34 up, and let go of it): the hand's
    // velocity instead, along its own heading, held within the throw's limits
    if (lastBomb && bomb != lastBomb && g_bombThrow.pending && g_bombThrow.bomb == lastBomb &&
        interp::logic_steps() - g_bombThrow.step < 60) {
        const float speedF = float(ldf32(lastBomb + kSpeedF)), speedY = float(ldf32(lastBomb + kSpeed + 4));
        if (std::fabs(speedF - 19.0f) < 0.5f && std::fabs(speedY - 34.0f) < 0.5f) {
            const Vec3 v = g_bombThrow.vel * (kBombThrowGain / 30.0f);  // (a second's units to a step's)
            const float forward = std::min(std::sqrt(v.x * v.x + v.z * v.z), kBombMaxForward);
            // (further, asked for in the headset: at 2x a throw went 17-21 forward and nearly flat)
            const float up = std::clamp(v.y + kBombLoft, kBombMinUp, kBombMaxUp);
            if (finite(v) && forward > 1.0f) st16(lastBomb + kHeading, uint16_t(radians_to_s16(std::atan2(v.x, v.z))));
            stf32(lastBomb + kSpeedF, forward);
            stf32(lastBomb + kSpeed + 4, up);
            LOG("[vr] bomb: thrown with the hand (%.1f forward, %.1f up a step; the game's: 19, 34)", double(forward),
                double(up));
        }
        g_bombThrow.pending = false;
    }
    lastBomb = bomb;
    if (!bomb) return;
    // in the sword hand as posed this step (its arm follows the controller while a bomb is carried), a little out from
    // the palm along where the controller points
    uint16_t n = 0;
    const uint32_t body = matrices_of(ld32(link + kBodyModel), n);
    const Config c = config();
    const int d = dominant_side(c);
    const int hand = kArmJoints[g_jointSet[d]][2];
    if (!body || n <= uint32_t(hand) || !g_input.valid || !g_input.hand[d].active) return;
    const Vec3 at = read_joint(body, hand).pos +
                    to_game_dir(g_map, rotate(g_input.hand[d].grip.orientation, Vec3{0, 0, -1})) * kBombInHand;
    if (!finite(at)) return;
    stf32(bomb + kPos, at.x);
    stf32(bomb + kPos + 4, at.y);
    stf32(bomb + kPos + 8, at.z);
    static uint32_t logged = 0;
    if (logged != bomb) {
        logged = bomb;
        LOG("[vr] bomb: in the sword hand (squeeze its grip, let go to throw)");
    }
}

// An arrow let go before the string was drawn (vr_bow.h drop): after the game's shot, each step for at most
// kArrowFallSteps its speed is set (an arrow in flight only moves by its speed: procMove), so it drops out of the hand
// and lands at your feet: kArrowFallForward along the bow, and falling from rest by kArrowFallGravity a step. Only
// while it is still that arrow (an arrow, fpcNm_ARROW_e, not on the bow again)
void arrow_fall_step(uint32_t link) {
    ArrowFall& f = g_arrowFall;
    if (!f.arrow) return;
    const bool same = int16_t(ld16(f.arrow + kActorName)) == 0x1D8 && ld32(link + kKeptEquipActor) != f.arrow;
    if (!same || ++f.steps > kArrowFallSteps) {
        f = {};
        return;
    }
    f.vy = std::max(f.vy - kArrowFallGravity, -kArrowFallMax);
    const Vec3 fwd = length(f.forward) > 1e-3f ? normalize(f.forward) * kArrowFallForward : Vec3{};
    stf32(f.arrow + kSpeed, fwd.x);
    stf32(f.arrow + kSpeed + 4, f.vy);
    stf32(f.arrow + kSpeed + 8, fwd.z);
    stf32(f.arrow + kSpeedF, 0.0f);
}

// (stages 3 and 8, docs/VR_SWORD_COMBAT_PLAN.md) a new sword hit of the last collision check: the blade's speed where it
// struck (vr_sword_motion.h: from the hit's place along the blade as the game saw it, the fastest that point moved in
// the last kImpactWindow), its haptic pulse by that speed, a log line. cps: the attack capsule that hit
constexpr float kImpactWindow = 0.1f;  // seconds (three logic steps: the sweep that made the hit and the step's wait)
constexpr uint32_t kAtGObjRPrm = 0x54;   // dCcD_GObjInf mGObjAt.mRPrm: bit 1, the hit stopped by a shield (deflected)
constexpr uint32_t kAtHitPos = 0x70;     // dCcD_GObjInf mGObjAt.mHitPos (cCcS sets it on a hit)
constexpr uint32_t kAtAtp = 0x14;        // dCcD_GObjInf mAtp: the attack's power
// ---- (2026-11-20, "sword hits no longer register") the hit pipeline traced, step by step, with the game's own data:
// what our capsule attacked with, which actor's collider the game's collision (cCcS) matched it with, whether that
// collider took the hit with our capsule as its attacker (the side the target reads: daTsuboDamage ChkTgHit /
// GetTgHitObj()->GetAtType() & AT_TYPE_SWORD, d_a_tsubo_dmg.cpp), and over the next steps what became of the target:
// its health (fopAc_ac_c health, 0x3A1) or its removal (broken, killed: its process id gone). One log line each
constexpr uint32_t kActorPid = 0x4, kActorHealth = 0x3A1;  // (kActorName above: the profile name)
constexpr uint32_t kObjStts = 0x44, kSttsActor = 0xC, kSttsPid = 0x10;  // dCcD_GObjInf mStts; dCcD_Stts actor, its pid
constexpr uint32_t kObjTgRPrm = 0x1C, kObjTgHitObj = 0x20, kObjAtType = 0x10;  // mObjTg.mRPrm (bit 0: hit), mHitObj
constexpr int kHitTraceSteps = 30;
inline bool guest_ok(uint32_t a, uint32_t n) { return a && !(a & 3) && a >= 0x10000000u && a <= 0x50000000u - n; }
struct HitTrace {
    uint32_t actor = 0, pid = 0;
    int health = 0, steps = 0;
    uint16_t name = 0;
};
std::array<HitTrace, 8> g_hitTraces{};
void trace_hit_begin(uint32_t cps, uint32_t obj, bool physical, int capsule) {
    const uint32_t stts = guest_ok(obj, 0x48) ? ld32(obj + kObjStts) : 0;
    const uint32_t actor = guest_ok(stts, 0x14) ? ld32(stts + kSttsActor) : 0;
    const bool actorOk = guest_ok(actor, 0x3A4);
    const uint32_t pid = actorOk ? ld32(stts + kSttsPid) : 0;
    const uint16_t name = actorOk ? ld16(actor + kActorName) : 0;
    const int health = actorOk ? int(int8_t(ld8(actor + kActorHealth))) : 0;
    const bool tgHit = guest_ok(obj, 0x48) && (ld32(obj + kObjTgRPrm) & 1) != 0;
    const bool byUs = guest_ok(obj, 0x48) && ld32(obj + kObjTgHitObj) == cps;
    LOG("[vr hit] blade hit (%s, capsule %d): attack type %08X power %u -> the game matched it with collider %08X of "
        "actor %08X (profile %04X, pid %u, health %d%s); that collider %s, %s",
        physical ? "the physical sword" : "the game's attack", capsule, ld32(cps + kObjAtType), unsigned(ld8(cps + 0x14)),
        obj, actor, unsigned(name), pid, health, actorOk && ld32(actor + kActorPid) == pid ? "" : ", not a live actor",
        tgHit ? "marked hit" : "NOT marked hit", byUs ? "by our capsule" : "by another attack (or cleared)");
    if (!actorOk || ld32(actor + kActorPid) != pid) return;
    for (auto& t : g_hitTraces)
        if (t.actor == actor && t.pid == pid) return;  // (traced already)
    for (auto& t : g_hitTraces)
        if (!t.actor) {
            t = {actor, pid, health, 0, name};
            return;
        }
}
// once a logic step: what became of the hit targets
void trace_hit_steps() {
    for (auto& t : g_hitTraces) {
        if (!t.actor) continue;
        ++t.steps;
        if (ld32(t.actor + kActorPid) != t.pid) {
            LOG("[vr hit] target %08X (profile %04X): removed %d steps after the hit (broken, killed or picked up)",
                t.actor, unsigned(t.name), t.steps);
            t = {};
            continue;
        }
        const int h = int(int8_t(ld8(t.actor + kActorHealth)));
        if (h != t.health) {
            LOG("[vr hit] target %08X (profile %04X): health %d -> %d, %d steps after the hit", t.actor, unsigned(t.name),
                t.health, h, t.steps);
            t.health = h;
        }
        if (t.steps >= kHitTraceSteps) {
            LOG("[vr hit] target %08X (profile %04X): still there %d steps after the hit, health %d", t.actor,
                unsigned(t.name), t.steps, h);
            t = {};
        }
    }
}

void sword_hit_feedback(const Config& c, uint32_t cps, uint32_t target, int hand, bool physical) {
    trace_hit_begin(cps, target, physical, int((cps - (g_link.link + kAtCps)) / kCpsStride));
    const bool deflected = (ld32(cps + kAtGObjRPrm) & 1) != 0;
    const Vec3 at = ld_vec(cps + kAtHitPos);
    const float f = blade_fraction(g_held.wroteRoot, g_held.wroteTip, at);
    const BladeImpact b = g_swordMotion.peak_impact(f * c.bladeLength, kImpactWindow);
    ImpactHaptic h{c.hapticStrength, 0.06f};
    if (c.swordImpactHaptics && b.valid) h = impact_haptic(b.speed, c.hapticStrength, deflected);
    if (h.amplitude > 0 && running()) session().haptic(hand, h.amplitude, h.seconds);
    ++(physical ? g_physicalHits : g_attackHits);
    LOG("[vr] sword hit: target %08X, %.2f of the way to the tip, %.2f m/s there (%.0f%% across the blade, the sword "
        "turning %.0f degrees/s), power %u, %s, %s; haptic %.2f for %.2f s", target, double(f), double(b.speed),
        double(b.acrossShare * 100.0f), double(b.angularSpeed * 180.0f / kPi), unsigned(ld8(cps + kAtAtp)),
        physical ? "the physical sword" : "the game's attack", deflected ? "deflected" : "not deflected",
        double(h.amplitude), double(h.seconds));
}

void hook_pull_diag_before(uint32_t link);
void hook_pull_diag_after(uint32_t link, Cpu* cpu);
void spring_diag_before(uint32_t link);
void spring_diag_after(uint32_t link);
// Link stands on moving collision (a lift, a moving platform): the game's own test before his step carries him with it
// (daPy_lk_c::execute 0240D204..0240D230: dComIfG_Bgsp()->ChkPolySafe(his ground, Link + 0x4AC), then ChkMoveBG
// 024EEABC; the carry itself, dBgS::MoveBgCrrPos, at 0240D254 and 0240D278). Read after his step: the ground he is on now
constexpr uint32_t kBgsInInfo = 0x12A0, kLinkGround = 0x4AC;
bool on_moving_ground(Cpu* cpu, uint32_t link) {
    if (!cpu || !link) return false;
    const Cpu kept = *cpu;
    bool moving = false;
    if (const uint32_t info = guest_call(cpu, kGameInfo)) {
        const uint32_t bgs = info + kBgsInInfo, ground = link + kLinkGround;
        if (guest_call(cpu, GC(0x02008254), {bgs, ground}) != 0) moving = guest_call(cpu, GC(0x024EEABC), {bgs, ground}) != 0;
    }
    *cpu = kept;
    return moving;
}

// (diagnostics, the final battle: how the fight with Ganondorf goes and why its finish does or does not come) Read from
// his actor (d_a_gnd; HD cking.rpx USA), only on the final battle's stage (GTower), logged on change; nothing written. What the game does:
// - damage_check (021594B0): Zelda's light arrow on his chest (+0x137C) stuns him; sword hits on his head (+0x1250) or
//   body (+0x1120) take health (+0x3A1, s8) by the attack's power; any sword cut counts. Health floors: phase (+0x60C)
//   0 never below 50 from the sword (an arrow at 26..50 sets +0x60D 1: the phase change, action 4); phase 1 never below
//   25 (then phase 2); phase 2 down to 0.
// - damage (02158F10, action 11, the stagger): at its end, health under 25 in phase 2 with Link within 600 units
//   (HIO +0x74) and within 90 degrees of his facing (player_view_check 021547B0): his last attack (action 5).
// - attack_last (02158134, action 5): the wind-up (animation 82) and the swing (81) open the parry of type 4 (+0x172F
//   copied to +0x3C4 each step by daGnd_Execute 02155FE4) past frame 10 of the wind-up and in frames 1..30 of the
//   swing, from any distance (+0x3B4 10000+). A in it: changeSpecialBattle (023E54D4) sets Link +0x3BC bit 0x20000000
//   (no parry move) and his next step goes to action 30 (finish 02158E80): the end. His swing hits in frames 6..10.
// - The prompt (setSpecialBattle 023EC370) needs Link locked on to him and not guarding (checkPlayerGuard 02443728:
//   action 0xC, 0xD, 0x6D or the upper body's guard animation 22/27): a raised shield's locked-on guard (ZR) keeps it shut.
constexpr int16_t kProfGanondorf = 0xF6;
constexpr uint32_t kGndHealth = 0x3A1, kGndAction = 0x3EA, kGndSub = 0x3EC, kGndPhase = 0x60C, kGndPhaseChange = 0x60D;
constexpr uint32_t kGndArrowState = 0x172E, kGndParryNext = 0x172F, kLinkSpecialFlags = 0x3BC;
constexpr uint32_t kLinkFinishFlag = 0x20000000;  // set by the type-4 parry's A (changeSpecialBattle)
constexpr uint32_t kLinkUpperAnime = 0x5888;      // (u16) checkPlayerGuard's guard animations 22 and 27
constexpr float kGndLastAttackReach = 600.0f;
const char* gnd_action_name(int a) {
    switch (a) {
        case 0: return "moving (0)";
        case 4: return "the phase change (4)";
        case 5: return "his last attack (5): the A parry finishes him";
        case 10: return "defending (10)";
        case 11: return "staggered (11)";
        case 20: return "waiting in an event (20)";
        case 21: return "waiting (21)";
        case 30: return "the finish (30)";
        default: return nullptr;
    }
}
bool link_guarding(uint32_t link) {
    const uint32_t proc = ld32(link + kCurProc);
    const uint16_t upper = ld16(link + kLinkUpperAnime);
    return proc == 0xC || proc == 0xD || proc == 0x6D || upper == 22 || upper == 27;
}
void ganon_watch(uint32_t link) {
    static uint32_t ganon = 0;
    static uint64_t scanAt = 0;
    static int lastAction = -1, lastSub = -1, lastHealth = -999, lastPhase = -1, lastParry = -1, lastArrow = -1;
    static bool lastPrompt = false, lastGuard = false, lastFlag = false, lastLocked = false;
    const char* stageNow = stage_name();
    if (!stageNow || std::strncmp(stageNow, kFinalBattleStage, 8) != 0) {
        ganon = 0;
        lastAction = lastSub = lastPhase = lastParry = lastArrow = -1;
        lastHealth = -999;
        return;
    }
    const uint64_t step = interp::logic_steps();
    if (ganon && (step % 15 == 0) && (!gh_actor_live(ganon) || int16_t(ld16(ganon + kActorName)) != kProfGanondorf)) {
        LOG("[vr ganon] Ganondorf %08X gone from the actor list", ganon);
        ganon = 0;
    }
    if (!ganon) {
        if (step < scanAt) return;
        scanAt = step + 30;
        uint32_t n = ld32(kGhActorQueue);
        for (int k = 0; n && k < 2048; k++, n = ld32(n + 8)) {
            if (n < 0x10000000 || n >= 0x50000000) break;
            const uint32_t a = ld32(n + 0xC);
            if (a >= 0x10000000 && a < 0x50000000 && int16_t(ld16(a + kActorName)) == kProfGanondorf) { ganon = a; break; }
        }
        if (!ganon) return;
        lastAction = lastSub = lastPhase = lastParry = lastArrow = -1;
        lastHealth = -999;
        LOG("[vr ganon] Ganondorf found: %08X", ganon);
    }
    const int action = int16_t(ld16(ganon + kGndAction)), sub = int16_t(ld16(ganon + kGndSub));
    const int health = int8_t(ld8(ganon + kGndHealth)), phase = int8_t(ld8(ganon + kGndPhase));
    const int parry = ld8(ganon + kBtAttackType), arrow = int8_t(ld8(ganon + kGndArrowState));
    const Vec3 d = ld_vec(link + kPos) - ld_vec(ganon + kPos);
    const float dist = std::sqrt(d.x * d.x + d.z * d.z);
    const int16_t toLink = int16_t(std::lround(std::atan2(d.x, d.z) * 32768.0 / 3.14159265358979));
    const int facing = std::abs(int(int16_t(toLink - int16_t(ld16(ganon + kShapeAngleY))))) * 180 / 32768;
    const bool locked = ld32(link + kLockOnActor) == ganon, guard = link_guarding(link);
    const uint32_t pl = play();
    const bool prompt = pl && ld8(pl + kPlayDoStatus) == kDoStatusParry;
    const bool flag = (ld32(link + kLinkSpecialFlags) & kLinkFinishFlag) != 0;
    if (health != lastHealth || phase != lastPhase) {
        LOG("[vr ganon] health %d (was %d), phase %d%s; Link %.0f units away, %d degrees off his facing", health,
            lastHealth == -999 ? health : lastHealth, phase,
            phase == 0 ? " (the sword can't take him below 50)" : phase == 1 ? " (not below 25)" : " (down to 0)",
            double(dist), facing);
    }
    if (action != lastAction) {
        const char* name = gnd_action_name(action);
        LOG("[vr ganon] action %s%s (from %d); health %d, phase %d; Link %.0f units away, %d degrees off his facing; "
            "locked on to him %s, guarding %s", name ? name : "", name ? "" : std::to_string(action).c_str(), lastAction,
            health, phase, double(dist), facing, locked ? "yes" : "no", guard ? "yes" : "no");
        // the stagger over without his last attack, when it could have come: why
        if (lastAction == 11 && action != 5 && action != 30 && health < 25 && phase == 2)
            LOG("[vr ganon] the stagger ended without his last attack: it needs Link within %.0f units (%.0f) and within 90 "
                "degrees of his facing (%d)", double(kGndLastAttackReach), double(dist), facing);
    }
    if (sub != lastSub && (action == 5 || action == 30))
        LOG("[vr ganon] action %d step %d (%s)", action, sub,
            action == 5 ? (sub == 1 ? "the wind-up" : sub == 2 ? "the swing" : "begun") : "the finish");
    if (parry != lastParry && parry)
        LOG("[vr ganon] parry of type %d open%s; locked on to him %s, guarding %s, the prompt %s", parry,
            parry == 4 ? " (the finishing one: A ends the fight)" : parry == 1 ? " (the jump over him)" : parry == 2 ? " (the roll round him)" : "",
            locked ? "yes" : "no", guard ? "yes (it keeps the prompt shut)" : "no", prompt ? "up" : "not up");
    if (parry == 4) {
        if (guard != lastGuard || locked != lastLocked || prompt != lastPrompt)
            LOG("[vr ganon] in his last attack: locked on to him %s, guarding %s, the prompt %s", locked ? "yes" : "no (lock on to him)",
                guard ? "yes (the raised shield's guard: no prompt; lower it, lock on with the trigger)" : "no",
                prompt ? "up: A finishes him" : "not up");
    }
    if (flag && !lastFlag) LOG("[vr ganon] the finishing parry taken (Link's flag set): the finish begins");
    if (arrow != lastArrow && lastArrow != -1)
        LOG("[vr ganon] the light arrow's state %d -> %d (1: stunned by it, 2: blocked by him)", lastArrow, arrow);
    lastAction = action, lastSub = sub, lastHealth = health, lastPhase = phase, lastParry = parry, lastArrow = arrow;
    lastPrompt = prompt, lastGuard = guard, lastFlag = flag, lastLocked = locked;
}
void link_executed(uint32_t link, Cpu* cpu) {
    GameWorkTimer workTimer(GameWork::Execute);  // (docs/VR_PERFORMANCE.md: the VR work on the game thread)
    if (link) hook_pull_diag_after(link, cpu);
    if (link) spring_diag_after(link);
    if (link) god_hands_link_step(link, cpu);  // (the God Hands: Link taken off the boat, held, thrown)
    if (link) bomb_step(link);
    if (link) arrow_fall_step(link);
    if (!link) return;
    ganon_watch(link);  // (diagnostics: the final battle, logged on change)
    // (the spin attacks' view turn, asked for: "have the camera follow the sword animation as it turns") the game's own
    // sword tip as his animation put it, taken before this hook writes the tracked blade over it (below): its direction
    // from him, flat
    // Spin speed (vr.spinSpeed; docs/VR_CONTROLS.md, "Spin speed"): at the start of the spin attack, the Hurricane Spin
    // and its end (each sets its animation then), the rate of his lower and upper body's animation (mFrameCtrlUnder[0],
    // mFrameCtrlUpper[0]: mRate first) scaled once; in the Hurricane Spin, the turn the game adds each step (m34EC)
    // scaled by the same. The view follows that frame and that turn (the spin branch), so the animation, his model's
    // turn and the view's stay in step
    {
        constexpr uint32_t kUnderRate = 0x5898, kUpperRate = 0x58B8, kSpinTurn = 0x6934;
        static uint32_t lastProc = 0;
        static int16_t lastTurn = 0;
        const uint32_t proc = ld32(link + kCurProc);
        const float k = std::clamp(config().spinSpeed, 0.5f, 1.0f);
        if (spin_attack_proc(proc) && proc != lastProc && k < 0.999f) {
            for (uint32_t at : {kUnderRate, kUpperRate}) {
                const float rate = float(ldf32(link + at));
                if (std::isfinite(rate) && rate > 0.0f) stf32(link + at, rate * k);
            }
            LOG("[vr] spin speed %.2fx: action 0x%X's animation slowed", double(k), proc);
        }
        if (proc == 0x56 && k < 0.999f) {
            const int16_t turn = int16_t(ld16(link + kSpinTurn));
            if (lastProc == 0x56) {
                const int16_t scaled = int16_t(lastTurn + int16_t(std::lround(float(int16_t(turn - lastTurn)) * k)));
                st16(link + kSpinTurn, uint16_t(scaled));
                lastTurn = scaled;
            } else {
                lastTurn = turn;
            }
        }
        lastProc = proc;
    }
    if (spin_attack_proc(ld32(link + kCurProc))) {
        const Vec3 d = ld_vec(link + kSwordTop) - ld_vec(link + kPos);
        g_gameSwordYaw.store(finite(d) && d.x * d.x + d.z * d.z > 100.0f ? std::atan2(d.x, d.z) : NAN,
                             std::memory_order_relaxed);
    } else {
        g_gameSwordYaw.store(NAN, std::memory_order_relaxed);
    }
    const Config c = config();
    // (before the lock: the game's own code runs for it) the ground he stands on moves him: the room scale's share taken
    const bool carried = running() && on_moving_ground(cpu, link);
    {
        static bool was = false;
        if (carried != was) {
            was = carried;
            LOG("[vr] body under the head: Link %s moving ground (action 0x%X)%s", carried ? "on" : "off", ld32(link + kCurProc),
                carried ? ": the game carries him; his standing steps are taken whole (walls checked before each)" : "");
        }
    }
    std::unique_lock<std::mutex> lock(g_mutex);
    test_wheel(link);
    (void)picto_view();  // (its log, also outside VR)
    const uint64_t step = interp::logic_steps();
    const Vec3 pos = ld_vec(link + kPos);
    if (!finite(pos)) return;
    if (g_link.link != link || !g_link.valid) {
        g_link = {};
        g_link.link = link;
        g_link.prevPos = g_link.pos = pos;
        g_link.turnPrev = g_link.turnCur = g_head.turn_total();
        g_link.valid = true;
        g_head.step_new_link();  // (not blended: his position is not either)
    } else if (step != g_link.step) {
        g_link.prevPos = g_link.pos;
        g_link.pos = pos;
        g_link.roomPush = g_head.step(pos, carried);  // (walls: the origin takes what he took)
        g_link.prevEyeOffset = g_link.eyeOffset;  // (the eye point as drawn at the end of the step before: anchor)
        g_link.prevEyeHeight = g_link.eyeHeight;
        g_link.prevHeading = g_link.heading;
        g_link.eyeBlendSeeded = g_link.offsetSeeded && g_link.heightSeeded;
        g_link.turnPrev = g_link.turnCur;
        g_link.turnCur = g_head.turn_total();  // (his facing takes this step's view: link_executing)
    } else {
        g_link.pos = pos;  // the same step again (true 60's preview): only the latest position
        g_link.roomPush = g_link.roomPush + g_head.step_again(pos, carried);
    }
    // his own movement this step (the game's), without the room-scale move: standing still is still standing
    const Vec3 gameMoved = g_link.pos - g_link.prevPos - g_link.roomPush;
    // Link's eye height without the bob of his animation: a slow follow of his animated eyes (crawling,
    // swimming and climbing change it for good, walking only for a moment)
    const float eye = float(ldf32(link + kEyePos + 4)) - pos.y;
    // the water's surface where he is (swimming: the view stays above it, head_in_game); only in the actions swimming
    // is among (0x2B..0x3F, as below; swimming 0x37), so a water height left from before cannot hold the view on land
    {
        const uint32_t proc = ld32(link + kCurProc);
        g_link.waterY = proc >= 0x2B && proc <= 0x3F ? float(ldf32(link + kWaterY)) : -INFINITY;
    }
    // only a real change of posture moves the camera: the idle animation's breathing (a few units) does not
    const float heightBefore = g_link.eyeHeight;
    const Vec3 offsetBefore = g_link.eyeOffset;
    // Standing in place, the camera does not follow his animations' height (asked for in the headset: it bobbed up and
    // down on its own while he stood): drawing and sheathing the sword, taking out items, conducting, a swing, the end
    // of an event moved his eyes 20 units and more for a moment, past the dead zone, and the camera followed them
    // (measured in a session: 16 of 42 still windows without lifting or carrying, 1 to 7 units a step). Only then: his
    // feet still and his action not a posture the view goes with (crouching and crawling 0x0C..0x12; hanging,
    // swimming, ladders and climbing 0x2B..0x3F). In those, moving, and while catching up after one of them (getting
    // up), the eye height follows as before. A change that lasts while standing (kLastingAway units for kLastingTime s,
    // an action this does not name) is followed too, and logged. Only the VR view's height (and what is measured from
    // it: the arms' reach, the swing's mapping) changes; nothing of the game's
    constexpr float kLastingAway = 15.0f, kLastingTime = 1.0f;
    if (std::isfinite(eye) && eye > 10.0f && eye < 250.0f && step != g_link.step) {
        if (!g_link.heightSeeded) g_link.eyeHeightHeld.reset(eye);
        g_link.heightSeeded = true;
        const uint32_t proc = ld32(link + kCurProc);
        const bool still = length(gameMoved) < 0.5f;
        // The view's height is constant (asked for after a play test, 2026-11-04: "his height should be constant the
        // whole time"; with the shield up, locked on, his battle stance lowered his eyes as he moved and the view went
        // down with them, as if crouching; standing, lasting changes of 52, -21 and 26 units were followed): his
        // standing eye height, taken the first time he stands still (daPyProc_WAIT_e) after a load, for every action
        // but the postures that put his body elsewhere: crawling (0x0D..0x12; not the crouching guard 0x0C, a stance)
        // and hanging, swimming, ladders and climbing (0x2B..0x3F), which the view follows and comes back from
        static uint32_t standLink = 0;
        static float standEye = NAN;
        if (standLink != link) {
            standLink = link;
            standEye = NAN;
        }
        if (!std::isfinite(standEye) && proc == 4 && still) {
            standEye = eye;
            LOG("[vr] first person: the view's height held at his standing eye height, %.1f units", double(eye));
        }
        const bool posture = (proc >= 0x0D && proc <= 0x12) || (proc >= 0x2B && proc <= 0x3F);
        // True size (vr.trueSize): the standing view at your own eye height above his feet, not at his eyes. The
        // anchor is the head's place at the recentre, so with the head's height there (floor-level space) the view is
        // exactly as high above his feet as your eyes are above your floor. Postures still follow his eyes (below)
        float standTarget = standEye;
        if (c.trueSize) {
            const float metres = true_size_eye_metres(g_head.calibrated() && session().stage_space(), c.posture,
                                                      g_head.room().base.y, c.playerHeight);
            standTarget = metres * world_scale();
            static float logged = 0;
            if (std::fabs(logged - standTarget) > 1.0f) {
                logged = standTarget;
                LOG("[vr] first person: True size, the view at %.2f m (%s) above Link's feet: %.1f units (his eyes: %.1f)",
                    double(metres), g_head.calibrated() && session().stage_space() && c.posture == Posture::Standing &&
                    metres == g_head.room().base.y ? "the headset's height above the floor" : "vr.playerHeight",
                    double(standTarget), double(standEye));
            }
        }
        if (std::isfinite(standTarget) && !posture && !parry_move_proc(proc)) {
            g_link.eyeHeightHeld.update(standTarget, 6.0f, kStepSeconds, 0.35f);  // (eased back after a posture)
            g_link.heightFollow = false;
            g_link.heightAway = 0;
        } else if (parry_move_proc(proc)) {
            // (a parry's flip or roll: the view keeps his standing eye height above his feet, which carry the jump;
            // his head turning over in the move is not followed: docs/VR_CONTROLS.md, "Parry attacks")
        } else if (!still || posture || g_link.heightFollow) {
            // as before (and after a posture until the view has caught up with him)
            g_link.eyeHeightHeld.update(eye, 6.0f, kStepSeconds, 0.35f);
            g_link.heightFollow = posture || (still && g_link.eyeHeightHeld.moving);
            g_link.heightAway = 0;
        } else {
            // standing: held against his animations
            const float away = std::fabs(eye - g_link.eyeHeightHeld.value);
            if (away > g_link.heightPeak) {
                g_link.heightPeak = away;
                g_link.heightPeakProc = proc;
            }
            // (not in a conversation in first person: his talking, action 0xAA, moves his eyes 31 to 35 units up and down
            // for seconds at a time, and the view followed each: Quest 3 log, 2026-11-03, six jumps of about 30 cm in one
            // conversation. The height is held until it ends)
            g_link.heightAway = away > kLastingAway && !talk_first_person() && !redead_first_person() ? g_link.heightAway + kStepSeconds : 0.0f;
            if (g_link.heightAway >= kLastingTime) {
                LOG("[vr] first person: eye height follows a lasting change of %.1f units while standing (action 0x%X)",
                    double(eye - g_link.eyeHeightHeld.value), proc);
                g_link.heightFollow = true;
                g_link.heightAway = 0;
                g_link.eyeHeightHeld.update(eye, 6.0f, kStepSeconds, 0.35f);
            } else {
                g_link.eyeHeightHeld.reset(g_link.eyeHeightHeld.value);  // (nothing half-followed kept going)
            }
        }
        g_link.eyeHeight = g_link.eyeHeightHeld.value;
    }
    const float headingBefore = g_link.heading;
    g_link.heading = link_frame_heading(link);
    if (!g_link.headingSeeded) {  // (a new Link: not blended from heading 0)
        g_link.prevHeading = g_link.heading;
        g_link.headingSeeded = true;
    }
    // WWHD_VR_TRACE_LEDGE=1 (also without a headset): his action at each change, and on a ladder or ledge twice a
    // second, with his position, his model's facing, the way he moves and the frame the view uses (degrees)
    static const bool traceLedge = [] { const char* e = std::getenv("WWHD_VR_TRACE_LEDGE"); return e && *e == '1'; }();
    if (traceLedge && step != g_link.step) {
        static uint32_t lastProc = ~0u;
        static int tick = 0;
        const uint32_t proc = ld32(link + kCurProc);
        if (proc != lastProc || (rig_follows_link_proc(proc) && ++tick % 15 == 0)) {
            const float deg = 180.0f / kPi;
            LOG("[vr] ledge facts: proc 0x%X%s at %.0f %.0f %.0f facing %.0f travel %.0f frame %.0f", proc,
                proc != lastProc ? " (new)" : "", double(pos.x), double(pos.y), double(pos.z),
                double(s16_to_radians(int16_t(ld16(link + kShapeAngleY))) * deg),
                double(s16_to_radians(int16_t(ld16(link + kHeading))) * deg), double(g_link.heading * deg));
            lastProc = proc;
        }
    }
    // where his eyes are horizontally: the head joint of this step's animation (the first-person collapse happens
    // later, in his draw) plus his eyes' distance in front of it along his heading, filtered so the bob of running
    // does not sway the view. That distance is the game's own eye point (eyePos, whose height is used above) in front
    // of the head joint, measured while he looks ahead: about 18 units (his big head; the joint is at its back). It was
    // a fixed 4 units: the camera sat in the middle of his head, 14 units behind his eyes, and looking down showed his
    // shoulders and chest from straight above, too close to see the rest of his body (docs/VR_FIRST_PERSON_CAMERA.md).
    if (step != g_link.step) {
        const uint32_t body = ld32(link + kBodyModel);
        const uint32_t block = body ? ld32(body + kMtxBlock) : 0;
        const uint32_t mtx = block ? ld32(block + kMtxBlockMatrices) : 0;
        if (mtx && ld16(block + 0x2C) > kHeadJointIndex) {
            const Vec3 head{float(ldf32(mtx + kHeadJointIndex * 48 + 12)), float(ldf32(mtx + kHeadJointIndex * 48 + 28)),
                            float(ldf32(mtx + kHeadJointIndex * 48 + 44))};
            {
                const Vec3 fwd = heading_dir(g_link.heading), right = heading_right(g_link.heading);
                const Vec3 e = ld_vec(link + kEyePos) - head;
                float sample = 0;
                if (eye_forward_sample({dot(e, fwd), dot(e, right), e.y}, sample)) {
                    if (!g_link.forwardSeeded) g_link.eyeForward.reset(sample);
                    g_link.forwardSeeded = true;
                    g_link.eyeForward.update(sample, 2.0f, kStepSeconds, 0.5f);
                }
            }
            g_link.headToEye = ld_vec(link + kEyePos) - head;  // where his animated head faces (rig_facing)
            const float eyeForward = g_link.forwardSeeded ? g_link.eyeForward.value : kEyeForwardDefault;
            Vec3 target = Vec3{head.x - pos.x, 0, head.z - pos.z} + heading_dir(g_link.heading) * eyeForward;
            if (finite(target) && length(target) < 40.0f) {
                const Vec3 fwd = heading_dir(g_link.heading), right = heading_right(g_link.heading);
                const Vec3 local{dot(target, right), 0, dot(target, fwd)};
                if (!g_link.offsetSeeded) g_link.eyeOffsetHeld.reset(local);
                g_link.offsetSeeded = true;
                // (a parry's flip or roll: his eyes kept in front of him as they were, not his head's arc)
                if (!parry_move_proc(ld32(link + kCurProc))) g_link.eyeOffsetHeld.update(local, 4.0f, kStepSeconds, 0.2f);
                // plus the player's own setting (vr.eyeForward, metres; 0 = his eyes), after the hold so that any
                // change of it moves the view at once
                const Vec3 eyesNow = right * g_link.eyeOffsetHeld.value.x +
                                     fwd * (g_link.eyeOffsetHeld.value.z + c.eyeForward * world_scale());
                // the eye point while his body turns to follow the head (Link standing): held where it was when the
                // turn began, then a glide to his eyes after it (about half a second). Turning him in place swung
                // his eyes, 18 units in front of his centre, round it with the turn: the view slid sideways with every
                // body turn (docs/VR_BODY_FOLLOW.md, "The view while the body turns")
                // ...and while the game turns him at once with his feet still (grabbing, talking, opening a chest,
                // locking on: measured 37 units of the view in one step while he picked something up, the eye point
                // swung round his centre to the other side): held the same way
                const bool feetStill = length(gameMoved) < 0.5f;
                // (turned about his eyes with the head this step: room_scale_move. Only a turn of the game's own on
                // top of the facing he was given is a jump)
                float aboutFacing = 0;
                const bool aboutEyes = g_head.take_turned_about_eyes(aboutFacing);
                const float facingFrom = aboutEyes ? aboutFacing : headingBefore;
                const bool facingJumped = feetStill && g_link.offsetSeeded &&
                                          std::fabs(wrap_radians(g_link.heading - facingFrom)) > kFacingJump;
                static int jumpsLogged = 0;
                if (facingJumped && !g_link.eyeHold && jumpsLogged < 20 && ++jumpsLogged)
                    LOG("[vr] first person: Link turned %.0f degrees at once (action 0x%X): the eye point held, then glides",
                        double(std::fabs(wrap_radians(g_link.heading - headingBefore)) * 180.0f / kPi), ld32(link + kCurProc));
                if (aboutEyes && !facingJumped) {
                    g_link.eyeOffset = eyesNow;  // (his eyes are where they were: his position moved instead)
                    g_link.eyeHold = g_link.eyeGlide = false;
                } else if ((g_body.following && (body_follow_proc(ld32(link + kCurProc)) || conducting_first_person(link))) ||
                           facingJumped || redead_first_person()) {
                    // (a ReDead holding him: the game turns him and bends him over, the eye point stays where it was)
                    if (!g_link.eyeHold) {
                        g_link.eyeHold = true;
                        g_link.eyeHoldPoint = pos + offsetBefore;
                    }
                    g_link.eyeOffset = Vec3{g_link.eyeHoldPoint.x - pos.x, 0, g_link.eyeHoldPoint.z - pos.z};
                    g_link.eyeGlide = true;
                } else if (g_link.eyeGlide) {
                    g_link.eyeHold = false;
                    const float k = 1.0f - std::exp(-kStepSeconds / 0.15f);
                    g_link.eyeOffset = lerp(g_link.eyeOffset, eyesNow, k);
                    if (length(g_link.eyeOffset - eyesNow) < 0.25f) {
                        g_link.eyeOffset = eyesNow;
                        g_link.eyeGlide = false;
                    }
                } else {
                    g_link.eyeOffset = eyesNow;
                }
                if (!finite(g_link.eyeOffset) || length(g_link.eyeOffset - eyesNow) > 60.0f) {  // (a teleport: his eyes)
                    g_link.eyeOffset = g_link.prevEyeOffset = eyesNow;  // (not blended across it)
                    g_link.eyeHold = g_link.eyeGlide = false;
                }
                if (!g_link.eyeOffsetLogged || (g_link.forwardSeeded && !g_link.forwardLogged)) {
                    g_link.eyeOffsetLogged = true;
                    g_link.forwardLogged = g_link.forwardSeeded;
                    LOG("[vr] first person: eyes %.1f units ahead of Link's feet (head joint %.1f + %.1f forward)",
                        double(length(target)), double(length(Vec3{head.x - pos.x, 0, head.z - pos.z})), double(eyeForward));
                }
            }
        }
    }
    if (step != g_link.step && length(gameMoved) < 1e-3f) {
        g_link.stillDrift = std::max(g_link.stillDrift, std::fabs(g_link.eyeHeight - heightBefore) +
                                                            length(g_link.eyeOffset - offsetBefore));
        g_link.stillHeight = std::max(g_link.stillHeight, std::fabs(g_link.eyeHeight - heightBefore));
        static const bool traceEyes = [] { const char* e = std::getenv("WWHD_VR_TRACE_EYES"); return e && *e == '1'; }();
        if (traceEyes)
            LOG("[vr] eyes: height %.2f (animated %.2f) offset %.2f %.2f", double(g_link.eyeHeight), double(eye),
                double(g_link.eyeOffset.x), double(g_link.eyeOffset.z));
        if (++g_link.stillSteps == 300) {
            LOG("[vr] first person: camera base moved %.2f units at most in 10 s of Link standing still (height %.2f); "
                "his animations moved his eyes up to %.1f units from it (action 0x%X), not followed",
                double(g_link.stillDrift), double(g_link.stillHeight), double(g_link.heightPeak), g_link.heightPeakProc);
            g_link.stillHeight = 0;
            g_link.stillSteps = 0;
            g_link.stillDrift = 0;
            g_link.heightPeak = 0;
            g_link.heightPeakProc = 0;
        }
    }
    measure_held(link);
    place_weapon_base(link, c);
    trace_held(link, "execute");
    hammer_windup(link, step);
    // the sword's state from the game's facts of this step (its model on a hand, an attack set) and the draw asked for
    {
        static uint32_t machineLink = 0;
        if (machineLink != link) {
            machineLink = link;
            g_sword.reset();
        }
        if (step != g_link.step) {
            const bool inHand = g_held.sword && g_held.gameHand >= 0;
            const bool attacking = (ld32(link + kAtCps) & 1) != 0;
            const SwordState before = g_sword.state;
            g_sword.update(inHand, attacking, g_drawRequested, kStepSeconds);
            g_drawRequested = false;
            if (g_sword.state != before)
                LOG("[vr] sword: %s -> %s at step %llu", sword_state_name(before), sword_state_name(g_sword.state),
                    (unsigned long long)step);
            // no hit unless the sword is held for an attack (not sheathed, not the draw's own slash): the attack's
            // capsules are switched off before the game's collision check of this step (first person only)
            if (!g_sword.hits_allowed() && sword_gates() && attacking) {
                for (int i = 0; i < 3; ++i) {
                    const uint32_t cps = link + kAtCps + i * kCpsStride;
                    st32(cps, ld32(cps) & ~1u);
                }
            }
        }
    }
    trace_hand_joint(link, false);
    // (diagnostics) WWHD_VR_TRACE_SKELETON=1: every joint of his body in his own frame (forward, right, up from his
    // feet) and his game eye point, every 5 s (where the camera sits against his body: docs/VR_FIRST_PERSON_CAMERA.md)
    if (static const bool traceSkel = [] { const char* e = std::getenv("WWHD_VR_TRACE_SKELETON"); return e && *e == '1'; }();
        traceSkel && step % 150 == 0 && step != g_link.step) {
        uint16_t n = 0;
        if (const uint32_t m = matrices_of(ld32(link + kBodyModel), n)) {
            const Vec3 fwd = heading_dir(g_link.heading), right = heading_right(g_link.heading);
            auto local = [&](Vec3 p) { const Vec3 r = p - pos; return Vec3{dot(r, fwd), dot(r, right), r.y}; };
            const Vec3 e = local(ld_vec(link + kEyePos));
            LOG("[vr] skeleton: game eye point fwd %.1f right %.1f up %.1f; camera eyes fwd %.1f up %.1f", double(e.x),
                double(e.y), double(e.z), double(dot(g_link.eyeOffset, fwd)), double(g_link.eyeHeight));
            for (int j = 0; j < n; ++j) {
                const Vec3 p = local(read_joint(m, j).pos);
                LOG("[vr] skeleton: joint %d fwd %.1f right %.1f up %.1f", j, double(p.x), double(p.y), double(p.z));
            }
        }
    }
    // (diagnostics) WWHD_VR_DUMP_LINK=dir: Link's actor every 2 s, to compare states (sword sheathed, drawn)
    if (static const char* dumpDir = std::getenv("WWHD_VR_DUMP_LINK"); dumpDir && step % 60 == 0 && step != g_link.step) {
        char path[512];
        std::snprintf(path, sizeof path, "%s/link_%06llu_%s.bin", dumpDir, (unsigned long long)step,
                      g_held.sword && g_held.gameHand >= 0 ? "sword" : "none");
        if (FILE* f = std::fopen(path, "wb")) {
            std::fwrite(mem::ptr(link), 1, 0x7400, f);
            std::fclose(f);
        }
    }
    g_link.step = step;
    if (!running() || !g_head.calibrated()) return;

    // (diagnostics, 2026-11-07: "sidle took 2 attempts") the game sidles on the step A goes down only while its A action
    // is SIDLE (do status 0x10: setDoStatus, from setFrontWallType's 2: Link's collision pushed by a wall this step and
    // a line along his facing reaching it). Logged: each A press with the status then, and the status's changes to and
    // from SIDLE (at most 200 lines), with what decides it
    {
        static int lines = 0;
        static uint8_t lastStatus = 0;
        const uint32_t pl = play();
        if (pl && lines < 200) {
            const uint8_t status = ld8(pl + kPlayDoStatus);
            const bool press = (ld8(link + 0x690D) & 1) != 0;  // daPy_lk_c::mItemTrigger: doTrigger()
            const bool sidleChange = (status == 0x10) != (lastStatus == 0x10);
            if (press || sidleChange) {
                ++lines;
                LOG("[vr] sidle diag: %s at step %llu: A action %02X (was %02X), front wall type %u, wall hit %d, action 0x%X, "
                    "stick %.2f, facing %.0f (moving %.0f) degrees",
                    press ? "A pressed" : status == 0x10 ? "SIDLE offered" : "SIDLE gone", (unsigned long long)step, status,
                    lastStatus, unsigned(ld8(link + 0x68D5)), (ld32(link + 0x80C + 0x28) & 0x10) ? 1 : 0, ld32(link + kCurProc),
                    double(ldf32(link + 0x6A08)), double(s16_to_radians(int16_t(ld16(link + kShapeAngleY))) * 57.29578f),
                    double(s16_to_radians(int16_t(ld16(link + kHeading))) * 57.29578f));
            }
            lastStatus = status;
        }
    }
    // Sidle on A while its prompt was just up (docs/VR_CONTROLS.md, "Sidle"). The game offers SIDLE only on a step that
    // Link's collision was pushed by the wall in front of him (setFrontWallType's 2: ChkWallHit), and reads A on that
    // same step (checkNextAction: doTrigger with the do status SIDLE). With a GamePad the stick is held into the wall
    // while A is pressed; in first person you walk up to the wall, let go of the stick and press A, and the push, and
    // the offer with it, was gone by then: A did nothing, or took two tries (a player, 2026-11-09: "when press A to sidle
    // shows up when player presses A it should automatically put you into sidle mode"). Now A pressed within
    // kSidleGrace steps of the offer, with nothing else for A to do (do status blank), Link standing or walking where
    // it was offered, starts it as the game would: procWHideReady_init(0, &m3724), the wall's point and angle (m352C)
    // kept from that offer
    {
        constexpr uint64_t kSidleGrace = 30;     // steps (1 s)
        constexpr float kSidleStay = 25.0f;      // game units from where it was offered
        const uint32_t kProcWHideReadyInit = GC(0x023ED788);  // daPy_lk_c::procWHideReady_init(u32, cXyz*)
        constexpr uint32_t kWallPoint = 0x732C;  // m3724: the wall's point setFrontWallType found
        static uint64_t offeredStep = 0;
        static Vec3 offeredAt{};
        const uint32_t pl = play();
        if (pl) {
            const uint8_t status = ld8(pl + kPlayDoStatus);
            const uint32_t proc = ld32(link + kCurProc);
            const Vec3 at = ld_vec(link + kPos);
            if (status == 0x10) {
                offeredStep = step;
                offeredAt = at;
            } else if ((ld8(link + 0x690D) & 1) && status == 0 && offeredStep && step > offeredStep &&
                       step - offeredStep <= kSidleGrace && proc >= 4 && proc <= 6 && first_person_play() &&
                       !locked_on(link) && !carries_overhead(link)) {
                Vec3 d = at - offeredAt;
                d.y = 0;
                if (length(d) <= kSidleStay) {
                    guest_call(cpu, kProcWHideReadyInit, {link, 0, link + kWallPoint});
                    LOG("[vr] sidle: A %llu steps after its prompt (gone: Link no longer pushing the wall): started",
                        (unsigned long long)(step - offeredStep));
                    offeredStep = 0;
                }
            }
        }
    }
    // The shout on ZL with empty hands (asked for, 2026-11-11: "when the player is empty handed and uses ZL it should use
    // the shout command"): the game's call, procCall_init (Link's hand to his mouth, ANM_YOBU, and his "Hoi!", voice
    // 0x2A), which the game itself offers only on R with a partner about (daPyFlg1_NPC_CALL_COMMAND). A press of ZL by the
    // trigger (not the raised shield's hold), Link's hands empty (no sword drawn, no item, nothing carried), and, after
    // kShoutWait steps, nothing locked on (the press found no target) and Link standing, walking or in the target-less
    // walk (procAtnMove 7): he calls out once for the press; still held, the game takes ZL back when the call ends
    {
        constexpr uint64_t kShoutWait = 3;  // steps (0.1 s: the lock-on comes on the press's step or the next)
        const uint32_t kProcCallInit = GC(0x023EE208);  // daPy_lk_c::procCall_init()
        static bool zlWas = false;
        static uint64_t pressedAt = 0;
        const bool zl = g_padZL && !g_padZLShield;
        if (zl && !zlWas) pressedAt = step;
        zlWas = zl;
        if (pressedAt && step >= pressedAt + kShoutWait) {
            const uint32_t proc = ld32(link + kCurProc);
            const bool idle = proc >= 4 && proc <= 7;
            if (first_person_play() && !locked_on(link) && idle && game_item(link) == 0x100 /* kItemNone */ && !carries_overhead(link)) {
                guest_call(cpu, kProcCallInit, {link});
                LOG("[vr] shout: ZL with empty hands and nothing to lock onto: Link calls out (action 0x%X)", proc);
            }
            pressedAt = 0;
        }
    }
    // (diagnostics, the blocking audit, 2026-11-10; docs/VR_CONTROLS.md, "Blocking") the game's guard as it decides it
    // (daPy_lk_c::checkPlayerGuard: the shield-up guard pose ATNG / ATNGHAM on the upper body, the crouching guard, the
    // guard slides), each attack it blocked (mCyl's TG shield hit, daPy_lk_c::checkSuccessGuard) and each hit taken, with
    // the view, the lock-on and what held ZL (the shield raised, or the trigger)
    {
        constexpr uint32_t kUpperMove2Anim = 0x5868 + 2 * 0x10;  // m_anm_heap_upper[UPPER_MOVE2_e].mIdx (u16)
        constexpr uint32_t kCylTgHit = 0x765C + 0x98;           // mCyl.mGObjTg.mRPrm: bit 1, a shield hit
        const uint32_t proc = ld32(link + kCurProc);
        const uint16_t upper = ld16(link + kUpperMove2Anim);
        const bool guard = upper == 0x16 || upper == 0x1B || proc == 0x0C || proc == 0x0D || proc == 0x6D;
        const bool locked = locked_on(link);
        const char* view = g_thirdPerson.load() ? "third person" : "first person";
        const char* zl = g_padZL ? (g_padZLShield ? "the shield raised" : "the trigger") : "nothing";
        static bool guardWas = false;
        static int guardLines = 0;
        if (guard != guardWas && guardLines < 400) {
            ++guardLines;
            LOG("[vr] guard: %s (%s, %s; ZL held by %s, action 0x%X)", guard ? "up, blocking from the front" : "down", view,
                locked ? "locked on" : "not locked on", zl, proc);
        }
        guardWas = guard;
        static uint32_t blockedSeen = 0;
        if ((ld32(link + kCylTgHit) & 2) != 0) {
            if (blockedSeen++ < 400) LOG("[vr] guard: an attack blocked by the shield (%s, %s)", view, locked ? "locked on" : "not locked on");
        }
        static int lifeWas = -1;
        if (const uint32_t sb = save_base()) {
            const int life = ld16(sb + kSaveLife);
            if (lifeWas >= 0 && life < lifeWas)
                LOG("[vr] guard: Link hit, %d quarter hearts lost (%s, %s, guarding %s; ZL held by %s, action 0x%X)", lifeWas - life,
                    view, locked ? "locked on" : "not locked on", guard ? "yes" : "no", zl, proc);
            lifeWas = life;
        }
    }
    // parry attacks (docs/VR_CONTROLS.md, "Parry attacks"): the window and its move, a few reads a step
    {
        const uint32_t proc = ld32(link + kCurProc);
        const uint32_t pl = play();
        const bool ready = first_person_play() && ld32(link + kLockOnActor) != 0 && pl &&
                           ld8(pl + kPlayDoStatus) == kDoStatusParry;
        if (ready && !g_parry.ready) {
            LOG("[vr] parry: the window is open (locked on): A parries");
            // a full swing just before it opened: the parry's press now (kParryBuffer)
            // (any swing's start or full swing: g_parry.lastSwing)
            if (kParryBySwing && g_parry.lastSwing && step >= g_parry.lastSwing && step - g_parry.lastSwing <= kParryBuffer &&
                !(g_bParry && step < g_bTo)) {
                g_bFrom = step;
                g_bTo = step + 3;
                g_bParry = true;
                g_bThrust = g_bVertical = g_bHammer = false;
                LOG("[vr] parry: a swing %llu steps before the window opened: A now",
                    (unsigned long long)(step - g_parry.lastSwing));
            }
        }
        // The parry on its own (asked for, 2026-11-09: "when player is prompted by A the game should auto roll for the
        // player and track the enemy ... and then the game should just complete the attack on its own"): while the
        // window is open in first person and Link is not yet in a parry's move, A is pressed for him, 2 steps down and
        // 1 up, again until the move begins (the game takes A only with the enemy's attack frame past its window's
        // start: some presses did nothing, 2026-11-05). The lock-on and the view hold on the enemy through the move
        // (LockOnView), and the finishing cut is the game's own (parry_cut_wait: kParryAutoCut)
        // (2026-11-10, asked for in the headset: "parry is happening automatically, the player needs to press A first for
        // it to trigger") Only once the player has pressed A in the window (the physical A, the sword hand's primary
        // button, by its action: never the presses below): that press is latched, and A is pressed for him until the move
        // begins or the window closes
        static bool parryLatched = false, playerAWas = false;
        const bool playerA = g_input.valid && (g_input.held & (1u << int(c.leftHanded ? Action::OffPrimary : Action::MainPrimary))) != 0;  // (the right controller's A, as the boat's hop reads it)
        if (!ready || parry_move_proc(proc)) {
            parryLatched = false;
        } else if (playerA && !playerAWas && !parryLatched) {
            parryLatched = true;
            LOG("[vr] parry: A pressed in the window: the parry taken (A held for you until the move begins)");
        }
        playerAWas = playerA;
        if (parryLatched && ready && !parry_move_proc(proc) && step > g_bTo) {
            static uint64_t windowLogged = ~0ull;
            g_bFrom = step;
            g_bTo = step + 2;
            g_bParry = true;
            g_bThrust = g_bVertical = g_bHammer = g_bJump = false;
            if (windowLogged + 60 < step || windowLogged == ~0ull) {
                LOG("[vr] parry: A pressed for you after yours (the move the game's; its finishing cut your swing)");
                windowLogged = step;
            }
        }
        // the cue, the game's prompt not being shown: a pulse on the sword hand as it opens, a light one every 1/3 s
        if (ready) {
            if (g_parry.readySteps % 10 == 0)
                session().haptic(dominant_side(c), g_parry.readySteps ? c.hapticStrength * 0.5f : c.hapticStrength,
                                 g_parry.readySteps ? 0.03f : 0.08f);
            ++g_parry.readySteps;
        } else {
            g_parry.readySteps = 0;
        }
        // (diagnostics: A newly pressed in the window and no parry's move four steps on: what stood in its way.
        // changeSpecialBattle 023E5400 parries on A's press with the prompt the parry's and the enemy's attack frame
        // past its window's start; a play test's A presses in 7 of 13 windows did nothing, 2026-11-05)
        {
            static bool aWas = false;
            static uint64_t aStep = 0;
            static uint32_t aProc = 0;
            static float aNow = 0, aStart = 0;
            static unsigned aType = 0;
            const uint32_t e = ld32(link + kLockOnActor);
            if (g_padA && !aWas && ready && !parry_move_proc(proc)) {
                aStep = step;
                aProc = proc;
                aNow = e ? float(ldf32(e + kBtNowFrame)) : 0;
                aStart = e ? float(ldf32(e + kBtStartFrame)) : 0;
                aType = e ? ld8(e + kBtAttackType) : 0;
            }
            aWas = g_padA;
            if (aStep && parry_move_proc(proc)) aStep = 0;
            if (aStep && step >= aStep + 4 && aType == 4) {
                // (Ganondorf's finishing parry starts no move: changeSpecialBattle only sets Link's flag; ganon_watch logs it)
                LOG("[vr] parry: A in Ganondorf's finishing window (type 4: no parry move; Link's finish flag %s)",
                    (ld32(link + kLinkSpecialFlags) & kLinkFinishFlag) ? "set" : "not set");
                aStep = 0;
            }
            if (aStep && step >= aStep + 4) {
                LOG("[vr] parry: A in the window did nothing: action 0x%X then (0x%X now), the enemy's frame %.1f, its "
                    "window from %.1f, attack type %u", aProc, proc, double(aNow), double(aStart), aType);
                aStep = 0;
            }
        }
        g_parry.ready = ready;
        const bool inMove = parry_move_proc(proc);
        // (diagnostics) each sword move the game starts: what a swing became (headset tests: vertical slash counts)
        {
            static uint32_t lastMove = 0;
            const bool move = (proc >= 0x41 && proc <= 0x4A) || (proc >= 0x55 && proc <= 0x57);
            if (move && proc != lastMove) {
                static const char* const kCut[] = {"vertical slash (CUT_A)", "thrust (CUT_F)", "right cut (CUT_R)",
                                                   "left cut (CUT_L)", "finisher (CUT_EA)", "finisher (CUT_EB)",
                                                   "combo (CUT_EX_A)", "combo (CUT_EX_B)", "combo (CUT_EX_MJ)",
                                                   "combo (CUT_KESA)"};
                const char* what = proc <= 0x4A ? kCut[proc - 0x41] : proc == 0x55 ? "spin attack (CUT_TURN)"
                                   : proc == 0x56 ? "Hurricane Spin (CUT_ROLL)" : "Hurricane Spin's end (CUT_ROLL_END)";
                LOG("[vr] sword move: %s at step %llu%s", what, (unsigned long long)step,
                    locked_on(link) ? " (locked on)" : "");
                ++g_moveSerial;
            }
            lastMove = move ? proc : 0;
        }
        // a queued swing (g_queued): its press started no sword move; once Link's attack is over (no cut, sword swing,
        // spin or parry move) it is pressed again, the same move, until kQueueSteps after the swing
        if (g_queued.active) {
            const bool attacking = (proc >= 0x41 && proc <= 0x5C) || parry_move_proc(proc);
            if (g_moveSerial != g_queued.serial || inMove) {
                g_queued.active = false;  // (the press took, or a parry's move began)
            } else if (step > g_queued.until) {
                g_queued.active = false;
                LOG("[vr] swing: a queued swing dropped at step %llu (Link still busy)", (unsigned long long)step);
            } else if (step >= g_bTo && !attacking && g_sword.can_swing() && first_person_play() && !g_parry.ready) {
                g_bFrom = step;
                g_bTo = step + 2;
                g_bThrust = g_queued.thrust;
                g_bVertical = g_queued.vertical && locked_on(link);
                g_bComboReset = g_queued.comboReset;
                g_bSide = g_queued.side;
                g_bParry = g_bJump = g_bHammer = false;
                g_queued.active = false;
                LOG("[vr] swing: a queued %s pressed at step %llu, his attack over", g_bThrust ? "thrust"
                    : g_bVertical ? "downward swing (the vertical slash)" : "swing", (unsigned long long)step);
            }
        }
        if (inMove && !g_parry.inMove) {
            g_parry.moveStep = step;
            g_parry.waitLogged = false;
            LOG("[vr] parry: %s (action 0x%X)", proc == 0x5D ? "a jump over the enemy" : proc == 0x60 ? "a roll round it"
                                               : proc == 0x62 ? "a leap" : "its move", proc);
        }
        g_parry.inMove = inMove;
        // After a parry's cut (the jump's cut 0x5E and its slide 0x5F, the roll's cut 0x61, the leap's cut 0x63 and its
        // landing 0x64) Link does not carry himself away from the enemy (asked for, 2026-11-05: "don't allow him to jump
        // away, he should be in a position where he can land an attack"). Each step of those, in first-person play, his
        // own move this step is taken apart along the line from the enemy: the part away from it is dropped once he is
        // farther than kParryStayReach (flat), so he stays where he can hit it; across and towards it, his height and
        // facing stay the game's. The enemy's own steps back move only it. Written with set_link_xz (his execute
        // restores current.pos from l_debug_keep_pos: current.pos alone, the build before, only moved his drawing, the
        // view jumping between the two each step, 2026-11-05)
        {
            // (40 since 2026-11-10: a player's test, the cuts begun by his swing ended 63-70 units from the Bokoblin and
            // barely moved it, about 100 units, while the one that landed, 621 units, was at 41; 60 before)
            constexpr float kParryStayReach = 40.0f;  // (closer than this he may step out: not into the enemy)
            // (2026-11-05, a player's log: the cut over 98-113 units from the enemy every time, too far to land; asked
            // for: "when Link rolls he rolls towards the enemy, never away") From the parry's own move on (the jump
            // over 0x5D, the roll round 0x60, the leap 0x62) as well as its cut, and farther than kParryStayReach he is
            // also drawn in towards the enemy, kParryPull a step at most
            constexpr float kParryPull = 15.0f;  // (15 since 2026-11-10, with the nearer reach; 10 before)
            static bool cutting = false;
            // (diagnostics, 2026-11-10: whether the finishing cut lands) the steps its attack capsules registered a hit
            // (the hit flag, +4 bit 0, as the physical sword reads it), and his distance from the enemy as the cut began
            static int cutHits = 0;
            static float cutStartDist = -1;
            static uint32_t lastCutProc = 0;
            static Vec3 lastPos{};
            static float closest = 0, kept = 0, enemyAway = 0, pulled = 0;
            static Vec3 lastEnemy{};
            // (and the landing and fall that end it: the roll's cut lifts him and carries him about 130 units off, then
            // LAND 0x25; "Link turned 111 degrees at once (action 0x25)" and the target from 150 to 313 units in a play
            // test, 2026-11-05)
            const bool cutProc = parry_move_proc(proc) ||  // (BT_JUMP 0x5D .. BT_VERTICAL_JUMP_LAND 0x64: the move and its cut)
                                 (cutting && (proc == 0x24 || proc == 0x25 || proc == 0x27));
            // (the enemy of the cut's start: the game may let go of its target in the move)
            static uint32_t cutTarget = 0;
            const uint32_t target = cutting && cutTarget ? cutTarget : ld32(link + kLockOnActor);
            bool placed = false;
            // (first person chosen, not first_person_play: the cut's own short event, event 2 from its blow on, turns
            // the game camera off and that check with it, right as he is carried away)
            if (cutProc && target && running() && !g_thirdPerson.load()) {
                Vec3 lp = ld_vec(link + kPos);
                const Vec3 ep = ld_vec(target + kPos);
                if (finite(lp) && finite(ep)) {
                    placed = true;
                    if (!cutting) {
                        cutHits = 0;
                        cutStartDist = -1;
                        lastCutProc = 0;
                        cutting = true;
                        cutTarget = target;
                        closest = 1e9f;
                        kept = enemyAway = pulled = 0;
                        lastPos = lp;
                        lastEnemy = ep;
                    }
                    // The roll's cut (procBtRollCut, 0x61) leaps sideways round the point it was given at the roll's
                    // end (m370C), facing it, 20 units a step: that point is the middle of the roll's circle, not the
                    // enemy, so the cut carried him round and away from somewhere beside the enemy, facing past it
                    // (a player's video and log, 2026-11-09: "Link jumps away from the enemy, not towards the
                    // enemy"; his move away held back by 680-1000 units a cut). It turns about the enemy now
                    if (proc == 0x61) {
                        static uint32_t centredFor = 0;
                        Vec3 was = ld_vec(link + kRollCutCentre);
                        if (centredFor != cutTarget) {
                            centredFor = cutTarget;
                            Vec3 off = was - ep;
                            off.y = 0;
                            LOG("[vr] parry: the roll's cut turns about the enemy (its own centre was %.0f units from it)",
                                double(length(off)));
                        }
                        stf32(link + kRollCutCentre, ep.x);
                        stf32(link + kRollCutCentre + 4, was.y);
                        stf32(link + kRollCutCentre + 8, ep.z);
                    }
                    Vec3 d = lp - ep;
                    d.y = 0;
                    const float flat = length(d);
                    closest = std::min(closest, flat);
                    // (diagnostics) the cut's start (the jump's 0x5E, the roll's 0x61, the leap's 0x63) and its hits
                    const bool cutNow = proc == 0x5E || proc == 0x61 || proc == 0x63;
                    if (cutNow && lastCutProc != proc) cutStartDist = flat;
                    lastCutProc = proc;
                    if (cutNow) {
                        bool hit = false;
                        for (int i = 0; i < 3; ++i) {
                            const uint32_t cps = link + kAtCps + uint32_t(i) * kCpsStride;
                            if ((ld32(cps) & 1) && (ld32(cps + 4) & 1) && ld32(cps + 8)) hit = true;
                        }
                        if (hit) ++cutHits;
                    }
                    // (diagnostics: how far the enemy moved away by itself)
                    {
                        Vec3 em = ep - lastEnemy;
                        em.y = 0;
                        Vec3 away = lastPos - ep;
                        away.y = 0;
                        if (length(away) > 1.0f) enemyAway += std::max(0.0f, -dot(em, normalize(away)));
                    }
                    if (flat > kParryStayReach && flat > 1.0f) {
                        const Vec3 dir = d * (1.0f / flat);  // (from the enemy to him)
                        Vec3 move = lp - lastPos;
                        move.y = 0;
                        const float out = dot(move, dir);
                        if (out > 0) {
                            const Vec3 to = lp - dir * out;
                            set_link_xz(link, to.x, to.z);
                            lp.x = to.x;
                            lp.z = to.z;
                            kept += out;
                        }
                        // drawn in towards the enemy (kParryPull), not past kParryStayReach, walls checked
                        Vec3 d2 = lp - ep;
                        d2.y = 0;
                        const float flat2 = length(d2);
                        if (flat2 > kParryStayReach + 0.5f) {
                            const float want = std::min(kParryPull, flat2 - kParryStayReach);
                            // (straight at the enemy he is locked onto, stopping kParryStayReach short of it: the open
                            // ground between them, which the game's own roll crosses)
                            const Vec3 inward = d2 * (-1.0f / flat2);
                            const float go = want;
                            if (go > 0.01f) {
                                set_link_xz(link, lp.x + inward.x * go, lp.z + inward.z * go);
                                lp.x += inward.x * go;
                                lp.z += inward.z * go;
                                pulled += go;
                            }
                        }
                    }
                    lastPos = lp;
                    lastEnemy = ep;
                }
            }
            if (!placed && cutting) {
                cutting = false;
                cutTarget = 0;
                LOG("[vr] parry: the cut over, %.0f units from the enemy at the closest; his own move away %s %.0f units; "
                    "drawn in %.0f units; the enemy moved %.0f units away by itself; the cut began %.0f units from it and "
                    "hit %s (%d steps)", double(closest), kept > 0 ? "held back by" : "was", double(kept), double(pulled),
                    double(enemyAway), double(cutStartDist), cutHits ? "something" : "nothing", cutHits);
            }
        }
        // (diagnostics, the lock-on through a parry: the game's target lost or changed, with his action)
        {
            static uint32_t lastTarget = 0;
            const uint32_t target = ld32(link + kLockOnActor);
            if (target != lastTarget) {
                if (target) g_lockLostAt = 0;  // (locked again: no more presses)
                else if (lastTarget && g_padZL && first_person_play()) {
                    g_lockLostAt = std::max<uint64_t>(step, 1);
                    g_relockTries = 0;
                }
                if (lastTarget && first_person_play())
                    LOG("[vr] lock-on: the game's target %s in action 0x%X%s; ZL %s", target ? "changed" : "lost", proc,
                        inMove ? " (a parry's move)" : "",
                        g_padZL ? (g_padZLShield ? "held (by the shield)" : "held (the trigger)") : "not held");
                lastTarget = target;
            }
        }
    }

    trace_hit_steps();  // (the hit pipeline: what became of the targets hit)
    // hits of the last collision check: haptics, once per target and swing
    const int mainHand = dominant_side(c);
    for (int i = 0; i < 3; ++i) {
        const uint32_t cps = link + kAtCps + i * kCpsStride;
        if ((ld32(cps) & 1) && (ld32(cps + 4) & 1) && g_ledger.record(ld32(cps + 8)))
            sword_hit_feedback(c, cps, ld32(cps + 8), mainHand, false);
    }
    // the physical sword: while the hand swings, the attack's capsules armed along the tracked blade without the
    // game's attack (first person, the sword held for an attack, no attack of the game's own)
    bool physical = false, physicalBegan = false;
    uint32_t cutType = kCutRight;
    // (vr.swordPlayerOnly) the tracked blade cuts locked on too, and follows it in a parry's finishing cut
    const bool playerOnlySword = c.swordPlayerOnly && first_person_play() && !g_held.hammer;
    {
        // (and by the blade's own speed: vr.physicalSwordSpeed, vr_sword_motion.h blade_arm)
        const bool handSwing = g_swing.phase() == SwingPhase::Active;
        const BladeImpact blade = g_swordMotion.peak_impact(kArmAlong * c.bladeLength, kStepSeconds);
        // an upward swing (rising: the blade moving more up than across and forward, the cut's motion below)
        {
            const Vec3 m = blade.valid && blade.speed > g_swing.speed() ? blade.velocity : g_swing.tip_velocity();
            // (2026-12-04, the owner's log: "With Upward Swings turned off the upward swings still hit"; 40 of 42 upward
            // swings were not taken for one) the hand's path since the swing began, by vr_swing.h upward_path: rising
            // more than twice as much as across, not forward. The hand's swing's own path (g_swing), else (a swing of the
            // blade alone, the hand slow) the sword's last kUpwardWindow seconds. Decided here, before this step's
            // `allowed`, from 5 cm up (the cut arms within a swing's first steps; it is judged again every step, and
            // `allowed` false disarms it at once)
            {
                constexpr double kUpwardWindow = 0.2;
                Vec3 path{};
                if (g_swing.phase() == SwingPhase::Active) {
                    path = g_swing.path_so_far(g_bodyYaw);
                } else if (g_swordMotion.count() > 1) {
                    const SwordSample& now = g_swordMotion.latest();
                    Vec3 from = now.pose.position;
                    for (int i = 1; i < g_swordMotion.count(); ++i) {
                        const SwordSample& sm = g_swordMotion.sample(i);
                        if (now.time - sm.time > kUpwardWindow) break;
                        from = sm.pose.position;
                    }
                    path = rotate(yaw_quat(-g_bodyYaw), now.pose.position - from);
                }
                // (UpwardLatch, vr_swing.h) an upward swing stays upward to its end, and the motion just after it cuts
                // only going clearly down or across
                static UpwardLatch latch;
                const bool handActive = g_swing.phase() == SwingPhase::Active;
                const bool swingOn = g_bladeSwing.active() || handActive;
                const UpwardLatch::Out up = latch.update(upward_path(path, 0.05f), swingOn,
                                                         g_bladeSwing.active() ? g_bladeSwing.id() : 0u, handActive, path, step);
                g_physicalRising = up.rising;
                g_physicalPath = path;
                // (each settle that kept a swing from cutting, once: the proof)
                static bool wasSettle = false;
                if (up.continuation && swingOn && !wasSettle)
                    LOG("[vr] physical sword: the end of an upward swing does not cut (a swing within %llu steps of it, not "
                        "yet clearly down or across: the hand %.2f m up, %.2f across)", (unsigned long long)UpwardLatch::kSettleSteps,
                        double(path.y), double(path.x));
                wasSettle = up.continuation && swingOn;
            }
            const float ml = length(m);
            // (|face . motion| is the sine of the blade's turn from edge-on: the sword's X axis is its face)
            const float faceDot = g_swordMotion.count() && ml > 1e-3f
                                      ? std::fabs(dot(rotate(g_swordMotion.latest().pose.orientation, Vec3{1, 0, 0}), m * (1.0f / ml)))
                                      : 1.0f;
            g_physicalEdgeDeg = std::asin(std::min(faceDot, 1.0f)) * 180.0f / kPi;
            g_physicalEdge = g_physicalEdgeDeg <= std::clamp(c.swordEdgeDegrees, 10.0f, 80.0f);
            g_physicalPeak = std::max(g_bladeSwing.peak(), blade.valid ? blade.speed : 0.0f);
            // (each upward swing's verdict once, at its start or when it changes: the proof of the two settings)
            static bool wasRising = false, wasCut = false;
            const bool cuts = g_physicalPeak >= c.swordUpwardHitSpeed && g_physicalEdge;
            if (g_physicalRising && c.swordUpwardSwings && (!wasRising || cuts != wasCut) &&
                (g_bladeSwing.active() || g_swing.phase() == SwingPhase::Active))
                LOG("[vr] physical sword: an upward swing %s (%.1f m/s, cuts from %.1f; the blade %.0f degrees from edge-on, "
                    "the edge within %.0f; the hand %.2f m up, %.2f across, %.2f forward)", cuts ? "cuts"
                    : g_physicalPeak < c.swordUpwardHitSpeed ? "does not cut: slow" : "does not cut: the flat leading",
                    double(g_physicalPeak), double(c.swordUpwardHitSpeed), double(g_physicalEdgeDeg), double(c.swordEdgeDegrees),
                    double(g_physicalPath.y), double(g_physicalPath.x), double(-g_physicalPath.z));
            if (g_physicalRising && !c.swordUpwardSwings && !wasRising && (g_bladeSwing.active() || g_swing.phase() == SwingPhase::Active))
                LOG("[vr] physical sword: an upward swing does not cut (Upward swings off; the hand %.2f m up, %.2f across, %.2f "
                    "forward)", double(g_physicalPath.y), double(g_physicalPath.x), double(-g_physicalPath.z));
            wasRising = g_physicalRising && (g_bladeSwing.active() || g_swing.phase() == SwingPhase::Active);
            wasCut = cuts;
        }
        const bool gameAttack = (ld32(link + kAtCps) & 1) != 0;
        const bool allowed = c.physicalSword && cpu && sword_gates() && g_sword.hits_allowed() && g_held.sword &&
                             melee_attack(ld16(link + 0x69B0), ld32(link + kKeptEquipActor)) != 0 &&
                             g_held.gameHand >= 0 && g_input.valid && g_input.hand[mainHand].active &&
                             aspect::gameplay_camera() && !g_thirdPerson.load() &&
                             !wheel_sword_hand() &&  // (the hand choosing on the item wheel: no cut)
                             // (not in a parry's move: the swing starts the game's finishing cut, which the parried
                             // enemy cannot block; the blade's own ordinary cut was deflected every time: second player
                             // test, 2026-11-04; docs/VR_CONTROLS.md, "Parry attacks")
                             !parry_move_proc(ld32(link + kCurProc)) &&
                             // (nor locked on: the game's own moves do the cutting, each the one the swing names; the
                             // blade's ordinary cut was refused and deflected by Orca and guarding enemies: training
                             // test, 2026-11-04)
                             (playerOnlySword || !locked_on(link)) &&
                             // (vr.swordUpwardSwings off: an upward swing does not cut)
                             (c.swordUpwardSwings || !g_physicalRising) &&
                             // (an upward swing cuts only fast with the edge leading: vr.swordUpwardHitSpeed,
                             // vr.swordEdgeDegrees)
                             (!g_physicalRising || (g_physicalPeak >= c.swordUpwardHitSpeed && g_physicalEdge)) &&
                             // (2026-12-03, the owner: "it just keeps landing as hits ... i wasn't even swinging") the
                             // blade pressed into an enemy pushes it: a swing starting there cuts only when fast
                             // (vr.swordPressCutSpeed), not from the small moves of a press
                             (g_physical.armed() || !c.swordPush ||
                              g_bladeTouchStep.load(std::memory_order_relaxed) + 3 < interp::logic_steps() ||
                              g_physicalPeak >= c.swordPressCutSpeed);
        const BladeArm arm = blade_arm(blade.valid ? blade.speed : 0.0f, c.physicalSwordSpeed, handSwing, g_physical.armed());
        // (vr.swordPlayerOnly) only real swings: fast and long enough (BladeSwing, sync_input_locked), each its own
        // swing for the hit ledger, a back-swing too once it is a real one; the hand's swing and the blade's speed
        // alone no longer arm it (a light movement of the hand did, and Link yelled: reported in the headset)
        static uint32_t lastBladeId = 0;
        const bool newBladeSwing = g_bladeSwing.id() != lastBladeId;
        lastBladeId = g_bladeSwing.id();
        if (playerOnlySword ? newBladeSwing && allowed && !gameAttack : allowed && !gameAttack && arm.newSwing)
            g_ledger.begin_swing();
        // (a parry's finishing cut waits for your swing, parry_cut_wait: a real swing of the blade counts as one)
        if (playerOnlySword && g_bladeSwing.active() && g_parry.inMove) g_parry.lastSwing = std::max(g_parry.lastSwing, step);
        const bool swinging = playerOnlySword ? g_bladeSwing.active() : handSwing || arm.fast;
        const PhysicalStep p = g_physical.update(allowed, gameAttack, swinging, g_ledger.swing(), kStepSeconds);
        physical = p.armed;
        physicalBegan = p.began;
        // (diagnostics, proof the sword was live) each armed stretch and each of the game's attacks: its steps and the
        // targets it hit
        {
            static int armedSteps = 0, attackSteps = 0;
            if (physical) ++armedSteps;
            else if (armedSteps) {
                LOG("[vr] physical sword: armed %d steps, %d targets hit", armedSteps, g_physicalHits);
                armedSteps = 0;
                g_physicalHits = 0;
            }
            if (gameAttack) ++attackSteps;
            else if (attackSteps) {
                LOG("[vr] the game's sword attack: %d steps, %d targets hit", attackSteps, g_attackHits);
                attackSteps = 0;
                g_attackHits = 0;
            }
        }
        if (physical) {
            // the cut's side from the blade's motion where it was measured (a wrist swing moves the blade, not the
            // hand), else the hand's
            const Vec3 moving = blade.valid && blade.speed > g_swing.speed() ? blade.velocity : g_swing.tip_velocity();
            const Vec3 v = rotate(yaw_quat(-g_bodyYaw), moving);  // +X: to the body's right
            cutType = v.x >= 0 ? kCutRight : kCutLeft;
            // (a real thrust: the game's forward thrust's cut, procCutF's CUT_TYPE_CUT_F)
            if (playerOnlySword && g_bladeSwing.thrust()) cutType = kCutThrust;
            g_physicalLink = link;
            for (int i = 0; i < 3; ++i) {
                const uint32_t cps = link + kAtCps + i * kCpsStride;
                st32(cps, ld32(cps) | 1u);
            }
        }
        // Link's voice: once a real swing, when the swing's peak speed reaches vr.swordVoiceSpeed (a swing cuts from
        // vr.physicalSwordSpeed; a gentle real swing cuts without a yell). Its peak: the blade's measuring point over
        // the swing so far (BladeSwing), or this step's blade
        g_swingVoice = -1;
        {
            static uint32_t voicedSwing = 0;
            const float peak = std::max(g_bladeSwing.peak(), blade.valid ? blade.speed : 0.0f);
            const bool hard = c.swordVoiceSpeed <= 0 ? physicalBegan : peak >= c.swordVoiceSpeed;
            const bool newSwing = g_bladeSwing.id() != voicedSwing || physicalBegan;
            if (physical && playerOnlySword && hard && newSwing && g_bladeSwing.active() &&
                (!g_lastVoiceStep || step >= g_lastVoiceStep + kVoiceGapSteps)) {
                g_swingVoice = c.swordStrongHitSpeed > 0 && peak >= c.swordStrongHitSpeed ? 1 : 0;
                g_lastVoiceStep = step;
                voicedSwing = g_bladeSwing.id();
                LOG("[vr] physical sword: a hard swing (the blade at %.1f m/s, the yell from %.1f): Link's voice", double(peak),
                    double(c.swordVoiceSpeed));
            }
        }
        if (physicalBegan)
            LOG("[vr] physical sword: a swing cuts (%s) at step %llu: the blade at %.2f m/s, the hand %.2f m/s (%s); the hand's "
                "path %.2f m up, %.2f across, %.2f forward",
                cutType == kCutThrust ? "a thrust" : cutType == kCutRight ? "right" : "left", (unsigned long long)step, double(blade.valid ? blade.speed : 0.0f),
                double(g_swing.speed()), handSwing ? "the hand's swing" : "the blade's speed", double(g_physicalPath.y),
                double(g_physicalPath.x), double(-g_physicalPath.z));
    }
    // the hammer's front swing made by the hand (vr_sword.h hammer_hold): its attack's first step, what it hit, and held
    // on past the game's end of it. First person and tracked only, as the capsules below
    bool hammerFirst = false;
    g_hammerHeld = false;
    {
        const bool live = (ld32(link + kAtCps) & 1) != 0;
        const uint32_t proc = ld32(link + kCurProc);
        const bool mine = c.armIK && g_held.hammer && g_held.hammerKnown && cpu && g_input.valid &&
                          g_input.hand[mainHand].active && aspect::gameplay_camera() && !g_thirdPerson.load() &&
                          ld16(link + 0x69B0) == kItemSkullHammer;
        if (mine && live && (proc == kProcHammerFrontSwing || proc == kProcHammerSideSwing) &&
            g_hammerPressStep != g_hammerLivePress && step <= g_hammerPressStep + 8) {
            hammerFirst = proc == kProcHammerFrontSwing;  // (a side swing: its radius only, its attack lasts 9 steps)
            g_hammerLive = step;
            g_hammerLivePress = g_hammerPressStep;
            g_hammerHit = false;
            g_hammerAtType = ld32(link + kAtCps + kObjAtType);
            g_hammerAtp = ld8(link + kAtCps + kAtAtp);
            for (int i = 0; i < 3; ++i) g_hammerGameRadius[i] = float(ldf32(link + kAtCps + i * kCpsStride + kCpsRadius));
        } else if (g_hammerLive != ~0ull) {
            for (int i = 0; i < 3; ++i)
                if (ld32(link + kAtCps + i * kCpsStride + 4) & 1) g_hammerHit = true;
            g_hammerHeld = mine && !live && hammer_hold(proc, step, g_hammerLive, g_hammerHit);
            if (!live && !g_hammerHeld) {  // over: the radius the game had
                for (int i = 0; i < 3; ++i)
                    if (std::isfinite(g_hammerGameRadius[i]) && g_hammerGameRadius[i] > 0)
                        stf32(link + kAtCps + i * kCpsStride + kCpsRadius, g_hammerGameRadius[i]);
                LOG("[vr] hammer: the swing's attack over at step %llu, %llu steps from its first, %s", (unsigned long long)step,
                    (unsigned long long)(step - g_hammerLive), g_hammerHit ? "hit" : "no hit");
                g_hammerLive = ~0ull;
            }
        }
        if (g_hammerHeld) {
            g_physicalLink = link;  // (unarmed again before his logic: link_executing)
            for (int i = 0; i < 3; ++i) {
                const uint32_t cps = link + kAtCps + i * kCpsStride;
                st32(cps, ld32(cps) | 1u);
                st32(cps + kObjAtType, g_hammerAtType);
                st8(cps + kAtAtp, g_hammerAtp);
            }
        }
        if (g_hammerLive != ~0ull)
            for (int i = 0; i < 3; ++i)
                stf32(link + kAtCps + i * kCpsStride + kCpsRadius, std::max(kHammerRadius, g_hammerGameRadius[i]));
        // the face's path, each step it is in the hand (the blade as drawn, as below)
        uint16_t n = 0;
        const uint32_t m = mine ? matrices_of(ld32(link + kBodyModel), n) : 0;
        const Grip& grip = g_grip[g_jointSet[mainHand]];
        if (m && n > 12 && grip.valid && g_swordRotValid && g_armWeight[mainHand] > 0.5f) {
            const Joint hand = read_joint(m, kArmJoints[g_jointSet[mainHand]][2]);
            const Vec3 face = hand.pos + rotate(hand.rot, grip.pos) + rotate(g_swordRot, g_held.tipLocal);
            if (finite(face)) g_hammerPath.add(step, face);
        }
    }
    // (vr_blade_push.h, the owner's spec Phase 2: physical contact apart from damage) the tracked blade every step the
    // sword is in the hand in first person, whether a swing is armed or not: held still, pressed slowly, dragged, a
    // swing that does not hit. As it is drawn (below, the attack's path): from Link's posed sword hand along the
    // controller, with the game's own hilt and length
    if (g_held.sword && !g_held.hammer && c.trackedSword && c.swordPush && first_person_play() && g_input.valid &&
        g_input.hand[mainHand].active && aspect::gameplay_camera() && !g_thirdPerson.load()) {
        uint16_t pbCount = 0;
        const uint32_t pbBody = matrices_of(ld32(link + kBodyModel), pbCount);
        Blade pb;
        Vec3 pbGrip;
        if (pbBody && pbCount > 12 && c.armIK && g_armWeight[mainHand] > 0.5f) {
            const Joint hand = read_joint(pbBody, kArmJoints[g_jointSet[mainHand]][2]);
            const Grip& grip = g_grip[g_jointSet[mainHand]];
            const Quat r = g_swordRotValid ? g_swordRot
                           : grip.valid      ? normalize(hand.rot * grip.rot)
                                             : held_sword_rotation(sword_base(g_input.hand[mainHand]), c);
            pbGrip = grip.valid ? hand.pos + rotate(hand.rot, grip.pos) : hand.pos;
            pb.root = pbGrip + rotate(r, g_held.baseLocal);
            pb.tip = pbGrip + rotate(r, g_held.tipLocal);
        } else {
            const Blade xb = blade_from_grip(sword_base(g_input.hand[mainHand]), c);
            WorldMapping m = g_map;
            m.unitsPerMetre = world_scale();
            m.anchor = pos + g_link.eyeOffset + Vec3{0, g_link.eyeHeight + c.heightOffset * world_scale(), 0};
            pb = {to_game_point(m, xb.root), to_game_point(m, xb.tip)};
            const float gameLength = length(ld_vec(link + kSwordTop) - ld_vec(link + kSwordRoot));
            if (std::isfinite(gameLength) && gameLength > 20.0f && gameLength < 250.0f)
                pb.tip = pb.root + normalize(pb.tip - pb.root) * gameLength;
            pbGrip = pb.root;
        }
        if (finite(pb.root) && finite(pb.tip) && finite(pbGrip)) {
            const bool fresh = g_pushBlade.step != ~0ull && step == g_pushBlade.step + 1;
            g_pushBlade = {fresh ? g_pushBlade.now : pb, pb, step, pbGrip};
        }
    }
    // (vr_blade_push.h) the hands as pushers (vr.handPush): each step a hand is tracked and Link's arm follows it in first
    // person, not while he carries something; the sword's hand is the blade's while it holds the sword
    if (c.handPush && c.armIK && first_person_play() && g_input.valid && aspect::gameplay_camera() && !g_thirdPerson.load() &&
        !ld32(link + kKeptGrabActor)) {
        uint16_t hbCount = 0;
        const uint32_t hb = matrices_of(ld32(link + kBodyModel), hbCount);
        WorldMapping hm = g_map;
        hm.unitsPerMetre = world_scale();
        for (int h = 0; h < 2; ++h) {
            PushBlade& t = g_pushHands[h];
            const bool holdsSword = g_held.sword && h == mainHand && c.trackedSword;
            if (holdsSword || !hb || hbCount <= 12 || !g_input.hand[h].active || g_armWeight[h] <= 0.5f) {
                t.step = ~0ull;
                continue;
            }
            const Joint hj = read_joint(hb, kArmJoints[g_jointSet[h]][2]);
            const Pose aim = sword_base(g_input.hand[h]);
            const Vec3 way = to_game_point(hm, transform(aim, Vec3{0, 0, -0.12f})) - to_game_point(hm, aim.position);
            const Blade nb{hj.pos, hj.pos + way};
            if (!finite(nb.root) || !finite(nb.tip)) {
                t.step = ~0ull;
                continue;
            }
            const bool fresh = t.step != ~0ull && step == t.step + 1;
            t = {fresh ? t.now : nb, nb, step, hj.pos};
        }
    } else {
        g_pushHands[0].step = g_pushHands[1].step = ~0ull;
    }
    // the game's sword attack is set (or the physical sword's): its capsules follow the tracked blade
    const uint32_t cps0 = link + kAtCps;
    if (!(ld32(cps0) & 1) || !g_input.valid || !g_input.hand[mainHand].active || !aspect::gameplay_camera() ||
        g_thirdPerson.load() ||  // third person: the game's own sword collision
        // (a parry's finishing cut: the game's own, at the enemy's back; kept with vr.swordPlayerOnly too, asked for:
        // "parry and spin and b attacks should stay")
        parry_move_proc(ld32(link + kCurProc))) {
        g_prevBladeStep = ~0ull;
        g_prevBladeTime = 0;
        return;
    }
    const Blade xrBlade = blade_from_grip(sword_base(g_input.hand[mainHand]), c);
    uint16_t bodyCount = 0;
    const uint32_t body = matrices_of(ld32(link + kBodyModel), bodyCount);
    Blade now;
    if (g_held.sword && body && bodyCount > 12 && c.armIK && g_armWeight[mainHand] > 0.5f) {
        // the blade as it is drawn (link_draw_begin): from Link's sword hand, posed this step, along the controller,
        // with the game's own hilt and length (Hero's / Master Sword...: its reach and balance)
        const Joint hand = read_joint(body, kArmJoints[g_jointSet[mainHand]][2]);
        const Grip& grip = g_grip[g_jointSet[mainHand]];
        const Quat r = g_swordRotValid ? g_swordRot
                       : grip.valid      ? normalize(hand.rot * grip.rot)
                                         : held_sword_rotation(sword_base(g_input.hand[mainHand]), c);
        const Vec3 at = grip.valid ? hand.pos + rotate(hand.rot, grip.pos) : hand.pos;
        // (the hammer: from its head's centre to its face, so its handle and the hand do not hit)
        now.root = at + rotate(r, g_held.hammer && g_held.hammerKnown ? g_held.headLocal : g_held.baseLocal);
        now.tip = at + rotate(r, g_held.tipLocal);
    } else {
        // no posed sword hand: the controller in the tracking space at Link's eyes (a mapping of its own: g_map's
        // anchor belongs to the view)
        WorldMapping m = g_map;
        m.unitsPerMetre = world_scale();
        m.anchor = pos + g_link.eyeOffset + Vec3{0, g_link.eyeHeight + c.heightOffset * world_scale(), 0};
        now = {to_game_point(m, xrBlade.root), to_game_point(m, xrBlade.tip)};
        const float gameLength = length(ld_vec(link + kSwordTop) - ld_vec(link + kSwordRoot));
        if (std::isfinite(gameLength) && gameLength > 20.0f && gameLength < 250.0f)
            now.tip = now.root + normalize(now.tip - now.root) * gameLength;
        // the hammer: its head (the last stretch towards the face), not its handle
        if (g_held.hammer && g_held.hammerKnown)
            now.root = now.tip - normalize(now.tip - now.root) * length(g_held.tipLocal - g_held.headLocal);
    }
    if (!finite(now.root) || !finite(now.tip)) return;
    const bool haveBefore = g_prevBladeStep != ~0ull && step <= g_prevBladeStep + 2;
    const Blade before = haveBefore ? g_prevGameBlade : now;
    Sweep s = sweep(before, now);
    // (stage 3c, docs/VR_SWORD_COMBAT_PLAN.md) the capsules along the swing's arc: the headset's poses between the two
    // steps give the blades it passed through, and the 3 capsules are chosen to cover them (never worse than the one
    // chord above on the measured points)
    const double sampleTime = g_swordMotion.count() ? g_swordMotion.latest().time : 0.0;
    // (WWHD_VR_SWORD_ARC=0: the one chord, as before stage 3c)
    static const bool arcOn = [] {
        const char* e = getenv("WWHD_VR_SWORD_ARC");
        const bool on = !(e && *e == '0');
        LOG("[vr] sword sweep along the arc: %s", on ? "on (WWHD_VR_SWORD_ARC=0 turns it off)" : "off (WWHD_VR_SWORD_ARC=0)");
        return on;
    }();
    if (arcOn && haveBefore && g_prevBladeTime > 0 && sampleTime > g_prevBladeTime) {
        const BladePath path = path_between(g_swordMotion, g_prevBladeTime, before, now, game_rotation(g_map), world_scale());
        // (the capsules' radius as the game set it: cM3dGCps mRadius; the normal cut's 20 if unset)
        const float radius = float(ldf32(link + kAtCps + kCpsRadius));
        const SweepChoice ch = sweep_path(path, std::isfinite(radius) && radius > 0 && radius < 500 ? radius : 20.0f);
        s = ch.sweep;
        static uint64_t steps = 0, changed = 0, samples = 0;
        static double oldOut = 0, newOut = 0;
        static uint64_t oldMiss = 0, newMiss = 0;  // steps with part of the swept area outside the capsules
        static auto since = std::chrono::steady_clock::now();
        if (path.n > 2 && length(now.tip - before.tip) > 1.0f) {  // (moving: a still blade has nothing to sweep)
            ++steps;
            changed += ch.changed;
            samples += uint64_t(path.n - 2);
            oldOut += ch.before.outside;
            newOut += ch.after.outside;
            oldMiss += ch.before.outside > 0.5f;
            newMiss += ch.after.outside > 0.5f;
        }
        if (std::chrono::steady_clock::now() - since >= std::chrono::seconds(10)) {
            if (steps)
                LOG("[vr] sword sweep (10 s): %llu moving steps, %.1f headset poses between steps on average, capsules "
                    "moved onto the arc in %llu; part of the swept area outside the capsules in %llu steps with one "
                    "chord, %llu along the arc (%.1f and %.1f units outside on average)",
                    (unsigned long long)steps, double(samples) / double(steps), (unsigned long long)changed,
                    (unsigned long long)oldMiss, (unsigned long long)newMiss, oldOut / double(steps), newOut / double(steps));
            steps = changed = samples = oldMiss = newMiss = 0;
            oldOut = newOut = 0;
            since = std::chrono::steady_clock::now();
        }
    }
    // (the hammer's first step: the way down the hand already came, before the attack was set)
    if (hammerFirst && g_hammerPath.step == step) {
        if (const int k = hammer_arc(g_hammerPath); k > 0) {
            const int mid = (k + 1) / 2;
            s.capsule[1] = {g_hammerPath.tip[mid], now.tip};
            s.capsule[2] = {g_hammerPath.tip[k], g_hammerPath.tip[mid]};
            LOG("[vr] hammer: the attack's first step takes the last %d steps' way down (%.0f units)", k,
                double(length(g_hammerPath.tip[k] - now.tip)));
        }
    }
    for (int i = 0; i < 3; ++i) {
        const uint32_t cps = link + kAtCps + i * kCpsStride;
        st_vec(cps + kCpsGeometry, s.capsule[i].a);
        st_vec(cps + kCpsGeometry + 0xC, s.capsule[i].b);
        st_vec(cps + kAtVec, s.atVec);
    }
    // the sword's tip and root as the game's effects and sounds see them
    st_vec(link + kSwordTop, now.tip);
    st_vec(link + kSwordRoot, now.root);
    g_held.wroteTip = now.tip;
    g_held.wroteRoot = now.root;
    st_vec(link + kSwordPrevTop, before.tip);
    st_vec(link + kSwordPrevRoot, before.root);
    g_prevGameBlade = now;
    g_prevBladeStep = step;
    g_prevBladeTime = sampleTime;
    if (g_hammerHeld) {  // (entered into this step's collision, as the physical sword's below: not under the lock)
        lock.unlock();
        const Cpu kept = *cpu;
        const uint32_t info = guest_call(cpu, kGameInfo);
        for (int i = 0; i < 3; ++i) guest_call(cpu, kCcSSet, {info + kCcS, link + kAtCps + i * kCpsStride});
        *cpu = kept;
        return;
    }
    if (!physical) return;
    // (stage 3, vr.swordStrongHitSpeed) the power's multiplier from the blade's speed this step (three quarters of the
    // way to the tip, the fastest in the last logic step), read while the lock is held (g_swordMotion is written
    // under it, in sync_input_locked)
    int powerScale = 1;
    {
        const BladeImpact b = g_swordMotion.peak_impact(0.75f * c.bladeLength, kStepSeconds);
        powerScale = impact_attack_power(b.valid ? b.speed : 0.0f, c.swordStrongHitSpeed);
    }
    // the physical sword's attack, entered into this step's collision as Link's own attacks are (daPy_Execute does
    // so for an armed attack before this hook runs; this one was armed after it). Game code: not under the lock
    lock.unlock();
    const Cpu saved = *cpu;
    if (physicalBegan) {
        // a basic slash's power, sound and hit mark: the sword's, or a picked-up weapon's own (a stick's per its type)
        const int attack = melee_attack(ld16(link + 0x69B0), ld32(link + kKeptEquipActor));
        if (attack == 2) guest_call(cpu, kEnemyWeaponAtParam, {link, 0});
        else if (attack == 1) guest_call(cpu, kNormalCutAtParam, {link, cutType});
        else {
            *cpu = saved;  // no weapon actor: no attack, as in the game
            g_physicalBaseAtp = 0;  // (and no power of an earlier swing's written later)
            return;
        }
        for (int i = 0; i < 3; ++i) guest_call(cpu, kResetAtHit, {link + kAtCps + i * kCpsStride});
        if (g_swingVoice >= 0) {
            guest_call(cpu, GC(0x02443880), {link, uint32_t(g_swingVoice)});
            LOG("[vr] physical sword: Link's voice (%s)", g_swingVoice ? "a finishing cut's: a hard swing" : "a cut's");
        }
        g_physicalBaseAtp = attack == 1 ? std::max<int>(1, ld8(link + kAtCps + kAtAtp)) : 0;
        LOG("[vr hit] physical sword armed: %s, attack type %08X, power %u, capsule radius %.1f, entered into the "
            "game's collision (cCcS::Set) and the grass check (mass)", attack == 2 ? "a picked-up weapon" : "the sword",
            ld32(link + kAtCps + kObjAtType), unsigned(ld8(link + kAtCps + kAtAtp)),
            double(ldf32(link + kAtCps + kCpsRadius)));
    }
    // a hard swing a finishing cut's power, twice the game's own (off: the game's own, written back as it set it)
    if (g_physicalBaseAtp > 0) {
        const int atp = g_physicalBaseAtp * powerScale;
        for (int i = 0; i < 3; ++i) st8(link + kAtCps + uint32_t(i) * kCpsStride + kAtAtp, uint8_t(std::min(atp, 255)));
    }
    const uint32_t info = guest_call(cpu, kGameInfo);
    for (int i = 0; i < 3; ++i) {
        const uint32_t cps = link + kAtCps + i * kCpsStride;
        st32(cps, ld32(cps) | 1u);  // (setNormalCutAtParam keeps it; to be sure)
        guest_call(cpu, kCcSSet, {info + kCcS, cps});
        guest_call(cpu, kMassSet, {info + kMassS, cps, 1});
    }
    *cpu = saved;
}

// ---- the item wheel (docs/VR_ITEM_WHEEL.md): one update per pad read
bool wheel_allowed(const Config& c) {
    // (first person, and the Red Lion's view on the boat: vr_sail_view.h wheel_view; asked for, 2026-11-06. Free Roam
    // keeps both triggers for its zoom)
    if (!c.itemWheel || !g_head.calibrated() || !g_link.valid || !wheel_view(g_view.mode) || !aspect::gameplay_camera() ||
        subject_zoom_view() || gfx::display_gamepad_menu_open() || conducting())  // conducting: the sticks and hands play it
        return false;
    const uint32_t b = save_base();
    if (!b || ld16(b + kSaveLife) == 0) return false;  // no save in play, or Link has fallen
    const uint32_t l = g_link.link;
    return !(l && mods::camera_mouse::aiming_item(ld32(l + kCurProc)));  // aiming: the right stick aims the item
}
constexpr float kWheelSize = 0.42f;  // m (the ring leaves a band for the title: larger, so the ring is bigger than at 0.32)
constexpr float kWheelGrowTime = 0.10f;   // s: an item's highlight rising (or falling) all the way
constexpr float kWheelOpenTime = 0.12f;   // s: growing in when it opens
constexpr float kWheelCloseTime = 0.24f, kWheelCancelTime = 0.14f;  // s: shrinking away, with a choice or without
float smooth01(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
void show_wheel(const Config& c, bool visible) {
    if (!visible && !g_wheelShown) return;
    g_wheelShown = visible;
    WheelView v;
    v.visible = visible;
    if (visible) {
        // its size: growing in from 85 % when it opens; shrinking to 65 % as it goes (lit up first, with a choice)
        float scale = 0.85f + 0.15f * smooth01(g_wheelOpenFor / kWheelOpenTime);
        if (g_wheelClosing >= 0) {
            const float u = g_wheelClosing / (g_wheelClosedChoice ? kWheelCloseTime : kWheelCancelTime);
            scale = 1.0f - 0.35f * (g_wheelClosedChoice ? smooth01((u - 0.3f) / 0.7f) : smooth01(u));
            v.flash = g_wheelClosedChoice ? (u < 0.4f ? 1.0f : 1.0f - smooth01((u - 0.4f) / 0.6f)) : 0.0f;
        }
        v.pose = g_wheelPose;
        // (by hand: its size with its distance, vr_item_wheel.h wheel_size_by_hand; with the stick its own)
        v.size = (g_wheelPointing ? wheel_size_by_hand(c.itemWheelDistance) : kWheelSize) * scale;
        v.version = g_wheelVersion;
        v.pages = g_wheelPages;
        v.icons = g_wheelIcons;
        v.page = g_wheel.page();
        v.index = g_wheel.index();
        v.grow = g_wheelGrow;
        v.pointing = g_wheelPointing;
        v.byTrigger = g_wheelByTrigger;
        v.button = int(c.itemWheelButton);
    }
    set_wheel_view(v);
}
// gone at once (VR stopped, the controllers gone): no closing
void hide_wheel(const Config& c) {
    g_wheelClosing = -1;
    show_wheel(c, false);
}
// the pages from the save; the selection stays on the key it was on (or, when it opens, the button's own item)
void read_wheel_pages(int button, bool opening) {
    const uint32_t b = save_base();
    std::vector<WheelPageItems> pages = b ? wheel_pages(read_wheel_save(b)) : std::vector<WheelPageItems>{};
    uint8_t keep = kNoItem;
    if (opening) {
        keep = b ? ld8(b + kSaveSelectKeys + button) : kNoItem;
    } else if (g_wheel.page() < int(g_wheelPages.size()) && g_wheel.index() >= 0 &&
               g_wheel.index() < int(g_wheelPages[g_wheel.page()].entries.size())) {
        keep = g_wheelPages[g_wheel.page()].entries[g_wheel.index()].key;
    }
    auto same = [](const std::vector<WheelPageItems>& a, const std::vector<WheelPageItems>& z) {
        if (a.size() != z.size()) return false;
        for (size_t p = 0; p < a.size(); ++p) {
            if (a[p].page != z[p].page || a[p].entries.size() != z[p].entries.size()) return false;
            for (size_t i = 0; i < a[p].entries.size(); ++i) {
                const WheelEntry &x = a[p].entries[i], &y = z[p].entries[i];
                if (x.key != y.key || x.item != y.item || x.count != y.count || x.button != y.button) return false;
            }
        }
        return true;
    };
    if (!opening && same(pages, g_wheelPages)) return;
    g_wheelPages = std::move(pages);
    std::vector<int> sizes;
    int page = opening ? 0 : g_wheel.page(), index = opening ? 0 : g_wheel.index();
    for (size_t p = 0; p < g_wheelPages.size(); ++p) {
        sizes.push_back(int(g_wheelPages[p].entries.size()));
        for (size_t i = 0; i < g_wheelPages[p].entries.size(); ++i)
            if (keep != kNoItem && g_wheelPages[p].entries[i].key == keep) page = int(p), index = int(i);
    }
    // by hand: it opens on the page of the button's item, with nothing chosen until the hand is over an item; read again,
    // the item the hand is over stays chosen (wherever it moved to), or, with none, the page stays
    if (g_wheel.pointing() && (opening || g_wheel.index() < 0)) index = -1;
    g_wheel.set_pages(sizes);
    g_wheel.select(page, index);
    ++g_wheelVersion;
}
// returns whether the wheel has the right stick (and the off hand's buttons) this read
bool update_item_wheel(const Config& c, const xr::Views* head, float dt) {
    const int off = 1 - dominant_side(c);
    const auto& hand = g_input.hand[off];
    const auto& right = g_input.hand[1];  // the physical right controller's stick, whichever hand holds the sword
    WheelInput in;
    in.allowed = wheel_allowed(c);
    // the hand as the sword's shoulder draw takes it (hand.active: a pose held through a short gap counts). Since
    // 019c45db (2026-11-22) the shoulder is only behind the head's plane (behind_shoulders), where the cameras lose the
    // controller and its pose is held; with "&& !hand.held" here the off hand never counted at the shoulder there, and
    // the last-item pull stopped working (2026-11-24, the owner: "when i reach over my off hand i can no longer pull out
    // the last item ... i do the same motion to grab my sword, also is off camera and it still works")
    in.tracked = g_input.valid && hand.active && head;
    if (head) in.hand = rotate(conjugate(yaw_quat(g_bodyYaw)), hand.grip.position - head->head.position);
    in.side = off ? 1 : -1;
    in.swordReaching = g_reach.inside;
    in.grip = g_gripLatch[off].closed;
    in.shoulderOpens = c.shoulderItemWheel;  // (off: the grip at the shoulder takes out the last used item, below)
    // the last item Link held out (the shoulder's pull takes it out again): an inventory item in his hand, not the sword
    // or nothing (0x100 and above)
    {
        const uint32_t l = g_link.link;
        if (l && g_link.valid) {
            const uint16_t it = game_item(l);
            // (not 0: no item Link holds out; his equip slot reads 0 as he is set up, and the log then said "last used
            // item: Item (item 00)", so a pull before any real item said it was no longer in the inventory)
            if (it < kNoItem && it != 0 && it != g_lastItem) {
                g_lastItem = uint8_t(it);
                LOG("[vr] last used item: %s (item %02X)", item_name(g_lastItem), g_lastItem);
            }
        }
    }
    in.stickX = right.active ? right.stickX : 0.0f;
    in.stickY = right.active ? right.stickY : 0.0f;
    in.cancel = right.stickClick && !g_wheelClickWas;
    g_wheelClickWas = right.stickClick;
    // the sword hand's trigger opens it while Link holds nothing (docs/VR_ITEM_WHEEL.md); it presses no button of its own
    in.trigger = (g_input.held & (1u << int(Action::MainTrigger))) != 0;
    in.triggerHand = g_input.valid && g_input.hand[dominant_side(c)].active && head;
    {
        const uint32_t l = g_link.link;
        // (and with the sword out, the sword only, no other weapon: the owner, 2026-12-02, "when the sword is out (only
        // the sword no other weapons), let the user open the item wheel menu with trigger still"; the choice taken out
        // puts the sword away as its item button does. The sword hand's swings are off while it chooses: wheel_sword_hand)
        const uint16_t it = l && g_link.valid ? game_item(l) : uint16_t(0);
        in.emptyHanded = l && g_link.valid && (it == 0x100 /* kItemNone */ || it == 0x103 /* the sword */) &&
                         !carries_overhead(l) && !g_reach.inside;  // (not while the hand draws the sword at its shoulder)
    }
    // choosing by hand (vr.itemWheelHand): the hand that opened it (the sword hand for the trigger, the off hand for the
    // shoulder), at its controller-estimated fingertip (vr.gamepad.touch.fingertip, as for touching the GamePad), in the
    // wheel's frame. Before it opens nothing reads it
    in.pointing = c.itemWheelHand;
    in.wheelSize = c.itemWheelHand ? wheel_size_by_hand(c.itemWheelDistance) : kWheelSize;
    if (g_wheel.open()) {
        const int h = g_wheelHand;
        const auto& ph = g_input.hand[h];
        const bool tracked = g_input.valid && ph.active && !ph.held && head;
        // as seen: the item the fingertip covers from the eyes (wheel_seen_point)
        Vec3 seen;
        if (tracked) {
            const Vec3 tip = handheld::fingertip_point(handheld_config(c), ph.grip, h ? 1 : -1);
            const Quat back = conjugate(g_wheelPose.orientation);
            const Vec3 eyeLocal = rotate(back, head->head.position - g_wheelPose.position);
            const Vec3 tipLocal = rotate(back, tip - g_wheelPose.position);
            in.pointerTracked = wheel_seen_point(eyeLocal, tipLocal, seen);
            in.pointer = seen;
            // (diagnostics, logged when it closes: where the hand was while it was open)
            ++g_wheelDiag.reads;
            if (!in.pointerTracked) ++(tipLocal.z < -kWheelSeenThrough ? g_wheelDiag.through : g_wheelDiag.nearEye);
            g_wheelDiag.furthest = std::max(g_wheelDiag.furthest, eyeLocal.z - tipLocal.z);
        } else {
            ++g_wheelDiag.untracked;
        }
    }
    in.dt = dt;
    const int button = int(c.itemWheelButton);
    const int pageBefore = g_wheel.page(), indexBefore = g_wheel.index();
    const bool wasOpen = g_wheel.open();
    const WheelEvent e = g_wheel.update(in);
    // (diagnostics, 2026-11-24: the shoulder's pull "missed") the off hand's grip closed near its shoulder with the
    // wheel idle and nothing reaching: where the hand was (the body's frame from the head)
    {
        static bool gripWas = false;
        if (in.grip && !gripWas && in.tracked && in.allowed && in.emptyHanded && g_wheel.phase() == WheelPhase::Idle) {
            const float d = length(in.hand - shoulder_reach_point(in.side));
            if (d < 0.5f)
                LOG("[vr] shoulder: the off hand's grip closed %.2f m from the shoulder's point (it reaches %.2f), at %.2f "
                    "%.2f %.2f m%s: %s", double(d), double(kShoulderReachEnter), double(in.hand.x), double(in.hand.y),
                    double(in.hand.z), hand.held || hand.estimated ? " (the runtime: not tracked)" : "",
                    d >= kShoulderReachEnter ? "too far from it"
                    : !behind_shoulders(in.hand, false, in.side) ? (in.hand.y < kShoulderBottom ? "below the armpit" : "in front of the head")
                    : "not taken (the hand never left the shoulder since the last pull, or the sword's reach has it)");
        }
        gripWas = in.grip;
    }
    // (diagnostics, 2026-11-06: "on the boat the right trigger isn't opening the item wheel" in first person) the trigger
    // pressed while Link rides the boat and the wheel stays shut: why, once a press
    {
        static bool trigWas = false;
        const uint32_t l = g_link.link;
        if (in.trigger && !trigWas && l && g_link.valid && (ld32(play() + kPlayPlayerStatus0) & kShipRide) &&
            g_wheel.phase() == WheelPhase::Idle && !e.opened)
            LOG("[vr] item wheel on the boat: the trigger pressed, not opened (allowed %d: third person %d, play %d, menu %d, "
                "aiming %d; empty-handed %d: item 0x%X; the hand tracked %d; action 0x%X)",
                int(in.allowed), int(g_thirdPerson.load()), int(aspect::gameplay_camera()),
                int(gfx::display_gamepad_menu_open()), int(mods::camera_mouse::aiming_item(ld32(l + kCurProc))),
                int(in.emptyHanded), unsigned(game_item(l)), int(in.triggerHand), unsigned(ld32(l + kCurProc)));
        trigWas = in.trigger;
    }
    if (e.opened) {
        g_wheelPointing = g_wheel.pointing();
        g_wheelByTrigger = g_wheel.by_trigger();
        g_wheelHand = g_wheelByTrigger ? dominant_side(c) : off;
        g_wheelOpenFor = 0;
        g_wheelClosing = -1;
        g_wheelPulseIn = 0;
        g_wheelDiag = {};
        g_wheelIcons = wheel_icon_frames();
        read_wheel_pages(button, true);
        g_wheelGrow.assign(g_wheel.page() < int(g_wheelPages.size()) ? g_wheelPages[g_wheel.page()].entries.size() : 0, 0.0f);
        g_wheelReadIn = 0.25f;
        g_wheelYaw = g_bodyYaw;
        session().haptic(g_wheelHand, 0.35f, 0.04f);
        LOG("[vr] item wheel: opened by the %s (%zu pages; chosen %s; the choice goes on %s)",
            g_wheelByTrigger ? "sword hand's trigger" : "shield hand at its shoulder", g_wheelPages.size(),
            g_wheelPointing ? "by hand" : "with the right stick", button == 0 ? "X" : button == 1 ? "Y" : "R");
    } else if (g_wheel.open() && (g_wheelReadIn -= dt) <= 0) {
        g_wheelReadIn = 0.25f;
        read_wheel_pages(button, false);  // the inventory changed while it is open (a pickup, a bottle filled)
    }
    // the page changed: drawn again whole, every highlight down; the chosen item changed: one light pulse on the
    // choosing hand (by hand only on an item, not for leaving one, and not again within 0.06 s: no buzzing at an edge)
    g_wheelPulseIn -= dt;
    if (g_wheel.open() && g_wheel.page() != pageBefore) {
        ++g_wheelVersion;
        g_wheelGrow.assign(g_wheel.page() < int(g_wheelPages.size()) ? g_wheelPages[g_wheel.page()].entries.size() : 0, 0.0f);
    }
    if (g_wheel.open() && !e.opened && (g_wheel.page() != pageBefore || g_wheel.index() != indexBefore)) {
        if ((g_wheel.index() >= 0 || !g_wheelPointing) && g_wheelPulseIn <= 0) {
            session().haptic(g_wheelPointing ? g_wheelHand : 1, 0.15f, 0.02f);
            g_wheelPulseIn = 0.06f;
        }
    }
    if (g_wheel.open() && g_wheelPointing && !e.opened) {
        ++(g_wheel.index() >= 0 ? g_wheelDiag.overItem : g_wheelDiag.overNone);
        if (g_wheel.index() != indexBefore && g_wheel.index() >= 0) ++g_wheelDiag.changes;
    }
    if (wasOpen && g_wheelPointing && (e.committed || e.cancelled)) {
        const WheelDiag& d = g_wheelDiag;
        LOG("[vr] item wheel: by hand while open: %d reads; over an item %d, over none %d (the middle or off it), the "
            "fingertip not out in front of the eyes %d, through the wheel %d, not tracked %d; the item changed %d times; "
            "the fingertip came %.0f cm out in front of the eyes at most", d.reads, d.overItem, d.overNone, d.nearEye,
            d.through, d.untracked, d.changes, double(d.furthest) * 100.0);
    }
    // the highlights' animation: the chosen item's rising, the others' falling
    if (g_wheel.open()) {
        g_wheelOpenFor += dt;
        if (g_wheelGrow.size() != (g_wheel.page() < int(g_wheelPages.size()) ? g_wheelPages[g_wheel.page()].entries.size() : 0))
            g_wheelGrow.assign(g_wheel.page() < int(g_wheelPages.size()) ? g_wheelPages[g_wheel.page()].entries.size() : 0, 0.0f);
        for (size_t i = 0; i < g_wheelGrow.size(); ++i) {
            const float target = int(i) == g_wheel.index() ? 1.0f : 0.0f;
            const float step = dt / kWheelGrowTime;
            g_wheelGrow[i] = target > g_wheelGrow[i] ? std::min(target, g_wheelGrow[i] + step) : std::max(target, g_wheelGrow[i] - step);
        }
    }
    if (wasOpen && (e.committed || e.cancelled)) {
        g_wheelClosing = 0;  // shrinking away (lit up, with a choice)
        g_wheelClosedChoice = e.committed;
    }
    if (e.committed) {
        const int p = g_wheel.page(), i = g_wheel.index();
        if (p < int(g_wheelPages.size()) && i >= 0 && i < int(g_wheelPages[p].entries.size())) {
            const WheelEntry& chosen = g_wheelPages[p].entries[i];
            wheel_assign(button, chosen.key);
            if (i < int(g_wheelGrow.size())) g_wheelGrow[size_t(i)] = 1.0f;
            session().haptic(g_wheelPointing ? g_wheelHand : off, 0.6f, 0.06f);
            // the forward pull takes the item out: its button pressed for two logic steps from the next (the game reads
            // the new item there), as a swing presses B; not for what a press would use up (wheel_presses_button)
            const bool press = wheel_presses_button(chosen.item);
            if (press) {
                const uint64_t st = interp::logic_steps();
                g_wheelPressFrom = st + 1;
                g_wheelPressTo = st + 3;
                g_wheelPressBit = button == 0 ? pad::kX : button == 1 ? pad::kY : pad::kR;
            }
            LOG("[vr] item wheel: %s (item %02X, save key %02X) put on %s%s", item_name(chosen.item), chosen.item, chosen.key,
                button == 0 ? "X" : button == 1 ? "Y" : "R", press ? " and taken out" : "");
        }
    }
    if (e.cancelled) {
        if (in.cancel) g_wheelClickUsed = true;  // the click's release is not the view toggle
        LOG("[vr] item wheel: closed without a choice (%s)", e.why);
    }
    // (2026-11-22, the owner: "now lets just have it pull out your last used item") the off hand's grip at its shoulder:
    // the last item Link held out taken out again, its item button pressed for two logic steps as the wheel's choice is.
    // Taken off its button since: put back on vr.itemWheelButton first (if still in the inventory). None used yet: the
    // item on vr.itemWheelButton
    if (e.pulled) {
        uint8_t items[3];
        for (int i = 0; i < 3; ++i) items[i] = ld8(play() + kPlaySelectItems + i);
        const uint32_t l = g_link.link;
        const uint16_t held = l && g_link.valid ? game_item(l) : 0x100;
        const uint8_t holding = held < kNoItem ? uint8_t(held) : kNoItem;
        int b = last_item_button(items, g_lastItem, button, holding);
        uint8_t item = b >= 0 ? items[b] : kNoItem;
        const char* why = g_lastItem == kNoItem ? "nothing used yet and nothing on the wheel's button"
                          : g_lastItem == holding ? "Link holds it already" : "it is no longer in the inventory";
        if (b < 0 && g_lastItem != kNoItem && g_lastItem != holding) {
            if (const uint32_t sb = save_base()) {
                for (const auto& pg : wheel_pages(read_wheel_save(sb))) {
                    for (const auto& en : pg.entries)
                        if (en.item == g_lastItem) {
                            wheel_assign(button, en.key);
                            b = button;
                            item = g_lastItem;
                            break;
                        }
                    if (b >= 0) break;
                }
            }
        }
        if (b >= 0 && !wheel_presses_button(item)) {
            LOG("[vr] shoulder: %s is on %c; not taken out (a press would use it up)", item_name(item), "XYR"[b]);
            session().haptic(off, 0.25f, 0.03f);
        } else if (b >= 0) {
            const uint64_t st = interp::logic_steps();
            g_wheelPressFrom = st + 1;
            g_wheelPressTo = st + 3;
            g_wheelPressBit = b == 0 ? pad::kX : b == 1 ? pad::kY : pad::kR;
            session().haptic(off, 0.6f, 0.06f);
            LOG("[vr] shoulder: the last used item taken out: %s (item %02X, button %c)", item_name(item), item, "XYR"[b]);
        } else {
            LOG("[vr] shoulder: nothing taken out (%s)", why);
        }
    }
    // where it shows. With the stick: ahead, a little to the off hand's side and below the eyes, turned towards the head,
    // following the head (it was 0.42 m ahead, 0.17 to the side and 0.12 below: too close to the face and off to the
    // side, said in the headset). By hand: within arm's reach (vr.itemWheelDistance ahead of the eyes, 0.5 m), lower,
    // a little to the choosing hand's side, turned to the head once and then still where it opened, so the hand can
    // reach into it as into something in the room
    if (g_wheel.open() && head) {
        if (g_wheelPointing) {
            if (e.opened) {
                const float side = g_wheelHand ? 1.0f : -1.0f;
                g_wheelPose.position = head->head.position +
                                       rotate(yaw_quat(g_wheelYaw), wheel_offset_by_hand(c.itemWheelDistance, side));
                const Vec3 z = normalize(head->head.position - g_wheelPose.position);
                const Vec3 x = normalize(cross(Vec3{0, 1, 0}, z));
                if (finite(z) && finite(x)) g_wheelPose.orientation = from_basis(x, cross(z, x), z);
            }
        } else {
            const Vec3 at = head->head.position + rotate(yaw_quat(g_wheelYaw), Vec3{0.04f * float(in.side), -0.06f, -0.65f});
            g_wheelPose.position = e.opened ? at : lerp(g_wheelPose.position, at, 1.0f - std::exp(-dt * 10.0f));
            const Vec3 z = normalize(head->head.position - g_wheelPose.position);
            const Vec3 x = normalize(cross(Vec3{0, 1, 0}, z));
            if (finite(z) && finite(x)) g_wheelPose.orientation = from_basis(x, cross(z, x), z);
        }
    }
    // closing: shrinking away where it was (gone at once when it was cancelled by play: an event, a menu)
    if (g_wheelClosing >= 0) {
        g_wheelClosing += dt;
        if (g_wheelClosing > (g_wheelClosedChoice ? kWheelCloseTime : kWheelCancelTime) || !in.allowed) g_wheelClosing = -1;
    }
    show_wheel(c, (g_wheel.open() || g_wheelClosing >= 0) && head);
    return g_wheel.consumes_stick();
}

// ---- the wrist HUD (vr_wrist_hud.h, docs/VR_WRIST_HUD.md): one update per pad read
// the hearts on top of the left wrist, the item buttons underneath it, the magic bar on top of the right wrist, the
// rupees underneath it (moved there 2026-11-09, asked for: the magic on top, as the hearts on the other side), placed
// from the controllers' grip poses (tracking space), each shown while it faces the eyes, in normal play. What they
// show is the save's: its life and maximum, its rupees, and the items the game has on X, Y and R
void update_wrist_hud(const Config& c, const xr::Views* head) {
    static bool shown[kWristPanels] = {};
    WristHudView v;
    const uint32_t b = save_base();
    // first person only: third person shows the game's own HUD (vr_ui.h)
    const bool normalPlay = running() && !g_thirdPerson.load() && b && head && g_input.valid && aspect::gameplay_camera() &&
                            !subject_zoom_view() &&
                      !gfx::display_gamepad_menu_open();
    if (b) {
        v.maxLife = ld16(b + kSaveMaxLife);
        v.life = ld16(b + kSaveLife);
        v.rupees = ld16(b + kSaveRupees);
        v.maxMagic = ld8(b + kSaveMaxMagic);
        v.magic = std::min<int>(ld8(b + kSaveMagic), v.maxMagic);
        v.testMode = test_env::active();  // (docs/VR_TEST_ENVIRONMENT.md: the rupees' panel says so)
        static std::vector<int> frames;
        if (frames.empty()) frames = wheel_icon_frames();
        for (int i = 0; i < 3; ++i) {
            v.items[i] = ld8(play() + kPlaySelectItems + i);
            v.icons[i] = v.items[i] < 256 ? frames[size_t(v.items[i])] : -1;
        }
    }
    // (the magic bar only once Link has magic: the save's maximum 0 before the first meter)
    const bool enabled[kWristPanels] = {c.armHearts, c.wristItems, c.wristRupees, c.wristMagic && v.maxMagic > 0};
    const float scale = std::clamp(c.wristHudScale, 0.5f, 2.0f);
    // metres (the picture's aspects); the hearts and rupees a quarter bigger than at first (asked for in the headset)
    const float sizes[kWristPanels][2] = {{0.17f, 0.0319f}, {0.10f, 0.034f}, {0.115f, 0.0431f},  // hearts, rupees larger again
                                          {0.17f, 0.02125f}};  // (the magic bar as wide as the hearts)
    const WristPlacement at{c.wristHudAlong, c.wristHudLift};
    for (int i = 0; i < kWristLabel; ++i) {  // (the four wrist panels; the label below)
        const int side = i == kWristRupees || i == kWristMagic ? 1 : 0;  // the physical left or right controller
        const auto& hand = g_input.hand[side];
        bool on = normalPlay && enabled[i] && hand.active;
        if (on) {
            // the hearts and magic nearer the wrist (asked for in the headset, twice: closer in): a third of the lift; the
            // panels under the wrists (the items, the rupees) at the full lift, off the palm
            const bool under = i == kWristItems || i == kWristRupees;
            const WristPlacement place = under ? at : WristPlacement{at.along, at.lift * 0.35f};
            v.pose[i] = wrist_panel_pose(hand.grip, WristPanel(i), place);
            on = wrist_panel_facing(v.pose[i], head->head.position, shown[i]);
            // the hearts and rupees straight and level, turned to the eyes (asked for in the headset: easier to read);
            // where they sit and when they show stay the wrist's
            if (i != kWristItems) {
                const Vec3 headRight = rotate(head->head.orientation, Vec3{1, 0, 0});
                v.pose[i].orientation = level_facing(v.pose[i].position, head->head.position, Vec3{headRight.x, 0, headRight.z});
            }
        }
        v.width[i] = sizes[i][0] * scale;
        v.height[i] = sizes[i][1] * scale;
        v.visible[i] = on;
        if (on != shown[i]) {
            shown[i] = on;
            static const char* const names[kWristPanels] = {"hearts (top of the left wrist)", "item buttons (under the left wrist)",
                                                            "rupees (under the right wrist)", "magic (top of the right wrist)"};
            LOG("[vr] wrist HUD: %s %s", names[i], on ? "shown" : "hidden");
        }
    }
    // the Free Roam Camera's label (vr_sail_view.h): "Free Roam" in red at the top of the view, held in the view, while
    // the Free Roam Camera is shown in normal play
    {
        // (not shown any more, asked for 2026-11-06: kFreeRoamLabel)
        const bool on = kFreeRoamLabel && running() && g_view.mode == ViewMode::FreeRoam && aspect::gameplay_camera() &&
                        !gfx::display_gamepad_menu_open();
        const LabelPlacement place;
        const WristRect& r = kWristRects[kWristLabel];
        v.visible[kWristLabel] = on;
        v.inView[kWristLabel] = true;
        v.pose[kWristLabel] = label_pose(place);
        v.width[kWristLabel] = place.width;
        v.height[kWristLabel] = place.width * float(r.h) / float(r.w);
        if (on != shown[kWristLabel]) {
            shown[kWristLabel] = on;
            LOG("[vr] free roam: its label %s", on ? "shown at the top of the view" : "hidden");
        }
    }
    set_wrist_hud(v);
}

// ---- input

// ---- the handheld GamePad (vr_handheld.h, docs/VR_HANDHELD_GAMEPAD.md): each pad read, after the item wheel. Drawn
// from either hip with either hand's grip, held in that hand (its grip and trigger the device's: sync_input_locked),
// put back at a hip or with that hand's trigger (the fallback), its screen touched with the other hand's fingertip
void handheld_off(const char* why) {
    if (g_hhTouch.cancel() || g_hhTouching) LOG("[vr] handheld GamePad: touch let go (%s)", why);
    g_hhTouching = false;
    g_hhNoSwing[0] = g_hhNoSwing[1] = false;
    handheld::set_view({});
}
void update_handheld(const Config& c, const xr::Views* head, float dt) {
    handheld::HandheldConfig hc = handheld_config(c);
    for (int h = 0; h < 2; ++h)  // (a claimed grip the tablet's until let go: g_hhGripClaim)
        if (!g_hhGrip[h].closed) g_hhGripClaim[h] = false;
    g_hhOut = false;  // (set again below while it is out)
    if (hc.enabled) ::gfxvk::vr_handheld_draw::want_prewarm();  // (made ahead: no freeze at the first pull-out)
    // one grab zone, the same in every view, both hands (the owner, 2026-11-23: "In God mode for all God modes let the
    // players grab the tablet if they reach in on their own physical body too", then "Use the same 1 grab zone for both
    // grips"): the whole body but the back of the shoulders, the God Hands' views too (until then they took it from
    // behind the shoulders only, docs/VR_GOD_HANDS_PLAN.md stage 3)
    const bool freeRoam = g_view.mode == ViewMode::FreeRoam && aspect::gameplay_camera();
    // (2026-11-26, the owner: "King of Red Lion Boat View, can we let the user pull out the Tablet like in free roam boat
    // view ... Just copy how free roam does it. But dont enable full god hands mode") the boat's views, the Free Roam
    // Camera and the King of Red Lions' (vr_sail_view.h boat_view_mode), take the tablet the same way: a reach first,
    // the sail no item, the Cyclos Hands shown while it is out (handheld::hands_for_tablet). Full Cyclos Hands mode (the
    // toggle, grabbing, the zoom) stays the Free Roam Camera's (godViews)
    const bool boatView = boat_view_mode(g_view.mode) && aspect::gameplay_camera();
    const bool godViews = (freeRoam || (kGhThirdPerson && g_view.mode == ViewMode::ThirdPerson && g_ghOn.load())) &&
                          god_hands_config(c).enabled;
    hc.shoulders = false;
    // seated: the lap counts for taking it out (vr_handheld.h kLap; 2026-11-23, the headset: "trouble reaching for the
    // tablet and taking it out when seated"). vr.posture seated, or the headset under 1.35 m over the floor (the STAGE
    // space's origin is the floor; up again past 1.45 m: hysteresis), so standing keeps the body alone
    {
        static bool seated = false;
        const bool wasSeated = seated;
        if (c.posture == Posture::Seated) {
            seated = true;
        } else if (head && session().stage_space()) {
            const float y = head->head.position.y;
            seated = seated ? y < 1.45f : y < 1.35f;
        } else {
            seated = false;
        }
        if (seated != wasSeated)
            LOG("[vr] handheld GamePad: %s (%s): the lap %s for taking it out", seated ? "seated" : "standing",
                c.posture == Posture::Seated ? "vr.posture" : head && session().stage_space() ? "the headset's height over the floor"
                                                                                             : "no floor known",
                seated ? "counts" : "doesn't count");
        // (not with the Cyclos Hands on: handheld::lap_counts, the space in front is theirs, the tablet reached for on
        // the body; the hands' rays use the same zone, g_hhInZone)
        hc.lap = handheld::lap_counts(seated, g_ghOn.load() && godViews);
    }
    if (!hc.enabled) {
        if (g_hh.phase() != handheld::Phase::Holstered) {
            handheld::HolsterInput off;
            off.dismiss = true;
            g_hh.update(off, hc);
            LOG("[vr] handheld GamePad: put away (the GamePad screen setting is no longer Handheld)");
        }
        handheld_off("the handheld is off");
        g_hhInZone[0] = g_hhInZone[1] = false;  // (no holster: no zones)
        return;
    }
    const int swordSide = dominant_side(c);
    // the hands' velocities, measured between the poses' own times (the pad is read more often than poses change)
    static XrTime lastPoseTime = 0;
    static Vec3 lastPos[2];
    static Vec3 velocity[2];
    const XrTime poseTime = display_time();
    const bool newPose = poseTime != lastPoseTime;
    const float poseDt = lastPoseTime && poseTime > lastPoseTime ? float(double(poseTime - lastPoseTime) * 1e-9) : 0.0f;
    handheld::HolsterInput in;
    // the grips' own controls first (the owner, 2026-11-23: "tablet shows up in 3rd person view and boat views when grip
    // it press and god mode is off, it should only function when god mode is on ... controller maps don't take
    // precedence like i told you"): in third person and on the boat (riding it, or its Free Roam Camera and neck view)
    // the grips are the D-pad's and the block's, so the GamePad is taken there only while the God Hands are on (then the
    // grips are theirs and the GamePad's, docs/VR_GOD_HANDS_PLAN.md). First person on foot: as before. Turned off there
    // while out: put away
    const SailState sail = sail_state();
    const bool gripsMapped = g_thirdPerson.load() || g_view.mode == ViewMode::ThirdPerson || boat_view_mode(g_view.mode) ||
                             boat_controls(sail);
    const bool ghActive = g_ghOn.load() && godViews;
    // first person on the boat: taken as on land (vr_handheld.h taken_in_view, 2026-11-25)
    const bool boatFirstPerson = boat_controls(sail) && !g_thirdPerson.load() && g_view.mode == ViewMode::FirstPerson;
    // the sail all he holds there (sail_in_hands): his hands count as empty, as in the Free Roam Camera
    const bool sailOnly = boatFirstPerson && handheld::sail_in_hands(boat_hop(sail), g_link.link && g_link.valid &&
                                                                                       boat_weapon_proc(ld32(g_link.link + kCurProc)));
    const bool tabletGated = !handheld::taken_in_view(gripsMapped, ghActive, boatView, boatFirstPerson);
    {
        static int was = -1;
        if (int(tabletGated) != was) {
            was = int(tabletGated);
            LOG("[vr] handheld GamePad: %s", tabletGated ? "not taken in this view: the grips are its controls' (on with the Cyclos Hands)"
                                             : gripsMapped ? (ghActive          ? "taken in this view: the Cyclos Hands are on"
                                                              : boatFirstPerson ? "taken (first person on the boat: a reach first, a resting grip stays the D-pad)"
                                                                                : g_view.mode == ViewMode::Neck ? "taken in the King of Red Lions' view (the Cyclos Hands shown while it is out)"
                                                                                : "taken in the Free Roam Camera (the Cyclos Hands shown while it is out)")
                                                           : "taken (first person)");
        }
    }
    in.allowed = aspect::gameplay_camera() && !g_menuOpen.load() && !conducting() && !tabletGated;
    if (tabletGated && g_hh.phase() != handheld::Phase::Holstered && g_hh.phase() != handheld::Phase::Reaching) {
        in.dismiss = true;
        static bool logged = false;
        if (!logged) logged = true, LOG("[vr] handheld GamePad: put away (this view's grips are its controls' with the Cyclos Hands off)");
    }
    in.dt = dt;
    for (int h = 0; h < 2; ++h) {
        const auto& hand = g_input.hand[h];
        in.tracked[h] = g_input.valid && hand.active && !hand.held && head;
        if (in.tracked[h]) in.hand[h] = handheld::body_from_tracking(head->head.position, g_bodyYaw, hand.grip.position);
        g_hhInZone[h] = in.tracked[h] && (handheld::in_grab_zone(hc, in.hand[h], -1) || handheld::in_grab_zone(hc, in.hand[h], 1));
        if (newPose && poseDt > 0 && hand.active) velocity[h] = (hand.grip.position - lastPos[h]) * (1.0f / poseDt);
        if (newPose) lastPos[h] = hand.grip.position;
        in.velocity[h] = velocity[h];
        in.grip[h] = g_hhGrip[h].closed;
    }
    lastPoseTime = poseTime;
    // busy: the sword hand drawing the sword at its shoulder or holding it; the off hand with the item wheel (its own
    // feature, only read here: a hand reaching for the wheel doesn't take the GamePad)
    // (a sword going back, Sheathing, counts as away: the game's hand is already empty then; the owner's log, 2026-12-02:
    // a reach for the tablet refused as busy while the sword was being sheathed)
    in.busy[swordSide] = g_reach.inside || (g_sword.state != SwordState::Sheathed && g_sword.state != SwordState::Sheathing);
    in.busy[1 - swordSide] = g_wheel.phase() != WheelPhase::Idle && g_wheel.phase() != WheelPhase::Cooldown;
    // and both while Link holds anything (the sword, the shield with it, the bow, an item, something carried): the
    // grab zone is large (the whole body but the back of the shoulders), so a grip there in a fight (a block, the bow's string)
    // must never take the device out. Taken with empty hands only, as the sword's draw and the wheel's trigger are
    {
        const uint32_t l = g_link.link;
        const bool emptyHanded = l && g_link.valid && game_item(l) == 0x100 /* kItemNone */ && !carries_overhead(l);
        // (not in the Free Roam Camera: no fighting there, and while sailing Link holds the sail)
        // (nor sailing in first person: the sail is no item, handheld::sail_in_hands)
        if (!emptyHanded && !boatView && !sailOnly) in.busy[0] = in.busy[1] = true;
        // (a God Hand on Link or the boat, or holding one: its grip is the God Hand's, not the GamePad's)
        if (g_ghOn.load())
            for (int h = 0; h < 2; ++h) in.busy[h] = in.busy[h] || g_ghHandBusy[h].load();
        // (the God Hands' views: both grips together are their toggle; a grab not yet pulled out gives way to it)
        // (only while the God Hands are on, 2026-11-23 audit: "any changes ... gated to God mode")
        if (godViews && g_ghOn.load() && g_hhGrip[0].closed && g_hhGrip[1].closed) in.cancelGrab = true;
    }
    // the fallback: the holding hand's trigger puts it away (never needs the trip back to the hip)
    const int holding = g_hh.hand();
    for (int h = 0; h < 2; ++h) {
        if (g_hh.held() && h == holding && g_hhTrigger[h] && !g_hhTriggerWas[h]) in.dismiss = true;
        g_hhTriggerWas[h] = g_hhTrigger[h];
    }
    // Link takes out an item, a weapon or the sword while it is out: gone from the hand at once (vr_handheld.h
    // put_away_for_link_item; not in the Free Roam Camera)
    {
        const uint32_t l = g_link.link;
        const uint16_t item = l && g_link.valid ? game_item(l) : uint16_t(0x100);
        const bool itemInHand = item != 0x100 /* kItemNone */,
                   swordOut = g_sword.state != SwordState::Sheathed && g_sword.state != SwordState::Sheathing;  // (as busy above)
        if (handheld::put_away_for_link_item(itemInHand, swordOut, boatView || sailOnly, g_hh.phase())) {
            static char why[96];
            if (swordOut || item == 0x103 /* the sword */) std::snprintf(why, sizeof why, "Link took out the sword");
            else if (item < kNoItem) std::snprintf(why, sizeof why, "Link took out %s (item %02X)", item_name(uint8_t(item)), unsigned(item));
            else std::snprintf(why, sizeof why, "Link took out a weapon (0x%X)", unsigned(item));
            in.dismiss = true;
            in.dismissWhy = why;
        }
    }
    const handheld::Phase before = g_hh.phase();
    bool gripPressed[2];
    {
        static bool gripWas[2] = {false, false};
        for (int h = 0; h < 2; ++h) gripPressed[h] = g_hhGrip[h].closed && !gripWas[h], gripWas[h] = g_hhGrip[h].closed;
    }
    const handheld::HolsterEvent e = g_hh.update(in, hc);
    // the tablet first (g_hhGripClaim): a grip pressed with the hand empty in the grab zone (where it may be taken: allowed,
    // the holster on), or pressed while the tablet is out (before this read or from it), is the tablet's until let go
    {
        auto out = [](handheld::Phase p) { return p != handheld::Phase::Holstered && p != handheld::Phase::Reaching; };
        g_hhOut = out(g_hh.phase());
        for (int h = 0; h < 2; ++h) {
            if (!gripPressed[h] || g_hhGripClaim[h]) continue;
            const bool reach = in.allowed && hc.holster && !in.busy[h] && g_hhInZone[h].load();
            if (!reach && !out(before) && !g_hhOut) continue;
            g_hhGripClaim[h] = true;
            static int claimLogs = 0;
            if (claimLogs++ < 50)
                LOG("[vr] handheld GamePad: the %s grip is the tablet's, not its button (%s)", h ? "right" : "left",
                    reach ? "pressed with the hand empty in the grab zone" : "pressed while the tablet is out");
        }
    }
    const int hand = g_hh.hand() >= 0 ? g_hh.hand() : holding;
    auto buzz = [&](int h, float amp, float secs) {
        if (hc.haptics && h >= 0) session().haptic(h, amp, secs);
    };
    if (e.reached) {
        buzz(g_hh.hand(), 0.12f, 0.02f);
        // where (the whole-body zone, 2026-11-22): the proof in a tester's log that this zone runs, and where hands go
        static int reachLogs = 0;
        const int rh = g_hh.hand();
        if (rh >= 0 && reachLogs < 200) {
            ++reachLogs;
            const Vec3 p = in.hand[rh];
            LOG("[vr] handheld GamePad: %s hand in the whole-body grab zone (%s, %s side) at %.2f %.2f %.2f m", rh ? "right" : "left",
                hc.shoulders ? "behind the shoulder" : p.y > hc.zoneTop ? "the chest, the neck or the shoulder's front" : "below the armpit",
                g_hh.hip() < 0 ? "left" : "right", p.x, p.y, p.z);
        }
    }
    if (e.drawn) {
        buzz(g_hh.hand(), 0.45f, 0.05f);
        // held rigidly from now on, at the readable turn it came out at (attached_pose)
        if (head && g_hh.hand() >= 0) {
            const int dh = g_hh.hand();
            g_hhAttach = handheld::attach_rotation(g_hhRealGrip[dh], handheld::held_pose(hc, g_hhRealGrip[dh], dh ? 1 : -1, head->head));
            g_hhAttached = true;
        }
        g_hhSmooth.reset();
        LOG("[vr] handheld GamePad: taken out by the %s hand from the %s hip (%s)", g_hh.hand() ? "right" : "left",
            g_hh.hip() < 0 ? "left" : "right", e.why[0] ? e.why : "the pull");
    }
    if (e.cancelled) LOG("[vr] handheld GamePad: not taken out (%s)", e.why);
    if (e.refusedHand >= 0) {  // (every grip in the zone that didn't take it, and why: the log shows each refusal)
        static int refusals = 0;
        if (++refusals <= 200)
            LOG("[vr] handheld GamePad: the %s grip in the grab zone didn't take it: %s (the hand moved %.0f cm in the last "
                "%.2f s; a reach is %.0f cm)", e.refusedHand ? "right" : "left", e.refused, double(e.moved) * 100.0,
                double(handheld::Holster::kReachWindow), double(handheld::Holster::kReachDistance / hc.sensitivity) * 100.0);
    }
    // ready to put away (the holding hand back on the body): a firm buzz, then a light tick every 0.4 s while it stays
    // there, so the place is felt (2026-11-23, the headset: "the put away point is not rumbling or being indicated")
    static float returnTick = 0;
    if (e.aligned) {
        buzz(hand, 0.5f, 0.06f);
        returnTick = 0.4f;
        LOG("[vr] handheld GamePad: on the body, ready to put away (the grip puts it back)");
    } else if (g_hh.phase() == handheld::Phase::Returning && (returnTick -= dt) <= 0) {
        buzz(hand, 0.2f, 0.02f);
        returnTick = 0.4f;
    }
    if (e.holstered) {
        buzz(holding, 0.5f, 0.06f);
        LOG("[vr] handheld GamePad: put away (%s)", e.why);
    }
    if (!g_hh.held()) g_hhAttached = false;  // (put away, or not out yet: the next draw takes its turn again)
    if (g_hh.phase() != before && g_hh.phase() != handheld::Phase::Holstered && g_hh.phase() != handheld::Phase::Reaching)
        LOG("[vr] handheld GamePad: %s", handheld::phase_name(g_hh.phase()));
    // Link's hand space (below): worked out at the controllers the device is 1/k times its size, so that drawn, its place
    // scaled by k, it is its own size at his hands; the touch's sizes with it (hcLink). k from the last read (eased)
    static float kNow = 1.0f;
    handheld::HandheldConfig hcLink = hc;
    if (kNow > 0.05f && kNow != 1.0f) {
        const float inv = 1.0f / kNow;
        hcLink.scale *= inv;
        hcLink.touchContact *= inv;
        hcLink.fingerRadius *= inv;
        hcLink.touchOffset = hcLink.touchOffset * inv;
    }
    // the device's pose: from the hip into the hand while it comes out, in the hand, back to the hip
    handheld::View v;
    v.scale = hc.scale;
    const int h = g_hh.hand();
    if (head && h >= 0 && (g_hh.visible_in_hand() || g_hh.phase() == handheld::Phase::Grabbed)) {
        const Pose inHand = g_hhSmooth.update(handheld_device(hcLink, h, head->head), dt);
        // it comes out from where the hand took hold (anywhere in the grab zone), and goes back in at the hip
        const Pose from = handheld::holster_pose_at(hc, head->head.position, g_bodyYaw, g_hh.hip(), g_hh.grab_point());
        const Pose hip = handheld::holster_pose(hc, head->head.position, g_bodyYaw, g_hh.hip());
        switch (g_hh.phase()) {
        case handheld::Phase::Grabbed:
        case handheld::Phase::Drawing: v.pose = handheld::blend_pose(from, inHand, g_hh.progress()); break;
        case handheld::Phase::Returning: v.pose = handheld::blend_pose(hip, inHand, g_hh.progress()); break;
        default: v.pose = inHand; break;
        }
        v.visible = true;
        v.held = g_hh.held();
        v.aligned = g_hh.phase() == handheld::Phase::Returning;
    }
    // the touch: the other hand's fingertip on the screen (the screen sits a little below the bezel)
    const int finger = handheld::touch_hand(h);
    handheld::TouchInput ti;
    ti.active = g_hh.phase() == handheld::Phase::Held && !g_menuOpen.load();
    ti.tracked = finger >= 0 && in.tracked[finger] && in.tracked[h];
    ti.dt = dt;  // (a quick touch held for Touch::kMinHold)
    if (v.visible) {
        const handheld::DeviceSize d = handheld::device_size(hcLink);
        ti.screen = compose(v.pose, Pose{Quat{}, {0, 0, -d.screenRecess}});
    }
    if (finger >= 0) ti.fingertip = handheld::fingertip_point(hc, g_input.hand[finger].grip, finger ? 1 : -1);
    // the God Hands shown (the Free Roam Camera, turned on): the God Hand's own index fingertip touches (it is larger,
    // its palm at the controller: its finger is not where a normal hand's is; vr_god_hands.h index_tip)
    const god_hands::GodHandsConfig gc = god_hands_config(c);
    const bool ghShown = gc.enabled && aspect::gameplay_camera() &&
                         ((g_ghOn.load() && (g_view.mode == ViewMode::FreeRoam || (kGhThirdPerson && g_view.mode == ViewMode::ThirdPerson))) ||
                          handheld::hands_for_tablet(boatView, g_ghOn.load(), g_hh.phase()));
    {
        if (finger >= 0 && ghShown) ti.fingertip = god_hands::index_tip(g_hhRealGrip[finger], finger ? 1 : -1, gc);
        static bool ghTouchWas = false;
        if (ghShown != ghTouchWas && finger >= 0) {
            ghTouchWas = ghShown;
            LOG("[vr] handheld GamePad: touched with the %s", ghShown ? "Cyclos Hand's index fingertip" : "controller's fingertip");
        }
    }
    // Link's hand space (the owner's choice, 2026-11-22: "Tablet to Link's hands"; the touch audit: in first person
    // with True size off Link's hands are drawn at the controllers' offsets from the eyes times k, his arm over yours,
    // 0.59 in the logs, while the device was drawn at the controllers themselves: his holding hand drawn 41% nearer the
    // eyes than the device it holds, his touching finger far in front of the screen while the touch was measured at the
    // controller's). The device is worked out as before, at the controllers; it is drawn scaled by k about the eyes,
    // its size with it (vr_handheld.h as_drawn), and the touch is measured at Link's own index fingertip worked out the
    // same way (his hand model's size over k): drawn, both are where his hands are, and his drawn finger on the drawn
    // screen is the touch. True size (his hands at the controllers), third person and the God Hands: as before
    float kWant = 1.0f;
    bool linkHands = false;
    const bool firstPersonHands = !ghShown && !g_thirdPerson.load() && play_view();
    if (firstPersonHands && !c.trueSize) {
        for (int side : {h, finger}) {
            if (side < 0) continue;
            const auto& lag = g_lag[side];
            if (lag.valid && std::isfinite(lag.k) && lag.k > 0.2f && lag.k < 1.5f) {
                kWant = lag.k;
                linkHands = true;
                break;
            }
        }
    }
    const float linkUnit = 1.0f / (std::max(1.0f, world_scale()) * kNow);  // (metres a model unit, worked out: his size drawn)
    g_hhWantsHands.store(v.visible && firstPersonHands, std::memory_order_relaxed);
    // his index fingertip as the game drew it (his hand joint, frame_correct), back into the worked-out space (the
    // drawn place scaled by 1/k about the head: k 1 with True size); without a drawn hand lately, in Link's hand space
    // from the controller as his hand would be. Whenever his hands are drawn in first person, True size too: the touch
    // audit, 2026-11-23, True size (and the moment before his arm's scale is known) measured the touch at the controller's
    // fingertip estimate while his drawn hand, and the cut-out on it, were elsewhere: the ghost hand's mismatch again
    Vec3 drawnFinger{};  // (his finger's way as drawn, tracking space; zero: none drawn lately)
    if (firstPersonHands && finger >= 0) {
        float m[16];
        int model = 0;
        if (head && handheld::drawn_hand(finger ? 1 : -1, m, kDrawnHandAge, &model)) {
            // (the index fingertip of the very hand the game draws on that joint, his arm's own: vr_god_hands.h
            // drawn_index_tip. Until 2026-11-23 the God Hands' bent G-pose shape's fingertip: 6.7 units off his drawn
            // finger, the red dot on a ghost hand)
            const Vec3 drawnTip = god_hands::drawn_fingertip(m, model);
            ti.fingertip = handheld::scale_about(Pose{Quat{}, drawnTip}, head->head.position, 1.0f / kNow).position;
            drawnFinger = god_hands::drawn_finger_dir(m);  // (a turn: the same in the worked-out space)
        } else if (linkHands) {
            ti.fingertip = god_hands::link_index_tip(g_hhRealGrip[finger], finger ? 1 : -1, linkUnit);
        }
    }
    {
        static int was = -1;
        if (int(linkHands) != was && v.visible) {
            was = int(linkHands);
            if (linkHands)
                LOG("[vr] handheld GamePad: drawn at Link's hands (his arm over yours, k %.2f), the touch at his drawn index "
                    "fingertip; the touching hand's shape in depth before the device", double(kWant));
            else
                LOG("[vr] handheld GamePad: drawn at the controllers (%s)", ghShown ? "the Cyclos Hands" : c.trueSize ? "True size"
                                                                           : !firstPersonHands ? "not first person" : "no arm scale yet");
        }
    }
    // two pointers, both live (the owner, 2026-11-23: "Current and second one need to work at the same time and switch
    // when the players hand changes rotation"): the hand's usual point and the extended finger's tip (kPointReach
    // further along the finger, at Link's size in his hand space). The hand's turn picks the one that leads: the finger
    // pointing at the screen (vr_handheld.h finger_points_at: its line through the screen's face) the finger's tip,
    // otherwise the hand's point; it switches the moment the turn does, mid-touch too. A touch goes on while either
    // point is on the screen (handheld::pick_pointer), so a switch never lets go of it
    {
        static bool pointing = false;
        // (each point's place at the last read, and the screen's then: a switch while not touching judges the new
        // point's own way in, handheld::Touch::rebase)
        static Vec3 handWas{}, tipWas{};
        static Pose screenWas{};
        static bool haveWas = false;
        const bool can = finger >= 0 && v.visible && ti.tracked && finite(ti.fingertip);
        // (his drawn finger's way when his hand is drawn: the extended tip along the finger you see; else the
        // controller's forward, as the God Hands' finger)
        const Vec3 fingerDir = finite(drawnFinger) && length(drawnFinger) > 0.5f ? drawnFinger
                               : finger >= 0 ? god_hands::finger_dir(g_hhRealGrip[finger].orientation) : Vec3{};
        if (can) {
            const bool now = handheld::finger_points_at(ti.screen, handheld::device_size(hcLink), ti.fingertip, fingerDir, pointing);
            if (now != pointing)
                LOG("[vr touch] the %s hand turned: %s leads", finger ? "right" : "left",
                    now ? "the finger's tip (pointing at the screen)" : "the hand's point");
            pointing = now;
            const float reach = handheld::kPointReach * (linkHands && kNow > 0.05f ? 1.0f / kNow : 1.0f);
            const Vec3 tip = ti.fingertip + normalize(fingerDir) * reach;
            const float press = (hcLink.touchContact + hcLink.fingerRadius) * hcLink.touchSensitivity;
            const handheld::Pointer used = handheld::pick_pointer(ti.screen, handheld::device_size(hcLink), ti.fingertip, tip,
                                                                  pointing, g_hhTouch.touching(), press + handheld::Touch::kGap);
            static handheld::Pointer usedWas = handheld::Pointer::Hand;
            if (used != usedWas && g_hhTouch.touching())
                LOG("[vr touch] the touch carried on by the %s", used == handheld::Pointer::Finger ? "finger's tip" : "hand's point");
            if (used != usedWas && haveWas)
                g_hhTouch.rebase(screenWas, used == handheld::Pointer::Finger ? tipWas : handWas, hcLink);
            usedWas = used;
            handWas = ti.fingertip, tipWas = tip, screenWas = ti.screen, haveWas = true;
            if (used == handheld::Pointer::Finger) ti.fingertip = tip;
        } else {
            pointing = false;
            haveWas = false;
        }
        v.pointing = can && pointing;
    }
    const handheld::TouchEvent te = g_hhTouch.update(ti, hcLink);
    touch_log(te, ti, hcLink, dt, linkHands ? kNow : 1.0f);
    kNow = dt > 0 ? kNow + (kWant - kNow) * (1.0f - std::exp(-dt / kLinkSpaceEase)) : kWant;  // (the next read's)
    if (std::fabs(kNow - kWant) < 1e-3f) kNow = kWant;
    if (te.down) {
        buzz(finger, 0.25f, 0.015f);
        LOG("[vr] handheld GamePad: touch at %.0f, %.0f", double(te.u * handheld::kScreenPixelsX), double(te.v * handheld::kScreenPixelsY));
    }
    if (te.up) {
        buzz(finger, 0.08f, 0.01f);
        LOG("[vr] handheld GamePad: touch let go (%s)", te.why);
    }
    // (2026-12-08, the owner: "clicking the chart should display the chart ... and X on the corner should close it";
    // 2026-12-09: "a copied overlay on to our tablet with the X button to close", "it should always be the full treasure
    // map", "we just want the charts", "for all charts") the treasure chart copy. The HD game shows a chart only small in
    // the sea map menu's left panel (TreMap_00 there), and tapping the chart (event 0x5F, 0269B330) only marks its spot
    // on the sea map the first time. A tap on the panel's chart icon or chart picture (aspect::sea_chart_panel, where the
    // game drew them) shows VR's copy of that chart filling the screen (vr_chart_copy.h: composed from the game's own
    // pictures of the chart's sea square, with the treasure mark where the game puts it), with a close button touched
    // as the screen's other buttons: that touch closes it and does not reach the game. The tap reaches the game as before.
    // A tap: down on the chart, up within 0.7 s, at most 60 pixels away (the owner's log, 2026-12-09: 22 touches on the
    // chart drifted 5 to 90 pixels, the game paging on none of them; 20 was far too few), the game not paging the charts meanwhile (the selected chart and
    // the icon's place the same). Closed by its X, the sea map leaving the GamePad screen, or the tablet put away
    bool closeTouch = false;
    {
        static bool open = false, closing = false, tapOk = false;
        static float downU = 0, downV = 0, downIcon = 0;
        static int downChart = -1;
        static std::chrono::steady_clock::time_point downAt{};
        aspect::ChartPanel cp;
        const char* panelWhy = nullptr;
        const bool panel = aspect::sea_chart_panel(cp, &panelWhy);  // (cp: the last place drawn, even when false)
        auto inside = [](const float* r, float u, float v, float pad) {
            return u >= r[0] - pad && u <= r[2] + pad && v >= r[1] - pad && v <= r[3] + pad;
        };
        // (the chart picture only below the icon's row: the paging arrows stand either side of the icon, down to its
        // bottom, over the picture's top)
        auto on_chart = [&](float u, float v, float pad) {
            return inside(cp.icon, u, v, pad) || (inside(cp.chart, u, v, pad) && v > cp.icon[3]);
        };
        if (open && (!panel || !g_hh.held())) {
            open = false;
            LOG("[vr] handheld GamePad: the chart copy closed (%s)", !panel ? "the sea map left the GamePad screen" : "the tablet put away");
        }
        if (te.down && open && handheld::close_button_hit(te.u, te.v)) {
            open = false, closing = true;
            buzz(finger, 0.35f, 0.02f);
            LOG("[vr] handheld GamePad: the chart copy closed by its X (the GamePad picture again)");
        }
        if (te.down && !open && !closing) {
            downU = te.u, downV = te.v, downAt = std::chrono::steady_clock::now();
            const bool onChart = on_chart(te.u, te.v, 0);
            tapOk = panel && g_hh.held() && onChart;
            downChart = tapOk ? chart_copy::selected_chart() : -1;
            downIcon = cp.icon[0];
            if (onChart && !tapOk)  // (every check named: a tap on the chart is never dropped without the reason)
                LOG("[vr] handheld GamePad: a touch on the chart at %.0f, %.0f not followed: %s", double(te.u * handheld::kScreenPixelsX),
                    double(te.v * handheld::kScreenPixelsY), !panel ? panelWhy : "the tablet not held (coming out or going back)");
            // the paging arrows: one press, one page (g_hhArrowPress, filter_pad)
            const float pad = 6.0f / float(handheld::kScreenPixelsX);
            g_hhArrowPress = panel && cp.arrows && !onChart && (inside(cp.arrowL, te.u, te.v, pad) || inside(cp.arrowR, te.u, te.v, pad));
            if (g_hhArrowPress)
                LOG("[vr] handheld GamePad: the %s paging arrow pressed: the game sees the press for %d pad reads (one page)",
                    inside(cp.arrowL, te.u, te.v, pad) ? "left" : "right", kArrowReads);
        }
        if (!te.touching && !te.down) g_hhArrowPress = false;
        if (te.up && !open && tapOk) {
            const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - downAt).count();
            const float moved = std::hypot((te.u - downU) * float(handheld::kScreenPixelsX), (te.v - downV) * float(handheld::kScreenPixelsY));
            const int chartNow = chart_copy::selected_chart();
            const bool paged = chartNow != downChart || !panel || std::fabs(cp.icon[0] - downIcon) * float(handheld::kScreenPixelsX) > 3.0f;
            const float pad = 20.0f / float(handheld::kScreenPixelsX);
            const bool onChart = panel && on_chart(te.u, te.v, pad);
            const char* why = !g_hh.held() ? "the tablet not held" : ms > 700.0f ? "held over 0.7 s" : moved > 60.0f ? "moved over 60 pixels"
                              : paged ? "the game paged the charts" : !onChart ? "let go off the chart" : downChart < 0 ? "no chart selected" : nullptr;
            int square = 0, kind = 0;
            aspect::ChartLive live;
            if (!why && !chart_copy::chart_square(downChart, square, kind)) why = "the chart not in the game's chart table";
            if (!why && !aspect::chart_live(live)) why = "the chart's parts not drawn yet";
            if (!why && !chart_copy::compose(downChart, square, live)) why = "no sea square for this chart (not a treasure chart)";
            if (why) {
                LOG("[vr] handheld GamePad: a touch on the chart (%.0f, %.0f to %.0f, %.0f, %.0f ms, moved %.0f px) not taken as a "
                    "tap: %s", double(downU * handheld::kScreenPixelsX), double(downV * handheld::kScreenPixelsY),
                    double(te.u * handheld::kScreenPixelsX), double(te.v * handheld::kScreenPixelsY), double(ms), double(moved), why);
            } else {
                open = true;
                buzz(finger, 0.3f, 0.02f);
                LOG("[vr] handheld GamePad: the chart copy shown (chart %d, kind %d, sea square %d; tapped %.0f ms, moved %.0f px; "
                    "the treasure mark %s at %.0f, %.0f of the chart; its X closes it)", downChart, kind, square, double(ms), double(moved),
                    live.mark ? "shown" : "not shown by the game", double(live.markX), double(live.markY));
            }
        }
        if (te.up) tapOk = false;
        if (closing && !te.touching) closing = false;  // (the closing touch let go)
        closeTouch = closing;
        v.overlay = open;
    }
    // (2026-12-08) no touch reaches the game while the tablet shows the chart copy: the GamePad screen under it (the
    // map screen) is unseen, and a touch there would press it. The X is handled above; g_hhTouching is read only by the
    // pad's touch (filter_pad_controllers)
    g_hhTouching = te.touching && !closeTouch && !v.overlay;
    g_hhU = te.u, g_hhV = te.v;
    v.hover = te.hover, v.touching = te.touching, v.u = te.u, v.v = te.v, v.distance = te.distance;
    v.linkK = kNow;
    v.holding = v.visible ? h : -1;
    // the touching hand's shape for the device's depth (first person: Link's hand is drawn there; True size too, k 1)
    if (firstPersonHands && v.visible && finger >= 0 && in.tracked[finger]) {
        v.proxy = true;
        v.proxySide = finger ? 1 : -1;
        v.proxyFist = g_gripLatch[finger].closed;
    }
    // no swings from the hand holding it, nor from the finger near its screen
    for (int k = 0; k < 2; ++k)
        g_hhNoSwing[k] = g_hh.owns(k) || (k == finger && g_hh.held() && (te.touching || (te.distance < 0.12f && te.distance > -0.06f)));
    // conducting: the song list on the device in front of you while you look down (vr_handheld.h SongStand). In no hand:
    // no touch, no grip taken, and the floating panel (the menu button) as before
    {
        static handheld::SongStand stand;
        const bool on = head && conducting() && !v.visible && !g_menuOpen.load();
        const bool was = stand.shown;
        if (!on) stand.reset();
        else if (stand.update(head->head)) {
            v = {};
            v.visible = v.docked = true;
            v.pose = stand.pose;
            v.scale = hc.scale;
        }
        if (stand.shown != was)
            LOG("[vr] Wind Waker: the song list's tablet %s", stand.shown ? "shown (looking down)" : "hidden");
    }
    handheld::set_view(v);
}
// ---- God Hands (vr_god_hands.h, docs/VR_GOD_HANDS_PLAN.md): the player's translucent hands, only in the boat's Free
// Roam Camera in play. Their own model (copied from Link's hand), placed from each controller's real grip pose alone
// (g_hhRealGrip: before the handheld GamePad turns a holding hand's), never from Link, his arms or the game camera.
// A held grip shows the fist
void update_god_hands(const Config& c) {
    const god_hands::GodHandsConfig gc = god_hands_config(c);
    // on and off: both grips together in the Free Roam Camera in play; off each time it is entered (and left)
    const bool freeRoam = running() && g_view.mode == ViewMode::FreeRoam;
    // (the views the God Hands work in: the Free Roam Camera, and third person, 2026-11-22)
    // (third person off for now, the owner, 2026-11-22: "disable god mod in 3rd person view ... it caused a crash": a
    // headset run crashed in the game's draw right after a grab on Link in third person, captures/crash-20261122-234253.log)
    const bool godView = running() && (g_view.mode == ViewMode::FreeRoam || (kGhThirdPerson && g_view.mode == ViewMode::ThirdPerson));
    {
        static bool freeRoamWas = false;
        static auto last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        const float dt = std::min(std::chrono::duration<float>(now - last).count(), 0.1f);
        last = now;
        // (once: ready before the first turn-on, and before the first pull-out of the tablet in either boat view, whose
        // hands are drawn with it: no freeze when it first comes out, 2026-11-26)
        if ((godView || (running() && boat_view_mode(g_view.mode))) && gc.enabled) ::gfxvk::vr_god_hands_draw::prewarm();
        static ViewMode godModeWas = ViewMode::FirstPerson;
        const bool viewChanged = godView && g_view.mode != godModeWas;  // (from the Free Roam Camera to third person or back)
        godModeWas = g_view.mode;
        if (godView != freeRoamWas || viewChanged) {
            freeRoamWas = godView;
            const bool care = !gh_may_exit();  // (Link in their care: a menu or an event left the view; it comes back on)
            if (g_ghToggle.on && !care) LOG("[vr god hands] off (%s %s)", g_view.mode == ViewMode::ThirdPerson ? "third person" : "the Free Roam Camera", godView ? "entered" : "left");
            g_ghToggle.reset();
            if (godView && care && gc.enabled) {
                g_ghToggle.on = true;
                LOG("[vr god hands] kept on: Link is still in their care (%s)", god_hands::god_state_name(god_hands::GodState(g_ghLifeState.load())));
            } else if (godView && gc.enabled) {
                LOG("[vr god hands] off on entering %s: press both grips together to turn them on",
                    g_view.mode == ViewMode::ThirdPerson ? "third person" : "the Free Roam Camera");
            }
        }
        const bool grips[2] = {g_hhGrip[0].closed, g_hhGrip[1].closed};
        const bool canToggle = godView && gc.enabled && g_input.valid && aspect::gameplay_camera() && !g_menuOpen.load() &&
                               !g_hh.held() &&  // (not while the handheld GamePad is out: its hand's grip is its own)
                               !(g_ghToggle.on && !gh_may_exit());  // (not off while a character is in their care)
        {
            static bool refusedWas = false;
            const bool refused = g_ghToggle.on && !gh_may_exit() && grips[0] && grips[1];
            if (refused && !refusedWas)
                LOG("[vr god hands] not turned off: Link is still in their care (%s); off once he has landed",
                    god_hands::god_state_name(god_hands::GodState(g_ghLifeState.load())));
            refusedWas = refused;
        }
        if (g_ghToggle.update(grips, dt, canToggle)) {
            LOG("[vr god hands] %s with both grips (the Cyclos Hands and Link %s)", g_ghToggle.on ? "on" : "off",
                g_ghToggle.on ? "shown" : "hidden");
            if (c.gamepadHaptics)
                for (int h = 0; h < 2; ++h) session().haptic(h, g_ghToggle.on ? 0.45f : 0.25f, 0.05f);
        }
        if (!gc.enabled) g_ghToggle.on = false;
        g_ghOn = g_ghToggle.on;
        // the zoom: the left trigger in, the right out, while they are on (not a trigger whose hand's grip is closed: a
        // full hand on the grip presses the trigger too, and zoomed the camera mid-grab, 2026-11-22); off, back to 0
        {
            float z = g_ghZoom.load();
            for (int h = 0; h < 2; ++h) {
                if (g_ghOn.load() && godView) g_ghTriggerWait[h] = true;
                else if (g_ghTriggerWait[h].load() && !(g_input.hand[h].trigger > 0.1f)) g_ghTriggerWait[h] = false;
            }
            if (!g_ghOn.load() || !godView) {
                if (z != 0.0f)
                    LOG("[vr god hands] zoom reset (%+.0f units let go): the camera back where it was; the triggers their own "
                        "again (each once let go)", double(z));
                z = 0.0f;
            } else if (g_input.valid && aspect::gameplay_camera() && !g_menuOpen.load()) {
                auto pull = [&](int h) {
                    const float v = g_input.hand[h].trigger;
                    if (g_hhGrip[h].closed || !std::isfinite(v) || !(v > kGhZoomDeadZone)) return 0.0f;
                    return (std::min(v, 1.0f) - kGhZoomDeadZone) / (1.0f - kGhZoomDeadZone);
                };
                const float before = z;
                z = std::clamp(z + (pull(1) - pull(0)) * kGhZoomPerSecond * dt, g_ghZoomMin.load(), g_ghZoomMax.load());
                static bool moving = false;
                const bool now = z != before;
                if (now != moving && !now)
                    LOG("[vr god hands] zoomed to %+.0f units (%s)", double(z), g_view.mode == ViewMode::ThirdPerson
                                                                                      ? "third person" : "the Free Roam Camera");
                moving = now;
            }
            g_ghZoom = z;
        }
        // Link hidden with them: in the Free Roam Camera in play, the God Hands allowed but off (never while he is in a
        // hand or just thrown from one: g_ghLinkSession)
        const bool hide = freeRoam && aspect::gameplay_camera() && gc.enabled && !g_ghToggle.on && !g_ghLinkSession.load();
        if (hide != g_ghLinkHidden.load()) {
            g_ghLinkHidden = hide;
            LOG("[vr god hands] Link %s in the Free Roam Camera", hide ? "hidden" : "shown");
        }
    }
    god_hands::View v;
    // (shown for the tablet too: handheld::hands_for_tablet; drawn only, the toggle stays off, so they take nothing)
    // (both boat views, the King of Red Lions' too: drawn for the tablet only there, the toggle never on)
    const bool forTablet = handheld::hands_for_tablet(running() && boat_view_mode(g_view.mode) && aspect::gameplay_camera(),
                                                      g_ghToggle.on, g_hh.phase());
    v.visible = gc.enabled && (g_ghToggle.on || forTablet) && running() && g_input.valid && (godView || forTablet) &&
                aspect::gameplay_camera() && !g_menuOpen.load();
    v.opacity = gc.opacity;
    v.scale = god_hands::model_scale(gc);
    if (v.visible)
        for (int h = 0; h < 2; ++h) {
            v.shown[h] = g_input.hand[h].active;
            v.pose[h] = god_hands::hand_pose(g_hhRealGrip[h], h ? 1 : -1, gc);
            v.fist[h] = g_hhGrip[h].closed;
        }
    static bool was = false;
    if (v.visible != was) {
        was = v.visible;
        LOG("[vr god hands] %s", v.visible ? (forTablet ? (g_view.mode == ViewMode::Neck ? "shown for the tablet (the King of Red Lions' view)"
                                                                                        : "shown for the tablet (the Free Roam Camera)")
                                                        : "shown (the Free Roam Camera, turned on)")
                                           : "hidden");
        if (!v.visible) god_hands_reset("the Cyclos Hands are hidden: the view changed, a menu or an event");
    }
    god_hands::set_view(v);
}

void update_laser(const Config& c, const xr::Views* head);  // (the aiming laser, below)
// a partner controlled (the Command Melody): the play's player 0 not Link (mPlayerInfo[0].mpPlayer, mpPlayerPtr[0])
static bool command_mode() {
    const uint32_t pl = play();
    const uint32_t player = pl ? ld32(pl + GI(0x5B2C)) : 0, link = pl ? ld32(pl + GI(0x5B34)) : 0;
    return player && link && player != link;
}
static void filter_pad_controllers(input::PadState& s) {
    GameWorkTimer workTimer(GameWork::Pad);  // (docs/VR_PERFORMANCE.md: the VR work on the game thread)
    // the GamePad's menu state (item, pause, map, bag menus) decides when its screen shows in the headset
    gfx::display_vr_wants_gamepad_state(running());
    if (!running()) {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_wheelShown) {
            g_wheel.reset();
            hide_wheel(Config{});
        }
        handheld_off("VR is not running");
        god_hands::set_view({});
        test_hammer(interp::logic_steps());  // (test aid)
        hammer_press(s, interp::logic_steps());
        return;
    }
    const Config c = config();
    std::lock_guard<std::mutex> lock(g_mutex);
    sync_input_locked(c);
    g_padReadAt = std::chrono::steady_clock::now();
    {
        // input diagnostics: a summary every 10 s, and each change of the actions held
        static auto since = std::chrono::steady_clock::now();
        static uint64_t reads = 0, valid = 0;
        static uint32_t lastHeld = ~0u;
        ++reads;
        valid += g_input.valid;
        if (g_input.valid && g_input.held != lastHeld) {
            LOG("[vr] input: actions held %04X", unsigned(g_input.held));
            lastHeld = g_input.held;
        }
        if (std::chrono::steady_clock::now() - since > std::chrono::seconds(10)) {
            LOG("[vr] input: %llu pad reads, %llu with controller input; hands %s/%s, sticks %.2f,%.2f / %.2f,%.2f; "
                "poses held through tracking gaps %u / %u reads, lost %u / %u times",
                (unsigned long long)reads, (unsigned long long)valid, g_input.hand[0].active ? "tracked" : "-",
                g_input.hand[1].active ? "tracked" : "-", double(g_input.hand[0].stickX), double(g_input.hand[0].stickY),
                double(g_input.hand[1].stickX), double(g_input.hand[1].stickY), g_trackHeld[0], g_trackHeld[1],
                g_trackLost[0], g_trackLost[1]);
            g_trackHeld[0] = g_trackHeld[1] = g_trackLost[0] = g_trackLost[1] = 0;
            LOG("[vr] input: grips at most %.2f / %.2f (a hand closes above 0.60)", double(g_gripMax[0]), double(g_gripMax[1]));
            LOG("[vr] tracking: head at most %.2f m from the view's anchor; hands beyond Link's reach %u / %u times (at "
                "most %.0f / %.0f units); positions only estimated by the runtime %u / %u reads; %u re-anchors after events",
                double(g_maxLean), g_outOfReach[0], g_outOfReach[1], double(g_maxOutOfReach[0]), double(g_maxOutOfReach[1]),
                g_estimatedReads[0], g_estimatedReads[1], g_reanchors);
            {
                const HeadStats hs = g_head.take_stats();
                if (hs.walks)
                    LOG("[vr] body under the head: %u standing steps moved, %u not all taken (%.0f of %.0f units), %u on "
                        "moving ground; views held at his back %u times", hs.walks, hs.shortWalks, double(hs.taken),
                        double(hs.wanted), hs.carriedWalks, hs.backHeld);
                if (hs.floorHeld)
                    LOG("[vr] view held above the ground Link stands on %u times (the head tracked lower than his feet)",
                        hs.floorHeld);
            }
            g_maxLean = 0;
            g_outOfReach[0] = g_outOfReach[1] = g_estimatedReads[0] = g_estimatedReads[1] = g_reanchors = 0;
            g_maxOutOfReach[0] = g_maxOutOfReach[1] = 0;
            g_gripMax[0] = g_gripMax[1] = 0;
            if (g_heldPlaced) LOG("[vr] held: placed in %u draws in 10 s", g_heldPlaced);
            g_heldPlaced = 0;
            // a picked-up weapon: passes it was placed from the hand as drawn in that pass, from the pass before's hand
            // (drawn before the body), or not (frame_correct)
            if (g_lockPlaced.fresh + g_lockPlaced.carried + g_lockPlaced.none)
                LOG("[vr] sword and shield: from the drawn hand %d passes, from the last pass's carried on %d, not placed %d (10 s)",
                    g_lockPlaced.fresh, g_lockPlaced.carried, g_lockPlaced.none);
            g_lockPlaced = {};
            if (g_frameHandFar)
                LOG("[vr] hands every frame: %d hand-passes not re-aimed (the controller %.0f units from the blend at most, "
                    "over %.0f: taken for a cut) (10 s)", g_frameHandFar, double(g_frameHandFarMax), double(kFrameHandCut));
            g_frameHandFar = 0;
            g_frameHandFarMax = 0;
            if (g_weaponPlaced.fresh + g_weaponPlaced.stale + g_weaponPlaced.none)
                LOG("[vr] held weapon: in the drawn hand %d passes, from the last pass's hand %d, not placed %d (10 s)",
                    g_weaponPlaced.fresh, g_weaponPlaced.stale, g_weaponPlaced.none);
            g_weaponPlaced = {};
            since = std::chrono::steady_clock::now();
            reads = valid = 0;
        }
    }
    if (!g_input.valid) {
        handheld_off("no controller input");
        god_hands::set_view({});
        if (g_wheel.phase() != WheelPhase::Idle) {
            if (g_wheel.open()) LOG("[vr] item wheel: closed without a choice (no controller input)");
            g_wheel.reset();
            hide_wheel(c);
        }
        return;
    }
    const Bindings binds = bindings();
    const auto now = std::chrono::steady_clock::now();
    static std::chrono::steady_clock::time_point last = now;
    // the pad is read several times a frame: turning and the gesture use the time since the last read
    const float dt = std::min(std::chrono::duration<float>(now - last).count(), 0.1f);
    last = now;
    const auto& left = g_input.hand[0];
    const auto& right = g_input.hand[1];
    // recentre: both stick clicks held (consumed: the game never sees the combination)
    const bool mainClick = g_input.held & (1u << int(Action::MainStickClick));
    const bool offClick = g_input.held & (1u << int(Action::OffStickClick));
    if (g_gesture.update(mainClick, offClick, dt)) g_head.request_recenter();
    // the camera view: a short click of the physical right stick (not part of the recentre gesture) toggles first
    // and third person in normal play; the click itself reaches the game as nothing
    {
        const bool toggled = g_viewToggle.update(right.stickClick, left.stickClick, dt);
        // not while the stick is pushed (a click while turning or moving was the third-person view by accident, seen in
        // the headset while climbing) and not while climbing (ladders, ledges, walls)
        const bool pushed = std::sqrt(right.stickX * right.stickX + right.stickY * right.stickY) > 0.5f;
        const bool climbing = g_link.link && g_link.valid && rig_follows_link_proc(ld32(g_link.link + kCurProc));
        const bool ghCare = (g_view.mode == ViewMode::FreeRoam || g_view.mode == ViewMode::ThirdPerson) && !gh_may_exit();  // (God Mode kept until he lands)
        const bool allowed = aspect::gameplay_camera() && !subject_zoom_view() && !gfx::display_gamepad_menu_open() &&
                             !pushed && !climbing && !ghCare;
        if (toggled && ghCare) LOG("[vr] view: the right stick's click ignored (Link is in the Cyclos Hands' care until he lands)");
        if (toggled && !allowed && (pushed || climbing))
            LOG("[vr] view: the right stick's click ignored (%s)", climbing ? "climbing" : "the stick pushed");
        if (toggled && allowed && !g_wheelClickUsed && !g_wheel.consumes_stick()) {
            // first and third person; while sailing on the Great Sea, then the boat's three views (vr_sail_view.h)
            const SailState sail = sail_state();
            const bool sailing = sailing_eligible(sail);
            if (sail.riding && !sailing && g_view.mode == ViewMode::ThirdPerson)
                LOG("[vr] view: the boat's views are not offered (%s)", sail_blocker(sail));
            g_view.click(sailing);
            g_budView.cancel();  // (a Baba Bud's switch back is the player's now)
            g_head.end_game_camera();  // third person looks around from where the head looks now
            g_swing = decltype(g_swing){};  // no swing measured across the switch (the hand moved meanwhile)
            view_mode_changed(g_view.mode == ViewMode::ThirdPerson ? "(the game's camera, Link's head shown)" : nullptr);
        } else {
            end_boat_view_unless_sailing();
        }
        if (!right.stickClick) g_wheelClickUsed = false;
    }
    // a Baba Bud (vr_bud_view.h, docs/VR_CONTROLS.md "Baba Buds"): from first person, third person while Link drops in
    // and is shot out; first person again when he glides on the Deku Leaf or lands. First person comes back as after an
    // event: the view anchored at the head, facing his way (head_in_game, "first person again")
    {
        const uint32_t l = g_link.link;
        const uint32_t proc = l && g_link.valid ? ld32(l + kCurProc) : 0;
        const bool eligible = l && g_link.valid && aspect::gameplay_camera() && !sailing_eligible(sail_state());
        switch (g_budView.step(proc, !g_thirdPerson.load(), eligible)) {
        case BudSwitch::ToThird:
            g_view.mode = ViewMode::ThirdPerson;
            g_head.end_game_camera();
            g_swing = decltype(g_swing){};
            view_mode_changed("(a Baba Bud: the game's camera until Link glides or lands)");
            LOG("[vr] Baba Bud: third person (action 0x%X)", proc);
            break;
        case BudSwitch::ToFirst:
            g_view.mode = ViewMode::FirstPerson;
            g_swing = decltype(g_swing){};
            view_mode_changed("(after a Baba Bud)");
            LOG("[vr] Baba Bud: first person again (action 0x%X: %s)", proc,
                proc == 0x93 ? "gliding on the Deku Leaf" : proc == kProcVomitLand || proc == 0x25 ? "landed"
                : proc == 0x26 ? "landed hard (LAND_DAMAGE)" : "out of it");
            break;
        case BudSwitch::None: break;
        }
    }
    // the boat's boomerang caught: taken out again, so it can be thrown again as on land (vr_sail_view.h
    // BoatBoomerangCatch), its item button pressed as the item wheel's choice is (g_wheelPress*). First person only
    {
        static BoatBoomerangCatch catcher;
        const uint32_t l = g_link.link;
        const bool firstOnBoat = l && g_link.valid && !g_thirdPerson.load() && aspect::gameplay_camera() &&
                                 (ld32(play() + kPlayPlayerStatus0) & kShipRide);
        if (!firstOnBoat) {
            catcher = {};
        } else if (catcher.step(ld32(l + kCurProc), ld16(l + 0x69B0))) {
            uint8_t items[3];
            for (int i = 0; i < 3; ++i) items[i] = ld8(play() + kPlaySelectItems + i);
            const int b = item_button(items, uint8_t(kItemBoomerang));
            if (b >= 0 && b <= 2) {
                const uint64_t st = interp::logic_steps();
                g_wheelPressFrom = st + 1;
                g_wheelPressTo = st + 3;
                g_wheelPressBit = b == 0 ? pad::kX : b == 1 ? pad::kY : pad::kR;
                LOG("[vr] boomerang: caught on the boat, taken out again (its button %c)", "XYR"[b]);
            }
        }
    }
    // a weapon taken out in one of the boat's views (the bow, the hookshot, the boomerang: vr_sail_view.h
    // boat_view_to_first_person): first person at once, where the motion controls aim and use it. As after a Baba Bud:
    // the view anchored at the head, facing his way
    if (const uint32_t l = g_link.link; l && g_link.valid && boat_view_to_first_person(g_view.mode, ld32(l + kCurProc))) {
        const uint32_t proc = ld32(l + kCurProc);
        g_view.mode = ViewMode::FirstPerson;
        g_swing = decltype(g_swing){};
        view_mode_changed(proc == kProcShipBow ? "(the bow taken out on the boat)"
                          : proc == kProcShipHookshot ? "(the hookshot taken out on the boat)"
                                                      : "(the boomerang taken out on the boat)");
    }
    // the head's pose this read (the item wheel, movement's forward)
    xr::Views head;
    const bool haveHead = game_views(display_time(), head);
    // the item wheel: while it is open it has the right stick and the off hand's buttons (nothing is used by accident
    // while choosing)
    const bool wheel = update_item_wheel(c, haveHead ? &head : nullptr, dt);
    update_wrist_hud(c, haveHead ? &head : nullptr);
    update_handheld(c, haveHead ? &head : nullptr, dt);
    update_god_hands(c);
    // (the passes set it each frame, g_laserPassAt; here only when no pass has for a moment: no first-person view drawn)
    if (std::chrono::steady_clock::now() - g_laserPassAt > std::chrono::milliseconds(100))
        update_laser(c, haveHead ? &head : nullptr);
    uint32_t held = g_input.held;
    // a grip the tablet claimed (g_hhGripClaim): not its own binding (R on the sword hand's) until let go
    for (int h = 0; h < 2; ++h)
        if (g_hhGripClaim[h]) held &= ~(1u << int(h == dominant_side(c) ? Action::MainGrip : Action::OffGrip));
    // a grip that lifted something (g_liftGripClaim): not its own binding until let go
    for (int h = 0; h < 2; ++h) {
        if (g_liftGripClaim[h] && !g_gripLatch[h].closed) g_liftGripClaim[h] = false;
        if (g_liftGripClaim[h]) held &= ~(1u << int(h == dominant_side(c) ? Action::MainGrip : Action::OffGrip));
    }
    // the boat's controls (vr_sail_view.h boat_controls, docs/VR_CONTROLS.md "On the boat"): only while Link rides it
    const SailState boatState = sail_state();
    const bool boatCtl = boat_controls(boatState);
    // the right grip held on the boat, or in third person in normal play (since 2026-11-10; the left before: the left
    // guards in third person): the left stick is the D-pad (left_grip_dpad, dpad_grip_side, boat_dpad), and does not
    // steer or move Link meanwhile. Its own binding (R) is not given there
    const bool thirdPlay = aspect::gameplay_camera() && !gfx::display_gamepad_menu_open() && !subject_zoom_view() &&
                           !conducting();
    // (a Baba Bud's third person, switched from first person for the jump: the grips stay first person's, the right
    // grip R, the item on it. 2026-12-06, a player's video in the Wind Temple: shot out of a bud, the right grip pressed
    // for the Deku Leaf on R did nothing; the log showed the presses, taken there as the third-person D-pad's grip)
    const bool budThird = g_budView.active && g_thirdPerson.load();
    const bool gripDpad = left_grip_dpad(boatCtl, g_thirdPerson.load() && !budThird, thirdPlay);
    const int dpadSide = dpad_grip_side(boatCtl);
    const bool ghHolding = [] { std::lock_guard<std::mutex> lock(g_ghMu); return g_ghGrab.held; }();
    // (not while the God Hands are on in the Free Roam Camera: their grips take and hold, and the D-pad's buttons pressed
    // with them opened menus mid-grab, the headset, 2026-11-22: "the boat's views end: a menu" twice)
    // (and third person: "the God hand control over rides the players controls for the Dpad only", 2026-11-22)
    const bool ghOnNow = g_ghOn.load() && (g_view.mode == ViewMode::FreeRoam || (kGhThirdPerson && g_view.mode == ViewMode::ThirdPerson));
    const bool boatDpad = gripDpad && g_gripLatch[dpadSide].closed && !ghHolding && !ghOnNow;
    {
        static bool loggedGh = false;
        if (gripDpad && g_gripLatch[dpadSide].closed && ghOnNow && !loggedGh) {
            loggedGh = true;
            LOG("[vr] boat: the grip D-pad is off while the Cyclos Hands are on (their grips take and hold)");
        }
    }
    if (boatCtl) held &= ~(1u << int(c.leftHanded ? Action::OffGrip : Action::MainGrip));  // (the right grip: the boat's D-pad)
    // On the boat the left grip is a D-pad too, with the right stick (asked for, 2026-11-10: "let left grip toggle dpad
    // too then, but make it left grip + rstick dpad"; it had been R for a moment, the right trigger being R in third
    // person): held, the right stick pushed presses D-pad up, down, left or right, and the camera does not move
    // meanwhile (the stick is taken off for this read). Not with the hand at its shoulder (the item wheel's reach) or
    // the wheel up
    {
        static BoatDpad rWas = BoatDpad::None;
        bool atShoulder = false;
        if (haveHead && left.active) {
            const Vec3 rel = rotate(conjugate(yaw_quat(g_bodyYaw)), left.grip.position - head.head.position);
            atShoulder = length(rel - Vec3{-0.15f, -0.08f, 0.12f}) < 0.25f;
        }
        // (2026-11-20, a player's video, "Bow plus Analog takes Cannon Out": on the boat, the bow out, the left grip
        // held to draw the string and the right stick pushed left or right to turn took out the cannon or the grappling
        // hook, and the view did not turn) not while the bow is in his hand: the left grip is its string there, and the
        // right stick turns. The right grip's D-pad (with the left stick) stays
        const bool bowOut = g_link.link && g_link.valid && bow_in_hand(game_item(g_link.link));
        // (nor with the God Hands on: their grips are theirs alone, every grip D-pad off, the owner, 2026-11-22)
        const bool on = boatCtl && g_gripLatch[0].closed && !atShoulder && !g_wheel.consumes_stick() && !bowOut && !ghHolding &&
                        !ghOnNow;
        BoatDpad d = BoatDpad::None;
        if (on) {
            d = boat_dpad(right.stickX, right.stickY);
            s.buttons |= d == BoatDpad::Up ? pad::kUp : d == BoatDpad::Down ? pad::kDown : d == BoatDpad::Left ? pad::kLeft
                         : d == BoatDpad::Right ? pad::kRight : 0u;
            g_input.hand[1].stickX = g_input.hand[1].stickY = 0;  // (the camera keeps still)
        }
        if (d != rWas) {
            static const char* const names[] = {"none", "up", "down", "left", "right"};
            LOG("[vr] boat: the left grip held, the right stick is the D-pad: %s", names[int(d)]);
            rWas = d;
        }
    }
    if (boatDpad) {
        static BoatDpad was = BoatDpad::None;
        const BoatDpad d = boat_dpad(left.stickX, left.stickY);
        s.buttons |= d == BoatDpad::Up ? pad::kUp : d == BoatDpad::Down ? pad::kDown : d == BoatDpad::Left ? pad::kLeft
                     : d == BoatDpad::Right ? pad::kRight : 0u;
        if (d != was) {
            static const char* const names[] = {"none", "up", "down", "left", "right"};
            LOG("[vr] %s: the %s grip held, the left stick is the D-pad: %s", boatCtl ? "boat" : "third person",
                dpadSide ? "right" : "left", names[int(d)]);
            was = d;
        }
    }
    if (wheel)
        held &= ~((1u << int(Action::OffPrimary)) | (1u << int(Action::OffSecondary)) | (1u << int(Action::RightStickDown)) |
                  (1u << int(Action::MainTrigger)));
    if (g_gesture.holding()) held &= ~((1u << int(Action::MainStickClick)) | (1u << int(Action::OffStickClick)));
    held &= ~(1u << int(c.leftHanded ? Action::OffStickClick : Action::MainStickClick));  // the right click: the view
    // third person: the grips are the D-pad's and the block's, not their own bindings (first person is unchanged).
    // On foot (since 2026-11-10, asked for): the right grip is the D-pad (held, the left stick picks; outside play, an
    // event or a menu, the right grip alone is D-pad up, the Wind Waker), the left grip held is the game's block, ZR
    // (Link crouches behind the shield, as the original game's R). On the boat the right grip is the D-pad too
    if (budThird) {
        static bool budGripWas = false;
        const bool budGrip = (held & (1u << int(Action::MainGrip))) != 0;
        if (budGrip != budGripWas)
            LOG("[vr] Baba Bud: the right grip %s", budGrip ? "held: R (the item on R, as in first person)" : "let go");
        budGripWas = budGrip;
    } else if (g_thirdPerson.load()) {
        const Action leftGrip = c.leftHanded ? Action::MainGrip : Action::OffGrip;
        const Action rightGrip = c.leftHanded ? Action::OffGrip : Action::MainGrip;
        held &= ~(1u << int(leftGrip));
        held &= ~(1u << int(rightGrip));  // (the right grip: the D-pad, on foot and on the boat)
        // (the God Hands on: the grips are theirs alone. The headset, 2026-11-22: "I saw a shield appear in the god
        // hands hand": the left grip that took Link was also the block, ZR, and Link raised his own shield in the hand;
        // the right grip alone was D-pad up, the Wind Waker)
        if (g_gripLatch[dpadSide].closed && !gripDpad && !ghOnNow) s.buttons |= pad::kUp;
        static bool guardWas = false;
        const bool guard = left_grip_guards(boatCtl, true, thirdPlay) && g_gripLatch[0].closed && !ghOnNow;
        if (guard) s.buttons |= pad::kZR;
        if (guard != guardWas) LOG("[vr] third person: the left grip %s", guard ? "held: the block (ZR held)" : "let go: the block ends");
        guardWas = guard;
    }
    // first person on a rope (asked for, 2026-11-14: "L1 works to readjust on the rope in 3rd person but L1 is inactive and
    // does nothing to stop and adjust in first person"): the left grip held is the game's R action button (ZR,
    // spActionButton: procRopeSwing slows the swing to a stop while it is held), as it is in third person. Only while
    // Link holds a rope (ROPE_READY 0x77 .. ROPE_UP_HANG 0x7F); elsewhere in first person the grip closes his hand and
    // blocks only with the shield raised, as before. His hand still closes
    if (!g_thirdPerson.load() && g_link.valid && g_link.link) {
        const uint32_t proc = ld32(g_link.link + kCurProc);
        const bool rope = proc >= 0x77 && proc <= 0x7F;
        const bool ropeGrip = rope && g_gripLatch[0].closed;
        if (ropeGrip) s.buttons |= pad::kZR;
        static bool ropeGripWas = false;
        if (ropeGrip != ropeGripWas)
            LOG("[vr] first person: the left grip on the rope %s", ropeGrip ? "held: the action button (ZR held)" : "let go");
        ropeGripWas = ropeGrip;
    }
    // the Free Roam Camera (sailing only: vr_sail_view.h): the triggers zoom it and the right stick slides it, so the game
    // gets neither trigger's button nor the stick's crouch there; everywhere else they are as before
    if (g_view.mode == ViewMode::FreeRoam)
        held &= ~((1u << int(Action::MainTrigger)) | (1u << int(Action::OffTrigger)) | (1u << int(Action::RightStickDown)));
    // third person: the right trigger is R, the item on R (asked for, 2026-11-10: "make R trigger the item button on 3rd
    // person"; the right grip that was R is the D-pad there now). Not with the bow out (either trigger draws and shoots
    // it, triggers_fire_bow, below) nor in the Free Roam Camera (its zoom: the bits are taken off just above)
    if (g_thirdPerson.load() && ghOnNow)  // (the God Hands on: the triggers are their zoom, update_god_hands)
        held &= ~((1u << int(Action::MainTrigger)) | (1u << int(Action::OffTrigger)));
    for (int h = 0; h < 2; ++h)  // (off again: each trigger its old mapping once let go)
        if (g_ghTriggerWait[h].load())
            held &= ~(1u << int(h == dominant_side(c) ? Action::MainTrigger : Action::OffTrigger));
    if (g_thirdPerson.load() && !ghOnNow) {
        const uint32_t rightTrigger = 1u << int(c.leftHanded ? Action::OffTrigger : Action::MainTrigger);
        const uint32_t lk = g_link.link;
        const bool bowOut = lk && g_link.valid && bow_in_hand(game_item(lk));
        static bool rWas = false;
        const bool r = !bowOut && (held & rightTrigger) != 0;
        if (r) {
            s.buttons |= pad::kR;
            held &= ~rightTrigger;
        }
        if (r != rWas) LOG("[vr] third person: the right trigger %s", r ? "held: R (the item on R)" : "let go");
        rWas = r;
    }
    // the left stick's click opens the VR menu (docs/VR_MENU.md), paused; the game does not get it
    {
        const uint32_t leftClick = 1u << int(c.leftHanded ? Action::MainStickClick : Action::OffStickClick);
        const bool down = (held & leftClick) != 0;
        held &= ~leftClick;
        // (asked for here, opened at the next pass's start: menu_pause_pass. This read holds the input's lock, which
        // opening the overlay takes as well: opening it here froze the game)
        if (down && !g_menuClickHeld && !g_menuOpen.load()) g_menuRequest = true;
        g_menuClickHeld = down;
    }
    // command mode (a partner controlled: Medli, Makar, a stone head): the sword hand's trigger and the right stick down
    // are ZR, the game's Return, which leaves Medli holding her harp up (asked for, 2026-11-30; until then only B returned,
    // and B puts the harp away: logic_step_starting). The stick's down is no one else's there (it only turns the view). A
    // press begun before command mode does not return
    {
        constexpr uint32_t kReturn = (1u << int(Action::MainTrigger)) | (1u << int(Action::RightStickDown));
        static CommandReturn ret;
        const bool command = command_mode() && !ld8(play() + 0x5292) && !gfx::display_gamepad_menu_open();
        if (ret.update(command, (g_input.held & kReturn) != 0)) s.buttons |= pad::kZR;
        if (command) held &= ~kReturn;  // (not their own bindings too)
    }
    // crouch on the right stick down only in normal play: not while the right stick aims an item (bow, hookshot,
    // ...), looks through the telescope, or a GamePad menu is open (the stick does other things there)
    {
        const uint32_t l = g_link.link;
        const bool aimingItem = l && mods::camera_mouse::aiming_item(ld32(l + kCurProc));
        // (2026-11-20, an audit asked for: "the fire, ice and light arrows need the same aiming as the normal arrows")
        // the bow aimed: ZR is the game's Swap Modes there, not a crouch (daPy_lk_c's bow: spActionTrigger, the game's
        // R, which this port has on ZR, changes the arrow on the bow to fire, ice or light: daArrow_c::changeArrowType).
        // It was taken off with every aimed item, so first person could not change arrows (third person has ZR on the
        // left grip). With the bow it stays
        const bool bowAimed = aimingItem && g_link.valid && bow_in_hand(ld16(l + 0x69B0)) && !g_thirdPerson.load();
        // (2026-11-20, a player's video: "With the Deku Leave out pressing down on right analog takes out the shield")
        // holding the Deku Leaf in first person, ZR (right stick down) is the game's guard: Link raised the shield with
        // the leaf in his hands. Not given with the leaf out
        const bool leafOut = l && g_link.valid && !g_thirdPerson.load() && ld16(l + 0x69B0) == kItemDekuLeaf;
        // (on the boat the right stick is the camera's, never ZR: the hop is A there, boat_controls; asked for, 2026-11-06)
        // (2026-11-26, the owner's log: on the boat in first person the arrows could not be changed) except with the bow
        // aimed there (SHIP_BOW 0x8D), as on land: the game's boat bow (0243333C) runs the same arrow code as the land's
        // (023EB208: Link's trigger flag +0x690D bit 0x40, the game's R, changes the type, 0205578C), so ZR is Swap
        // Modes on the boat too. The stick's turn is unchanged (its sideways push), and the boat's grip D-pads are off
        // with the bow out already
        if ((aimingItem && !bowAimed) || leafOut || subject_zoom_view() || !aspect::gameplay_camera() ||
            gfx::display_gamepad_menu_open() || conducting() || (boatCtl && !bowAimed))  // (conducting: the right stick is the Wind Waker's beat)
            held &= ~(1u << int(Action::RightStickDown));
        static bool swapWas = false;
        const bool swap = bowAimed && (held & (1u << int(Action::RightStickDown))) != 0;
        if (swap && !swapWas) LOG("[vr] bow: right stick down: Swap Modes (ZR: the arrow type)");
        swapWas = swap;
    }
    // VR archery (vr_bow.h): the off hand at the bow puts the arrow on (the game's bow button held: it draws the
    // string), either trigger shoots it (the button let go). The triggers' own buttons (A leaves the aim, ZL locks on)
    // are not given meanwhile
    {
        const uint32_t l = g_link.link;
        const uint32_t mainBit = 1u << int(Action::MainTrigger), offBit = 1u << int(Action::OffTrigger);
        const int bowSide = 1, stringSide = 0;  // the bow in the right hand either way (vr_sword.h fixed_item_side)
        BowInput bi;
        // (2026-11-14, a player's report and log: after a hit or a roll the bow stayed in Link's hand, he stood or walked
        // (actions 4, 6 after the damage reaction 0x68/0x69) and the string could not be taken for over a minute: it was
        // only looked for in the game's aim (0x94), which the hit had left, and only a string on the bow presses the
        // button that raises it again. The rule asked for: "if the player can see the bow and its in his hand he should
        // be able to pull the string and fire as he pleases".) The string is looked for whenever the bow is in his hand
        // in first person; out of the aim its button raises it again (tapped until the game aims: g_bowRaise below)
        const bool bowAimNow = l && mods::camera_mouse::aiming_item(ld32(l + kCurProc));
        bi.aiming = l && g_link.valid && !g_thirdPerson.load() && aspect::gameplay_camera() && g_input.valid &&
                    bow_in_hand(ld16(l + 0x69B0));
        g_bowRaise = bi.aiming && !bowAimNow;
        bi.mainTrigger = (held & mainBit) != 0;
        bi.offTrigger = (held & offBit) != 0;
        bi.stringGrip = g_gripLatch[stringSide].closed;  // (the arrow hand's grip takes the string, its release shoots)
        if (g_input.hand[bowSide].active && g_input.hand[stringSide].active)  // (the draw from the controllers themselves)
            bi.pull = length(g_input.hand[bowSide].grip.position - g_input.hand[stringSide].grip.position);
        bi.dt = dt;
        // (the triggers shoot: their own buttons, A leaving the aim and ZL's lock-on, not given meanwhile; with the bow
        // only in his hand, out of the aim and the string not drawn, they keep their own uses)
        if (bi.aiming && (bowAimNow || g_bowOnBow)) held &= ~(mainBit | offBit);
        // (2026-11-20, asked for: "use R-trigger as well for swap mode") with no arrow on the bow, the triggers shoot
        // nothing: there the right controller's trigger is ZR, the game's Swap Modes, which sets the next arrow's type
        // (daArrow_c::changeArrowTypeNotReady: normal, fire, ice, light). With an arrow on it shoots, as before; right
        // stick down changes the arrow on the bow then
        {
            const bool rightTrigger = c.leftHanded ? bi.offTrigger : bi.mainTrigger;
            const bool swap = bi.aiming && bowAimNow && !g_bowOnBow && rightTrigger;
            if (swap) s.buttons |= pad::kZR;
            static bool swapWas = false;
            if (swap && !swapWas) LOG("[vr] bow: the right trigger, no arrow on the bow: Swap Modes (ZR: the next arrow's type)");
            swapWas = swap;
        }
        // the hands: the nearer pair of the drawn ones (Link's posed hand joints, metres) and the controllers (his arms
        // are shorter and reach-clamped: his hands meet before yours, measured 41 to 76 cm apart in the headset)
        bi.bowHand = g_input.hand[bowSide].grip.position;
        bi.stringHand = g_input.hand[stringSide].grip.position;
        if (!g_input.hand[bowSide].active || !g_input.hand[stringSide].active) bi.stringHand = bi.bowHand + Vec3{9, 9, 9};
        if (bi.aiming) {
            uint16_t n = 0;
            const uint32_t body = matrices_of(ld32(l + kBodyModel), n);
            if (body && n > 12 && world_scale() > 1.0f) {
                const float k = 1.0f / world_scale();
                const Vec3 bow = read_joint(body, kArmJoints[g_jointSet[bowSide]][2]).pos * k,
                           str = read_joint(body, kArmJoints[g_jointSet[stringSide]][2]).pos * k;
                if (finite(bow) && finite(str) && length(bow - str) < length(bi.bowHand - bi.stringHand)) {
                    bi.bowHand = bow;
                    bi.stringHand = str;
                }
            }
        }
        const BowOutput bo = g_bow.update(bi);
        g_bowOnBow = bo.onBow;
        // (2026-11-14, a crash in the game's object draw right after "arrow 47C3F4C4 dropped ... (direction 0.40 0.55
        // 0.73)", the direction of a drop asked for before the bow was put away: the game gives each new arrow the same
        // address, and the old drop request and aim line were never cleared, so a new arrow was made to fall and its
        // speed written on after the game removed it) cleared at each new arrow on the bow and while the bow is not
        // in his hand
        if (bo.nocked || !(l && g_link.valid && bow_in_hand(ld16(l + 0x69B0)))) {
            std::lock_guard<std::mutex> lock(g_bowLineMutex);
            if (g_bowDropArrow || g_bowLine.valid || g_arrowFall.arrow) {
                if (!bo.nocked)
                    LOG("[vr] bow: put away: the arrow line, a drop asked for and a falling arrow cleared");
                g_bowDropArrow = 0;
                g_bowLine.valid = false;
                if (!bo.nocked) g_arrowFall = {};
            }
        }
        // (the line stays past the shot: the arrow flies along it at its own next step, arrow_kept)
        if (bo.nocked) {
            session().haptic(bowSide, c.hapticStrength * 0.5f, 0.03f);
            session().haptic(stringSide, c.hapticStrength * 0.5f, 0.03f);
            LOG("[vr] bow: the arrow on the bow (hands %.2f m apart)", double(length(bi.bowHand - bi.stringHand)));
        }
        if (bo.drop) {  // (arrow_kept shoots it straight down at its shot: it falls from the bow)
            std::lock_guard<std::mutex> lock(g_bowLineMutex);
            g_bowDropArrow = g_bowLine.arrow;
        }
        if (bo.fire) {
            session().haptic(bi.offTrigger && !bi.mainTrigger ? stringSide : bowSide, c.hapticStrength, 0.06f);
            LOG("[vr] bow: shot (%s) at step %llu",
                bi.mainTrigger ? "the sword hand's trigger" : bi.offTrigger ? "the off hand's trigger"
                : bo.drop ? "let go before drawn back: dropped" : "the string let go",
                (unsigned long long)interp::logic_steps());
        }
    }
    // Bombs in the hand (docs/VR_HELD_ITEMS.md, "Bombs in the hand"): a bomb Link carries is held in the sword hand
    // (link_executed places it there each step), and letting go of that hand's grip after squeezing it throws it,
    // with the hand's own motion (the bomb's button pressed for the game's throw, its speed then set from the hand's
    // velocity: link_executed). The hand's velocity is taken over the last kThrowWindow seconds of its places
    {
        const uint32_t l = g_link.link;
        const int d = dominant_side(c);
        const xr::HandState& hd = g_input.hand[d];
        g_handClock += dt > 0 && dt < 1.0f ? dt : 0.0f;
        if (g_input.valid && hd.active) {
            g_handTrail[g_handTrailN % kHandTrail] = {hd.grip.position, g_handClock};
            ++g_handTrailN;
        }
        Vec3 vel{};
        if (g_handTrailN >= 2) {
            const HandSample& now = g_handTrail[(g_handTrailN - 1) % kHandTrail];
            for (int back = 1; back < kHandTrail && back < g_handTrailN; ++back) {
                const HandSample& then = g_handTrail[(g_handTrailN - 1 - back) % kHandTrail];
                if (now.t - then.t >= kThrowWindow || back == kHandTrail - 1 || back == g_handTrailN - 1) {
                    if (now.t - then.t > 1e-3f) vel = (now.pos - then.pos) * (1.0f / (now.t - then.t));
                    break;
                }
            }
        }
        const bool bomb = l && g_link.valid && !g_thirdPerson.load() && first_person_play() && carried_bomb(l);
        static bool gripWas = false, armed = false;
        const bool grip = g_gripLatch[d].closed;
        // (its grip holds the bomb: not also the game's button it presses, R, which throws what Link carries)
        if (bomb) held &= ~(1u << int(Action::MainGrip));
        if (bomb && grip != gripWas)
            LOG("[vr] bomb: the sword hand's grip %s (controller %d, value %.2f)", grip ? "squeezed: held" : "opened",
                d, double(hd.grip_value));
        // a throwing motion of the hand (asked for: "use a throw motion with their hands") throws it too: faster than
        // kThrowSpeed, at least kThrowAcross of it not straight up or down (so lifting and lowering it does not)
        const float across = std::sqrt(vel.x * vel.x + vel.z * vel.z);
        const bool throwing = g_bombThrow.pending && interp::logic_steps() - g_bombThrow.step < 30;  // (one already asked)
        const bool motion = bomb && length(vel) > kThrowSpeed && across > kThrowAcross && !throwing;
        if (motion) LOG("[vr] bomb: a throwing motion of the hand (%.2f m/s)", double(length(vel)));
        // (2026-12-03, asked for: "first flower bombs, you can't throw them with your hand like you can with regular
        // bombs") A bomb flower's bomb is not the Bomb Bag's: its button does not throw it (the owner's log: each throw
        // pressed it, and the bomb went off in his hands), and the first throws came while Link still lifted it (action
        // 0x6E), when a press is not taken. It is thrown as anything he carries is: A while A reads "Throw" (as the
        // carried things' throw below). Told apart by the Bomb Bag's count: a bag bomb takes one (within 2 s before it is
        // carried, or since); a bomb flower's does not. Its throw waits up to a second for A to read "Throw" (the lift)
        const uint64_t stNow = interp::logic_steps();
        static uint8_t lastBombs = 0;
        static bool bagTaken = false;
        static uint64_t bagTakenStep = 0, carryStart = 0, flowerThrowUntil = 0, flowerPressFrom = 0, flowerPressTo = 0;
        static uint32_t carriedActor = 0;
        if (const uint32_t sb = save_base()) {
            const uint8_t bombsNow = ld8(sb + kSaveBombs);
            if (bombsNow < lastBombs) bagTaken = true, bagTakenStep = stNow;
            lastBombs = bombsNow;
        }
        const uint32_t carriedNow = bomb ? carried_bomb(l) : 0;
        if (carriedNow != carriedActor) carriedActor = carriedNow, carryStart = stNow;
        const bool fromBag = carriedNow && bagTaken && bagTakenStep + 60 >= carryStart;
        if (!bomb) armed = false, flowerThrowUntil = 0;
        else if (grip && !motion) armed = true;
        else if ((armed && gripWas) || motion) {
            armed = false;
            g_bombThrow = {true, carried_bomb(l), to_game_dir(g_map, vel) * world_scale(), interp::logic_steps()};
            if (fromBag) {
                uint8_t items[3];
                for (int i = 0; i < 3; ++i) items[i] = ld8(play() + kPlaySelectItems + i);
                const int b = item_button(items, kItemBombBag);
                s.buttons |= b == 0 ? pad::kX : b == 1 ? pad::kY : b == 2 ? pad::kR : pad::kA;
                LOG("[vr] bomb: let go to throw it (hand %.2f m/s)", double(length(vel)));
            } else {
                flowerThrowUntil = stNow + 30;
                LOG("[vr] bomb: a bomb flower's, let go to throw it (hand %.2f m/s; A reads %02X, Throw is %02X; action 0x%X)",
                    double(length(vel)), unsigned(play() ? ld8(play() + kPlayDoStatus) : 0), unsigned(kDoStatusThrow),
                    unsigned(ld32(l + kCurProc)));
            }
        }
        // (a bomb flower's throw: A for two logic steps once A reads "Throw", within its second)
        if (bomb && flowerThrowUntil && stNow <= flowerThrowUntil && stNow >= flowerPressTo) {
            const uint32_t pl = play();
            if (pl && ld8(pl + kPlayDoStatus) == kDoStatusThrow) {
                flowerPressFrom = stNow, flowerPressTo = stNow + 2;
                flowerThrowUntil = 0;
                LOG("[vr] bomb: a bomb flower's thrown by A (\"Throw\") at step %llu", (unsigned long long)stNow);
            }
        } else if (flowerThrowUntil && stNow > flowerThrowUntil) {
            LOG("[vr] bomb: a bomb flower's throw not taken: A never read \"Throw\" within a second (it reads %02X, action 0x%X)",
                unsigned(play() ? ld8(play() + kPlayDoStatus) : 0), unsigned(l ? ld32(l + kCurProc) : 0));
            flowerThrowUntil = 0;
        }
        if (stNow >= flowerPressFrom && stNow < flowerPressTo) s.buttons |= pad::kA;
        gripWas = grip;
        // Anything else he carries over his head (a pot, a barrel, a rock, a seed: whatever the A button throws;
        // asked for, 2026-11-06: "the same throw motion from the bombs to throw the item"): the bombs' throwing motion
        // of the sword hand presses A for two logic steps, as the player's press would (the game throws on a fresh A,
        // checkNextActionGrab). Only while A reads "Throw" (the do status 0xE), never its drop or a door's open; the
        // game's own throw and arc. One at most every kCarryThrowGap steps
        const bool carried = l && g_link.valid && !g_thirdPerson.load() && first_person_play() && carries_overhead(l) &&
                             !carried_bomb(l);
        static uint64_t carryThrowFrom = 0, carryThrowTo = 0;
        const uint64_t st = interp::logic_steps();
        if (carried && st >= carryThrowTo + kCarryThrowGap && length(vel) > kThrowSpeed && across > kThrowAcross) {
            const uint32_t pl = play();
            if (pl && ld8(pl + kPlayDoStatus) == kDoStatusThrow) {
                carryThrowFrom = st;
                carryThrowTo = st + 2;
                LOG("[vr] carried: thrown by a throwing motion of the hand (%.2f m/s) at step %llu", double(length(vel)),
                    (unsigned long long)st);
            }
        }
        if (st >= carryThrowFrom && st < carryThrowTo) s.buttons |= pad::kA;
        // (a hand touched the thing A lifts: blade_push_before) A for two logic steps, once a request, while A still reads
        // Lift or Pick Up for that thing (the game lifts on a fresh A, as the player's press)
        static uint64_t liftSeen = 0, liftFrom = 0, liftTo = 0;
        const uint64_t liftStep = g_handLiftStep.load(std::memory_order_acquire);
        if (liftStep && liftStep != liftSeen && st <= liftStep + 3 && l && first_person_play() && !g_thirdPerson.load()) {
            liftSeen = liftStep;
            const uint32_t pl = play();
            const uint8_t doStatus = pl ? ld8(pl + kPlayDoStatus) : 0;
            const uint32_t entry = ld32(l + kLinkAttnEntryA);
            if ((doStatus == kDoStatusLift || doStatus == kDoStatusPickUp) && guest_ok(entry, 0x10) &&
                ld32(entry + kAttListActorId) == g_handLiftId.load(std::memory_order_relaxed)) {
                liftFrom = st, liftTo = st + 2;
                LOG("[vr lift] A pressed for it at step %llu (the %s hand)", (unsigned long long)st,
                    g_handLiftHand.load() == 0 ? "left" : "right");
            } else {
                LOG("[vr lift] not lifted: A reads %02X now, its thing %08X (not the one touched)", unsigned(doStatus),
                    guest_ok(entry, 0x10) ? ld32(entry + kAttListActorId) : 0u);
            }
        }
        if (st >= liftFrom && st < liftTo) s.buttons |= pad::kA;
        // (the empty bottle swung by the hand: its own button for two logic steps)
        if (st >= g_bottleFrom && st < g_bottleTo && l && ld16(l + 0x69B0) == kItemEmptyBottle) {
            uint8_t items[3];
            for (int i = 0; i < 3; ++i) items[i] = ld8(play() + kPlaySelectItems + i);
            const int b = item_button(items, kItemEmptyBottle);
            if (b >= 0 && b <= 2) s.buttons |= b == 0 ? pad::kX : b == 1 ? pad::kY : pad::kR;
        }
    }
    // an aimed item (bow, hookshot, boomerang, grappling hook): its trigger uses it, pressing and holding the item's own
    // button as long as the trigger is held (asked for in the headset: the right trigger shoots the bow, the left
    // launches the grappling hook). That trigger's own button is not given meanwhile (A leaves the aim, ZL locks on)
    // The boomerang also while it is only held (not aimed): caught again, Link holds it without aiming, and the game
    // needs its button to aim and throw it (seen in the headset: after the catch it could not be thrown again); one press
    // throws it (the game throws on the release). The grappling hook as well while held standing, walking or locked on
    // (actions 4 to 9): after one use Link holds it without aiming, and it could not be fired again (reported in the headset);
    // until it is put away or another item is taken out
    {
        const uint32_t l = g_link.link;
        const uint32_t proc = l ? ld32(l + kCurProc) : 0;
        const uint16_t heldItem = l ? ld16(l + 0x69B0) : 0;
        if (l && g_link.valid && !g_thirdPerson.load() && aspect::gameplay_camera() &&
            // (2026-11-14, a player's log after a hit: the string was taken, no arrow came, and the bow's button was never
            // pressed: this block ran only in the game's aim. The bow in his hand with its string drawn is let in, so its
            // button raises it again: the bow branch below)
            (mods::camera_mouse::aiming_item(proc) || (bow_in_hand(heldItem) && g_bowOnBow) ||
             heldItem == kItemDekuLeaf ||  // (the leaf held: the left trigger is its button, not Z-targeting)
             // (the boomerang always; the hookshot and the grappling hook standing, walking, locked on (8, 9: the right
             // trigger) or rolling: after a roll they stayed in his hand unusable, vr_sword.h trigger_raises_item)
             trigger_raises_item(heldItem, proc))) {
            const uint16_t item = ld16(l + 0x69B0);
            // (the physical left trigger is the sword hand's in left-handed play: Action::MainTrigger)
            const Action leftTrigger = c.leftHanded ? Action::MainTrigger : Action::OffTrigger;
            const uint32_t trigger = fired_by_both_triggers(item)
                                         ? (1u << int(Action::MainTrigger)) | (1u << int(Action::OffTrigger))
                                     : fired_by_left_trigger(item)
                                         ? 1u << int(leftTrigger)
                                         : 1u << int(fired_by_off_trigger(item) ? Action::OffTrigger : Action::MainTrigger);
            uint8_t items[3];
            for (int i = 0; i < 3; ++i) items[i] = ld8(play() + kPlaySelectItems + i);
            const int b = item_button(items, uint8_t(item));
            const uint32_t button = b == 0 ? pad::kX : b == 1 ? pad::kY : pad::kR;
            if (b >= 0 && fired_by_trigger(item)) {
                // (out of the aim: tapped on alternate steps until the game raises it, then held: vr_sword.h taps_to_raise)
                const bool tapping = taps_to_raise(item, mods::camera_mouse::aiming_item(proc));
                if ((held & trigger) && tapped_press(tapping, interp::logic_steps())) s.buttons |= button;
                static bool raising = false;
                const bool raisingNow = tapping && (held & trigger) != 0;
                if (raisingNow != raising) {
                    raising = raisingNow;
                    if (raising) LOG("[vr] item 0x%X: its trigger out of the aim (action 0x%X): the button tapped until the game raises it",
                                     unsigned(item), unsigned(proc));
                    else LOG("[vr] item 0x%X: %s (action 0x%X)", unsigned(item),
                             mods::camera_mouse::aiming_item(proc) ? "raised again: the game's aim" : "its trigger let go", unsigned(proc));
                }
                held &= ~trigger;
            }
            // the grappling hook: the physical right trigger locks on (ZL), the left trigger, its own button, having
            // taken the lock-on's place (asked for in the headset)
            if (item == kItemGrapplingHook) {
                const uint32_t rightTrigger = 1u << int(c.leftHanded ? Action::OffTrigger : Action::MainTrigger);
                if (held & rightTrigger) s.buttons |= pad::kZL;
                held &= ~rightTrigger;
            }
            // the boomerang thrown by a downward swing of its hand (above)
            if (b >= 0 && (item == kItemBoomerang || item == kItemDekuLeaf)) {  // (the leaf: a swing up or down)
                const uint64_t st = interp::logic_steps();
                if (st >= g_throwFrom && st < g_throwTo) s.buttons |= button;
            }
            // the bow: its button held for the player while the arrow is on the bow (vr_bow.h): drawn; let go: shot
            // (out of the aim, the string drawn: tapped on alternate steps, so the game sees a press and raises it when it
            // can, after a hit's reaction too; held from the aim on. Counted: [vr] bow: raised again)
            if (b >= 0 && bow_in_hand(item) && g_bowOnBow) {
                if (!g_bowRaise || (interp::logic_steps() & 1) == 0) s.buttons |= button;
                static bool raising = false;
                if (g_bowRaise != raising) {
                    raising = g_bowRaise;
                    if (raising) LOG("[vr] bow: the string drawn out of the aim (action 0x%X): its button tapped until the game raises it",
                                     unsigned(g_link.link ? ld32(g_link.link + kCurProc) : 0));
                    else LOG("[vr] bow: raised again (the game's aim, action 0x%X)", unsigned(g_link.link ? ld32(g_link.link + kCurProc) : 0));
                }
            }
        }
    }
    // (diagnostics) a pull of an aimed item's trigger that doesn't reach it: the hookshot, grappling hook or boomerang in
    // his hand in first person, the trigger held, and none of the cases above (Link's action logged, so a case still
    // missed after a roll or a hit shows in the log). Each action once
    {
        const uint32_t l = g_link.link;
        const uint32_t proc = l ? ld32(l + kCurProc) : 0;
        const uint16_t it = l && g_link.valid ? ld16(l + 0x69B0) : 0;
        const bool aimedItem = it == kItemHookshot || it == kItemGrapplingHook || it == kItemBoomerang;
        const uint32_t trig = (1u << int(Action::MainTrigger)) | (1u << int(Action::OffTrigger));
        static uint32_t loggedProc[16] = {};
        static int loggedN = 0;
        if (aimedItem && !g_thirdPerson.load() && aspect::gameplay_camera() && (held & trig) &&
            !mods::camera_mouse::aiming_item(proc) && !trigger_raises_item(it, proc) && loggedN < 16 &&
            std::find(loggedProc, loggedProc + loggedN, proc) == loggedProc + loggedN) {
            loggedProc[loggedN++] = proc;
            LOG("[vr] item 0x%X in hand: a trigger pulled in action 0x%X, not given to it (not one of its cases)", unsigned(it), unsigned(proc));
        }
    }
    // third person with the bow out: either trigger draws it (its item button held) and shoots it when let go
    // (vr_sword.h triggers_fire_bow), on land and on the boat
    {
        const uint32_t l = g_link.link;
        const uint16_t item = l && g_link.valid ? ld16(l + 0x69B0) : 0;
        if (l && g_link.valid &&
            triggers_fire_bow(g_thirdPerson.load(), aspect::gameplay_camera() && !gfx::display_gamepad_menu_open(), item)) {
            const uint32_t both = (1u << int(Action::MainTrigger)) | (1u << int(Action::OffTrigger));
            uint8_t items[3];
            for (int i = 0; i < 3; ++i) items[i] = ld8(play() + kPlaySelectItems + i);
            const int b = item_button(items, uint8_t(item));
            static bool drawWas = false;
            const bool draw = b >= 0 && b <= 2 && (held & both) != 0;
            if (draw) s.buttons |= b == 0 ? pad::kX : b == 1 ? pad::kY : pad::kR;
            if (draw != drawWas)
                LOG("[vr] bow (third person): %s by the trigger", draw ? "drawn" : "let go: shot");
            drawWas = draw;
            held &= ~both;
        }
    }
    // conducting: the GamePad screen's song list hidden, the menu button shows or hides it (asked for in the headset);
    // the press is not the game's Plus then
    {
        static bool menuWas = false, panel = false, wasConducting = false;
        const bool now = conducting();
        if (now != wasConducting) panel = false;  // hidden as each conducting begins
        wasConducting = now;
        const uint32_t menuBit = 1u << int(Action::Menu);
        const bool menu = (held & menuBit) != 0;
        if (now) {
            if (menu && !menuWas) {
                panel = !panel;
                LOG("[vr] Wind Waker: the GamePad screen %s (menu button)", panel ? "shown" : "hidden");
            }
            held &= ~menuBit;
        }
        menuWas = menu;
        gfx::display_vr_baton_panel(panel);
    }
    s.buttons |= binds.buttons(held);
    // sailing the boat the controller's A (the right controller's primary button) also presses ZR: the boat's hop
    // (boat_hop: not with the cannon or the salvage arm out); its own press stays the game's
    {
        const uint32_t aBit = 1u << int(c.leftHanded ? Action::OffPrimary : Action::MainPrimary);
        static bool hopWas = false;
        const bool hop = boat_hop(boatState) && (held & aBit) != 0;  // (sailing only: not the cannon, the salvage arm)
        if (hop) s.buttons |= pad::kZR;
        if (hop && !hopWas) LOG("[vr] boat: A pressed: the hop (ZR)");
        hopWas = hop;
    }
    const uint64_t step = interp::logic_steps();
    test_hammer(step);  // (test aid)
    if (step >= g_bFrom && step < g_bTo) {
        // the sword's button; A for a picked-up weapon (B throws it: vr_sword.h swing_presses_do_button); the
        // hammer's own item button (hammer_press)
        // (a swing made with the hammer never presses B, whatever Link holds by the time the press lands: B with the hammer
        // out puts it away and cuts with the sword, seen in the headset; it presses the hammer's own button, hammer_press)
        const uint32_t l = g_link.link;
        const uint16_t item = l && g_link.valid ? game_item(l) : 0;
        if (!g_bHammer && item != kItemSkullHammer && !(g_held.hammer && g_held.gameHand >= 0))
            s.buttons |= swing_presses_do_button(item) || g_bParry || g_bJump ? pad::kA : pad::kB;
        // (a thrust or vertical slash locked on: a new combo, its basic move every time; written before the game reads
        // the press, on the game thread)
        if (g_bComboReset && step == g_bFrom && l && g_link.valid) st8(l + kComboCount, 0);
    }
    if (step >= g_wheelPressFrom && step < g_wheelPressTo) s.buttons |= g_wheelPressBit;  // the item wheel's choice
    // the tablet out: the game gets no R (g_hhGripClaim; nothing after this gives R)
    {
        static bool rBlockedWas = false;
        const bool rBlocked = g_hhOut && (s.buttons & pad::kR);
        if (g_hhOut) s.buttons &= ~pad::kR;
        if (rBlocked != rBlockedWas) LOG("[vr] handheld GamePad: R %s", rBlocked ? "held while the tablet is out: not given to the game" : "no longer held");
        rBlockedWas = rBlocked;
    }

    // conducting with the Wind Waker (vr_baton.h, docs/VR_WIND_WAKER.md): the left stick or the wand's hand holds the
    // note, the right stick or the other hand the beat, given to the game's two sticks; neither moves Link nor turns the view meanwhile
    BatonOutput baton;
    baton_auto_start(g_link.valid ? g_link.link : 0, c);
    {
        BatonInput bi;
        bi.conducting = conducting();
        for (int h = 0; h < 2; ++h) {
            bi.stick[h][0] = g_input.hand[h].stickX;
            bi.stick[h][1] = g_input.hand[h].stickY;
            bi.tracked[h] = g_input.hand[h].active;
            bi.hand[h] = g_input.hand[h].grip.position;
            // the notes' hand (the wand's: the sword hand) read at the wand's tip, kBatonTip ahead along the controller's
            // aim: a flick of the wrist moves it too, not only a reach of the arm (asked for, 2026-11-09: "you need to
            // stretch your hand out too far"). About 9 degrees of wrist turns it 3 cm, the right hand's outward note
            // (0.08 since 2026-11-10, calibrated in the headset: "holding your arm in the middle triggers the left"; with
            // the arm still, a relaxed turn of the wrist swung the point 20 cm out about 9 cm, a direction at the 9 cm
            // zones. 8 cm out: 25 degrees of wrist moves it 3.4 cm, inside the middle)
            constexpr float kBatonTip = 0.08f;
            if (h == dominant_side(c))
                bi.hand[h] = bi.hand[h] + rotate(g_input.hand[h].aim.orientation, Vec3{0, 0, -kBatonTip});
        }
        bi.tracked[0] = bi.tracked[0] && haveHead;  // (the centre's frame is the head's heading)
        bi.tracked[1] = bi.tracked[1] && haveHead;
        bi.headingYaw = haveHead ? yaw_of(head.head.orientation) : 0.0f;
        bi.haveHead = haveHead;
        if (haveHead) bi.head = head.head.position;
        bi.hands = c.batonHands;
        bi.reach = c.batonHandReach;
        bi.noteHand = dominant_side(c);  // (the wand's hand: read at the wand's tip, with the wand's zone)
        // its channel the right stick, the other hand's the left (asked for in the headset, 2026-11-09: "the left hand and
        // right hand needs their roles reversed, right hand should be the one hitting the notes", the calibrations kept)
        bi.swapHands = true;
        // the wand's hand's trigger holds the middle note (asked for in the headset, 2026-11-10: "still too hard for
        // middle note"); the trigger presses nothing while conducting (it opens the item wheel, which cannot open then)
        bi.middle[dominant_side(c)] = g_input.hand[dominant_side(c)].active && g_input.hand[dominant_side(c)].trigger > 0.5f;
        {
            static bool middleWas = false;
            const bool m = bi.middle[dominant_side(c)] && conducting();
            if (m != middleWas) LOG("[vr] Wind Waker: the middle %s by the trigger", m ? "held" : "let go");
            middleWas = m;
        }
        bi.stickEnter = std::max(0.5f, c.stickDeadZone + 0.2f);
        bi.stickExit = std::max(0.35f, c.stickDeadZone + 0.05f);
        bi.recentre = g_head.recenter_requested();
        bi.dt = dt;
        baton = g_baton.update(bi);
        if (baton.started || baton.stopped)
            LOG("[vr] Wind Waker: %s", baton.started ? (dominant_side(c) == 1
                                                            ? "conducting (the right hand with the right stick, the left hand with the left stick)"
                                                            : "conducting (the left hand with the right stick, the right hand with the left stick)")
                                                     : "conducting ended");
        static BatonDir logged[2] = {};
        for (int ch = 0; ch < 2; ++ch)
            if (baton.dir[ch] != logged[ch]) {
                logged[ch] = baton.dir[ch];
                if (g_baton.conducting())
                    LOG("[vr] Wind Waker: %s %s (stick %s, hand %s%s; the %s hand %.1f cm across, %.1f up)",
                        ch ? "right stick (notes)" : "left stick (beat)", baton_dir_name(baton.dir[ch]),
                        baton_dir_name(baton.stickDir[ch]), baton_dir_name(baton.handDir[ch]),
                        g_baton.hand_flicking(ch) ? ", a flick" : "", g_baton.hand_of(ch) ? "right" : "left",
                        double(g_baton.hand_offset(ch).x * 100.0f), double(g_baton.hand_offset(ch).y * 100.0f));
            }
        // (diagnostics) the middle taken again where a hand rested in a direction (BatonHand::kRestTime)
        {
            static uint32_t restsSeen[2] = {};
            for (int ch = 0; ch < 2; ++ch) {
                const uint32_t r = g_baton.hand_rests(ch);
                if (r != restsSeen[ch]) {
                    restsSeen[ch] = r;
                    LOG("[vr] Wind Waker: the %s hand rested in a direction: its middle taken there", g_baton.hand_of(ch) ? "right" : "left");
                }
            }
        }
        // (the calibration, 2026-11-10) while conducting, each hand's farthest reach from its centre each way, once a
        // second: how far you move for each direction, against the zones (BatonZone, kNoteReachShare, kNoteShape)
        if (g_baton.conducting()) {
            static float most[2][4] = {};  // per controller: left, right, up, down (cm)
            static auto lastLog = std::chrono::steady_clock::now();
            for (int ch = 0; ch < 2; ++ch) {
                if (!g_baton.hand_settled(ch)) continue;
                const int h = g_baton.hand_of(ch);
                const Vec3 o = g_baton.hand_offset(ch) * 100.0f;
                most[h][0] = std::max(most[h][0], -o.x);
                most[h][1] = std::max(most[h][1], o.x);
                most[h][2] = std::max(most[h][2], o.y);
                most[h][3] = std::max(most[h][3], -o.y);
            }
            if (const auto now = std::chrono::steady_clock::now(); now - lastLog > std::chrono::seconds(1)) {
                lastLog = now;
                LOG("[vr] Wind Waker reach (cm, left / right / up / down): left hand %.1f %.1f %.1f %.1f, right hand %.1f %.1f %.1f %.1f; "
                    "the notes' zone %.1f cm (grows with the moves)",
                    double(most[0][0]), double(most[0][1]), double(most[0][2]), double(most[0][3]), double(most[1][0]),
                    double(most[1][1]), double(most[1][2]), double(most[1][3]), double(g_baton.hand_radius(1) * 100.0f));
                for (auto& m : most) for (float& v : m) v = 0;
            }
        }
    }

    // left stick: movement through the game's own movement code; "forward" is the head's (or the left hand's)
    // heading, which dCam_getControledAngleY returns while Link walks (controlled_angle_hook)
    if (g_head.calibrated()) {
        if (c.moveDirection == MoveDirection::LeftHand && left.active) {
            g_wantedHeading = g_map.heading + yaw_of(left.aim.orientation);
            g_haveWanted = true;
        } else if (haveHead) {
            // "Where you look" (vr.moveDirection head): the head's heading alone. (Until 2026-11-11, with Detached Arms,
            // it was turned towards where the hands reach, body_follow_yaw, so that a look round while moving kept
            // Link's body with the arms; with the controllers held out in front, 40 cm and more, that was the hands'
            // heading entirely, and both choices walked where the controllers were: a player's report, "I can only move
            // in the direction of my controller even though I have movement where I look selected". The arms still
            // reach the controllers (Detached Arms); the standing body still follows the head, body_follows_head.)
            g_wantedHeading = g_map.heading + yaw_of(head.head.orientation);
            g_haveWanted = true;
        }
    }
    g_moveSlide = {};
    if (g_baton.conducting()) {
        float x = 0, y = 0;
        baton_stick(baton.dir[0], x, y);  // the note: a full push its way (not scaled by vr.moveSpeed)
        g_stickPushed = false;
        g_stickBack = false;
        s.lx = std::clamp(s.lx + x, -1.0f, 1.0f);
        s.ly = std::clamp(s.ly + y, -1.0f, 1.0f);
    } else {
        // (on the boat with the left grip held the stick is the D-pad: no movement, no steering)
        const Stick move = boatDpad ? Stick{} : dead_zone({left.stickX, left.stickY}, c.stickDeadZone);
        g_stickPushed = move.x != 0 || move.y != 0;
        const float stickAngle = std::fabs(std::atan2(move.x, move.y));
        g_stickBack = g_stickPushed && stickAngle > 100.0f * kPi / 180.0f;
        // aiming an item in first person: the game walks Link only near a full push (measured in the headset: 0.46
        // and less, still; 1.0, 14.4 a step), so a push past the dead zone counts from kAimStickFloor up (asked for:
        // move while aiming, as another VR game does)
        Stick moveIn = move;
        // (not on the boat: Link sits there, placed by the boat each step, and the stick is the boat's)
        if (const uint32_t al = g_link.link; al && g_link.valid && g_stickPushed && first_person_play() &&
                                             !boatState.riding && mods::camera_mouse::aiming_item(ld32(al + kCurProc))) {
            const float m = std::sqrt(move.x * move.x + move.y * move.y);
            if (m > 1e-3f) {
                const float k = std::min(1.0f, kAimStickFloor + (1.0f - kAimStickFloor) * std::min(m, 1.0f)) / m;
                moveIn = {move.x * k, move.y * k};
            }
        }
        s.lx = std::clamp(s.lx + moveIn.x * c.moveSpeed, -1.0f, 1.0f);
        s.ly = std::clamp(s.ly + moveIn.y * c.moveSpeed, -1.0f, 1.0f);
        // (diagnostics) moving while aiming an item: the game moves Link with the left stick in its first-person aims
        // (HD: setSpeedAndAngleAtn, lk_aimSpeedBoost), yet he did not move in the headset (reported with a video).
        // Once a second while aiming with the stick pushed: what the game is given and how fast he goes
        if (const uint32_t al = g_link.link; al && g_link.valid && g_stickPushed &&
                                             mods::camera_mouse::aiming_item(ld32(al + kCurProc))) {
            static auto lastAim = std::chrono::steady_clock::time_point{};
            if (const auto now = std::chrono::steady_clock::now(); now - lastAim > std::chrono::seconds(1)) {
                lastAim = now;
                LOG("[vr] aiming and moving: action 0x%X, stick to the game %.2f %.2f, his speed %.2f, heading %d",
                    unsigned(ld32(al + kCurProc)), double(s.lx), double(s.ly), double(float(ldf32(al + kSpeedF))),
                    int(int16_t(ld16(al + kHeading))));
            }
        }
        // walking backwards (asked for in the headset): the game turned him round to walk that way, his model and arms
        // then facing away from the view; its own back step (Z with no target) went wrong at its start and end (he
        // snapped round, or never began it). In VR he keeps standing (4, 5) instead, so his model faces where your body
        // faces every step (link_executing) and stays in step with you, and VR moves him backwards itself
        // (back_slide): the game gets no stick meanwhile, so it never turns him; ZL and lock-on stay the game's.
        // From the stick pointing back of 100 degrees until it points forward of 80 or is let go; walking (6) he stops
        // first. Not while locked on, on a ladder, swimming or anything else: the game's movement there
        const uint32_t l = g_link.link;
        const uint32_t proc = l && g_link.valid ? ld32(l + kCurProc) : 0;
        const bool was = g_backStep;
        const bool back = g_stickPushed && stickAngle > (was ? 80.0f : 100.0f) * kPi / 180.0f;
        // (2026-11-14, a player's video and log, "Slow Backward Movement with Objects Picked Up": carrying a pot or a statue,
        // walking backwards began 274 times and ended 270 times at action 0x73 in about a minute: the step gave the game no
        // stick, so carrying it stood (GRAB_WAIT 0x73, GRAB_HEAVY_WAIT 0x74), which ended the step, the stick went back,
        // he took a step, and the step began again: he crawled. Carrying and standing is now a standing of the step's
        // too: back_slide moves him there at the same speed)
        const bool carryStand = proc == kProcGrabWait || proc == kProcGrabHeavyWait;
        const bool step = back && haveHead && g_head.calibrated() && first_person_play() &&
                          ((proc >= 4 && proc <= 6) || carryStand);
        if (step != was) {
            g_backStep = step;
            // (2026-12-03, the owner: "when i finally do it on top i fall off right away": the log had 30 steps of this
            // right after he stood on the peg, without the stick that began it) the stick and its angle from the view
            LOG("[vr] walking backwards: %s (action 0x%X; the stick %.2f,%.2f, %.0f degrees from where you look; Link at "
                "height %.1f)", step ? "Link stands facing the way you face and is moved back" : "ends", proc,
                double(move.x), double(move.y), double(stickAngle * 180.0f / kPi),
                l && g_link.valid ? double(float(ldf32(l + kPos + 4))) : 0.0);
        }
        g_backSlide = {};
        // (the stick as back_slide's slide, for the light arrow's guard on the final battle's stage: g_guardStep)
        if (haveHead) g_moveSlide = rotate(yaw_quat(yaw_of(head.head.orientation)), Vec3{move.x, 0, -move.y}) * c.moveSpeed;
        // (not on the boat: seen in the player's log, 2026-11-06, "moving while aiming: Link moved by the stick (action
        // 0x8D)" with the bow at the tiller; VR's slide would move him off his seat)
        const bool aimStep = !step && g_stickPushed && haveHead && g_head.calibrated() && first_person_play() &&
                             !boatState.riding && mods::camera_mouse::aiming_item(proc);
        if (aimStep != g_aimStep) {
            g_aimStep = aimStep;
            LOG("[vr] moving while aiming: %s (action 0x%X)", aimStep ? "Link moved by the stick" : "ends", proc);
        }
        if (aimStep) {
            g_stickBack = false;
            s.lx = s.ly = 0;  // (moved in back_slide; the game's aim keeps facing where the hand aims)
            g_backSlide = rotate(yaw_quat(yaw_of(head.head.orientation)), Vec3{move.x, 0, -move.y}) * c.moveSpeed;
        }
        if (step) {
            g_stickBack = false;
            s.lx = s.ly = 0;  // (the stick moved in back_slide: the game would turn him round to it)
            // the stick from where the head looks (tracking space), scaled as the game's stick is
            g_backSlide = rotate(yaw_quat(yaw_of(head.head.orientation)), Vec3{move.x, 0, -move.y}) * c.moveSpeed;
            // (diagnostics) once a second: his model's facing against the body's (0 wanted: in step with you)
            static auto lastLog = std::chrono::steady_clock::time_point{};
            if (const auto now = std::chrono::steady_clock::now(); now - lastLog > std::chrono::seconds(1)) {
                lastLog = now;
                const float off = wrap_radians(s16_to_radians(int16_t(ld16(l + kShapeAngleY))) -
                                               link_facing(g_map.heading, g_body.yaw));
                LOG("[vr] walking backwards: action 0x%X, his facing %.1f degrees from yours, arms %.2f / %.2f", proc,
                    double(off * 180.0f / kPi), double(g_armWeight[0]), double(g_armWeight[1]));
            }
        }
    }
    hammer_press(s, step);  // (after the movement: a side swing's stick is the whole stick for its two steps)
    thrust_press(s, step);  // (likewise: a thrust's forward stick)
    vertical_press(s, step);  // (and a downward swing's middle stick, locked on: the vertical slash)
    // The shield hand lowered and raised (asked for, 2026-11-04; docs/VR_CONTROLS.md, "Shield down, shield up"): the hand
    // down by the hip (kShieldDown under the head) lowers the shield and lets go of a lock-on this started; brought up
    // again in front of the body (above kShieldUp, within kShieldUpSide of the middle) it raises the shield and locks
    // onto the nearest enemy: ZL held while the hand stays up, the game choosing the target, and only when it has one
    // to lock onto (dAttention_c mLockonCount), so a raise with nothing near never starts the target-less Z walk. Ends
    // when the lock does (the enemy gone) or none came within kShieldLockWait steps
    {
        constexpr float kShieldDown = 0.52f, kShieldUp = 0.47f, kShieldUpSide = 0.45f;
        constexpr uint64_t kShieldLockWait = 10;
        static bool down = false, holding = false, lockSeen = false, haveUpRef = false;
        static uint64_t heldFrom = 0, lockSeenAt = 0;
        // (asked for, 2026-11-04: "it should stay locked on until player lowers their arm 5cm from the position it first
        // locked in on") the hand's height when the lock came (or at the raise until then); lowered kShieldUnlockDrop
        // under it, the shield is down and the lock let go
        static float upRef = 0;
        constexpr float kShieldUnlockDrop = 0.03f;  // (3 cm, the user's choice after the play tests; 5 at first)
        // (the locked target farther than this, game units flat: the lock let go; a first guess, about 7 m, tuned from
        // the distance lines in the log)
        constexpr float kShieldLockMaxDistance = 500.0f;  // (700 at first; 500 asked for after the play tests)
        constexpr float kShieldLockFrontDegrees = 70.0f;
        // (raised again: kShieldRaiseAbove over where it was lowered. The fixed height before, 0.47 m under the head,
        // sat 1 cm from the lowering 3 cm under the lock's and the shield flickered down and up: play test, 2026-11-04)
        constexpr float kShieldRaiseAbove = 0.06f;
        static float downAt = -1.0f;  // (the target this far either side of where the head looks)  // (5 cm at first; 3 asked for after the play test)
        const int off = 1 - dominant_side(c);
        const uint32_t lk = g_link.link && g_link.valid ? g_link.link : 0;
        const bool usable = lk && haveHead && g_head.calibrated() && first_person_play() && g_input.valid &&
                            g_input.hand[off].active && g_held.shieldOnHand;
        if (!usable) {
            down = holding = haveUpRef = false;
            if (g_guardStep) LOG("[vr] shield: moving at normal speed while crouched ends (the shield not usable)");
            g_guardStep = false;
        } else {
            const Vec3 rel = rotate(conjugate(yaw_quat(g_bodyYaw)), g_input.hand[off].grip.position - head.head.position);
            // the motion, not fixed heights (a play test: only 5 of many lowers and raises reached 0.55 m down and back
            // to 0.40 m): the hand's height over the last kShieldWindow steps; down: kShieldTravel under its highest
            // there and below the chest, up: kShieldTravel over its lowest and back about the chest, in front
            constexpr int kShieldWindow = 24;  // (0.8 s)
            // (easier, asked for after the play test, 2026-11-04: 0.18 m of travel, 0.30 / 0.50 m and 0.40 m to the side
            // before)
            constexpr float kShieldTravel = 0.12f, kShieldDownBelow = 0.45f, kShieldUpAbove = 0.50f, kShieldSide = 0.50f;
            static float heights[kShieldWindow] = {};
            static int heightCount = 0, heightAt = 0;
            heights[heightAt] = rel.y;
            heightAt = (heightAt + 1) % kShieldWindow;
            heightCount = std::min(heightCount + 1, kShieldWindow);
            float highest = rel.y, lowest = rel.y;
            for (int i = 0; i < heightCount; ++i) {
                highest = std::max(highest, heights[i]);
                lowest = std::min(lowest, heights[i]);
            }
            // (diagnostics: the shield hand in the body's frame whenever it moved 5 cm, the reference for tuning)
            {
                static Vec3 lastLogged{1e9f, 0, 0};
                if (length(rel - lastLogged) > 0.05f) {
                    lastLogged = rel;
                    LOG("[vr] shield hand: %.2f across, %.2f from the head, %.2f forward (%s)", double(rel.x),
                        double(rel.y), double(-rel.z), down ? "down" : "up");
                }
            }
            // (the play test's own heights, 2026-11-04: the hand lowered at 0.53 to 0.71 m under the head and raised at
            // 0.32 to 0.45 m; the first motion rules flickered, a raise at once taken back by the window's height from
            // before the lowering. The window starts again at each change, and a change holds kShieldHold reads)
            constexpr int kShieldHold = 6;
            static int sinceChange = 0;
            ++sinceChange;
            const bool droppedNow = highest - rel.y >= kShieldTravel && rel.y < -kShieldDownBelow;
            const bool raisedNow = rel.y - lowest >= kShieldTravel && rel.y > -kShieldUpAbove &&
                                   std::fabs(rel.x) < kShieldSide && -rel.z > -0.10f;
            const bool wasDown = down;
            if (sinceChange < kShieldHold) {
                // (held: no change yet)
            } else if (!down && (haveUpRef ? rel.y < upRef - kShieldUnlockDrop : (droppedNow || rel.y < -kShieldDown))) {
                down = true;
                downAt = rel.y;
                if (holding) LOG("[vr] shield: lowered; the lock-on it held is let go");
                else LOG("[vr] shield: lowered");
                holding = false;
            } else if (down && (raisedNow || (rel.y > downAt + kShieldRaiseAbove && std::fabs(rel.x) < kShieldUpSide &&
                                              -rel.z > 0.05f))) {
                down = false;
                // (ZL held whatever the attention list says: its count, read at play + 0x4564 + 0xD4, was 0 at every
                // raise of a play test while the trigger locked onto the enemy beside it, and nothing happened; with no
                // target the game takes Z for its target-less walk, procAtnMove 7, and the hold is let go at once, below)
                // (held even when already locked on, so lowering always lets the lock go)
                holding = true;
                lockSeen = false;
                heldFrom = step;
                upRef = rel.y;
                haveUpRef = true;
                LOG("[vr] shield: raised at %.2f from the head; locking onto the nearest enemy (ZL held)%s", double(rel.y),
                    locked_on(lk) ? " (already locked on)" : "");
            }
            if (down != wasDown) {
                sinceChange = 0;
                heightCount = 0;  // (the window starts again from here)
            }
            if (holding) {
                if (locked_on(lk) && !lockSeen) {
                    lockSeen = true;
                    lockSeenAt = step;
                    upRef = rel.y;  // (the place it first locked on: 5 cm under it lets go)
                    LOG("[vr] shield: locked on with the hand at %.2f from the head; lowering it to %.2f lets go",
                        double(rel.y), double(rel.y - kShieldUnlockDrop));
                }
                const bool noTarget = !lockSeen && ld32(lk + kCurProc) == 7;  // (daPyProc_ATN_MOVE_e: Z, nothing locked)
                // (asked for after a play test, 2026-11-04: moved too far from the enemy, the lock let go, else his body's
                // facing broke) the locked target farther than kShieldLockMaxDistance, flat
                float targetDistance = 0;
                if (const uint32_t target = lockSeen ? ld32(lk + kLockOnActor) : 0) {
                    const Vec3 d = ld_vec(target + kPos) - ld_vec(lk + kPos);
                    if (finite(d)) targetDistance = std::sqrt(d.x * d.x + d.z * d.z);
                }
                const bool tooFar = targetDistance > kShieldLockMaxDistance;
                // (and only a target in front of the head, within kShieldLockFrontDegrees: the game chooses the target
                // and, with several people about, chose one at the side or behind, turned him round to it and the arms
                // took the animation; play test 2026-11-04, "make sure the player's body is not turning around")
                bool behind = false;
                // (judged as the lock comes, its first steps: looking round afterwards keeps it)
                if (const uint32_t target = lockSeen && step <= lockSeenAt + 2 ? ld32(lk + kLockOnActor) : 0) {
                    const Vec3 d = ld_vec(target + kPos) - ld_vec(lk + kPos);
                    if (finite(d) && d.x * d.x + d.z * d.z > 1.0f) {
                        const float headFacing = link_facing(g_map.heading, yaw_of(head.head.orientation));
                        const float off = std::fabs(wrap_radians(std::atan2(d.x, d.z) - headFacing));
                        behind = off > kShieldLockFrontDegrees * kPi / 180.0f;
                        if (behind)
                            LOG("[vr] shield: the target is %.0f degrees from where you look (over %.0f): let go",
                                double(off * 180.0f / kPi), double(kShieldLockFrontDegrees));
                    }
                }
                // (the game's target gone for kShieldLockLostSteps, never in a parry's move: ZL kept through a step or two
                // without it, as in the parry's roll and its cut, so the lock is not let go there; asked for, 2026-11-05:
                // "make sure the player doesn't lose the lock on of the enemy when he is pressing A to do the parry")
                // (long enough for the presses that take a target again, g_lockLostAt: 2 + 15 x 3 steps)
                constexpr uint64_t kShieldLockLostSteps = 50;
                static uint64_t lockLostAt = 0;
                if (!lockSeen || locked_on(lk) || parry_move_proc(ld32(lk + kCurProc))) lockLostAt = 0;
                else if (!lockLostAt) lockLostAt = step;
                const bool lockLost = lockLostAt && step >= lockLostAt + kShieldLockLostSteps;
                if (lockLost || noTarget || tooFar || behind ||
                    (!lockSeen && step > heldFrom + kShieldLockWait)) {
                    holding = false;
                    haveUpRef = false;  // (nothing held: the next lowering by the motion rules)
                    if (behind) {
                    } else if (tooFar)
                        LOG("[vr] shield: the target is %.0f units away (over %.0f): the lock-on let go", double(targetDistance),
                            double(kShieldLockMaxDistance));
                    else
                        LOG("[vr] shield: %s", lockSeen ? "the lock-on ended" : noTarget ? "nothing to lock onto (let go)"
                                                                             : "no lock-on came");
                }
                // (diagnostics: the target's distance once a second while held, for tuning the limit)
                static auto lastDistLog = std::chrono::steady_clock::time_point{};
                if (holding && lockSeen && std::chrono::steady_clock::now() - lastDistLog > std::chrono::seconds(1)) {
                    lastDistLog = std::chrono::steady_clock::now();
                    LOG("[vr] shield: locked on, the target %.0f units away", double(targetDistance));
                }
            }
            // (the lock let go while the stick is pushed back: the stick held in the middle until the next step, so the
            // game, no longer locked on, does not turn him round to walk away the step it lets go; the walk backwards,
            // g_backStep, takes him from there, still facing the way he faced. He turned round and back, 154 degrees at
            // once, a hitch in every distance release of a play test, 2026-11-04)
            static bool wasHolding = false;
            static uint64_t stillUntil = 0;
            if (wasHolding && !holding && (g_stickBack || g_backStep)) {
                stillUntil = step + 1;
                LOG("[vr] shield: let go while moving back: the stick held still for a step (no turn round)");
            }
            wasHolding = holding;
            if (step <= stillUntil) s.lx = s.ly = 0;
            if (holding) s.buttons |= pad::kZL;
            // The block (asked for, 2026-11-10: "raise shields then shield hand grip lowers us to guard"): with the shield
            // raised, the shield hand's grip held is the game's own block, ZR held (the GameCube's R): Link crouches
            // behind the shield (procCrouchDefense) and blocks from the front, as in the original game; let go, he stands
            // again. (The right stick held down is ZR too, as before, in either view)
            static bool guardGripWas = false;
            const bool guardGrip = !down && g_gripLatch[off].closed;
            if (guardGrip != guardGripWas)
                LOG("[vr] shield: %s", guardGrip ? "the grip held with the shield raised: the block (ZR held, crouched behind the shield)"
                                                 : "the grip let go: the block ends");
            guardGripWas = guardGrip;
            // Locked on, the raised shield guards by itself (asked for, 2026-11-10: "when the player raises his shield and is
            // locked on to an enemy then the player should also be in guard mode; if there is no enemy then the player needs
            // to hold the shield up and shield grip to guard"): the shield raised and its lock-on on an enemy holds ZR, as
            // the grip does. Not while he attacks: a swing's or parry's press (A or B this read), the parry's move, and
            // kGuardAfterAttack steps after either, so the cut is made standing and the guard comes back after it
            constexpr uint64_t kGuardAfterAttack = 15;  // (0.5 s)
            static uint64_t attackedAt = 0;
            const bool attacking = (s.buttons & (pad::kA | pad::kB)) != 0 || parry_move_proc(ld32(lk + kCurProc));
            if (attacking) attackedAt = step;
            const bool lockedGuard = !down && holding && lockSeen && locked_on(lk) && !attacking &&
                                     (attackedAt == 0 || step > attackedAt + kGuardAfterAttack);
            static bool lockedGuardWas = false;
            if (lockedGuard != lockedGuardWas && !guardGrip)
                LOG("[vr] shield: %s", lockedGuard ? "raised and locked on: the guard (ZR held)"
                                                   : attacking ? "an attack: the guard let go for it" : "the locked-on guard ends");
            lockedGuardWas = lockedGuard;
            // a light arrow coming at him (g_incomingArrow: Zelda's in the final battle): the shield guards while it flies,
            // so the arrow stays guardable and the game reflects it off the Mirror Shield. (2026-12-09, the owner's play log:
            // two light arrows struck the shield's face dead centre with the hand 0.52 and 0.53 m under the head, just past
            // the lowered height kShieldDown, and shocked him: "the shield was up at the arrows distance ... why would you
            // expect a player to raise it higher than that?"; "it should just be for this fight") On the final battle's
            // stage, raised or lowered: where the shield is decides; elsewhere the shield must be raised, as before. The
            // guard only makes the arrow guardable; whether it is blocked stays the tracked shield's own check
            // (shield_check: the panel, and on the final battle's stage under it to the floor), so an arrow the shield
            // is not in front of still hits
            const char* stageNow = stage_name();
            const bool finalBattle = stageNow && std::strncmp(stageNow, kFinalBattleStage, 8) == 0;
            const bool arrowGuard = (!down || finalBattle) && g_incomingArrow.closing &&
                                    step <= g_incomingArrow.closing + kIncomingArrowHold;
            static bool arrowGuardWas = false;
            if (arrowGuard != arrowGuardWas)
                LOG("[vr] shield: %s", arrowGuard ? (down ? "against the light arrow, the shield held low: the guard (ZR held) "
                                                            "while it comes (where the shield is decides the block)"
                                                          : "raised against the light arrow: the guard (ZR held) while it comes")
                                                  : "the light arrow's guard ends");
            arrowGuardWas = arrowGuard;
            if (guardGrip || lockedGuard || arrowGuard) s.buttons |= pad::kZR;
            // on the final battle's stage he keeps his speed while that guard crouches him: the stick moves him itself
            // (back_slide), the game given none (with it the crouch is a crawl). Only the arrow's guard: the grip's block
            // and the locked-on guard stay the game's
            const bool guardStep = arrowGuard && !guardGrip && !lockedGuard && finalBattle;
            if (guardStep != g_guardStep)
                LOG("[vr] shield: %s", guardStep ? "the light arrow's guard on the final battle's stage: Link moved at his "
                                                   "normal speed while crouched (the stick his, not the game's)"
                                                 : "moving at normal speed while crouched ends");
            g_guardStep = guardStep;
            if (guardStep) {
                s.lx = s.ly = 0;
                g_stickBack = false;
                g_backSlide = g_moveSlide;
            }

        }
        // No lock-on with the bow or the boomerang in his hand (first person; reported with a video, 2026-12-07: locked
        // on first, then the bow taken out: the arrow apart from the string; the boomerang: no targets to mark). Locked
        // on the game uses their locked-on versions, the bow's 0x95 and the boomerang's 0x81, where VR archery never
        // measures the bow in the hand (only in the aim 0x94, bow_aim_proc) and the boomerang has no reticles (only in
        // 0x80). ZL is not given while either is held (hold targeting: the lock ends); still locked on kNoLockPress
        // steps later (switch targeting), one press of ZL lets it go. The re-lock presses are cancelled meanwhile
        {
            constexpr uint64_t kNoLockPress = 2;
            static uint64_t withheldFrom = 0, pressedAt = 0;
            const uint32_t lk = g_link.link && g_link.valid ? g_link.link : 0;
            const uint16_t handItem = lk ? ld16(lk + 0x69B0) : 0;
            const bool noLock = lk && first_person_play() && (bow_in_hand(handItem) || handItem == kItemBoomerang);
            if (noLock) {
                if (!withheldFrom) {
                    withheldFrom = step;
                    pressedAt = 0;
                    if (locked_on(lk))
                        LOG("[vr] lock-on: let go, the %s taken out (action 0x%X); ZL not given while it is held",
                            handItem == kItemBoomerang ? "boomerang" : "bow", unsigned(ld32(lk + kCurProc)));
                }
                s.buttons &= ~pad::kZL;
                g_lockLostAt = 0;
                if (locked_on(lk) && step >= withheldFrom + kNoLockPress && (!pressedAt || step >= pressedAt + 15)) {
                    s.buttons |= pad::kZL;  // (switch targeting: a press lets go; one try every 0.5 s while it holds)
                    pressedAt = step;
                    LOG("[vr] lock-on: still locked on with ZL let go (switch targeting): ZL pressed once to let go");
                }
                static uint32_t procWas = 0;
                static bool lockWas = false;
                const uint32_t proc = ld32(lk + kCurProc);
                const bool lockNow = locked_on(lk);
                if (lockWas && !lockNow) LOG("[vr] lock-on: gone with the %s in hand (action 0x%X)",
                                             handItem == kItemBoomerang ? "boomerang" : "bow", unsigned(proc));
                if (proc != procWas && step <= withheldFrom + 60 && (procWas == 0x95 || procWas == 0x81))
                    LOG("[vr] lock-on: the item's action 0x%X -> 0x%X after the lock let go", unsigned(procWas), unsigned(proc));
                procWas = proc, lockWas = lockNow;
            } else {
                withheldFrom = 0;
            }
        }
        if (g_lockLostAt && (s.buttons & pad::kZL) && first_person_play()) {
            if (g_relockTries < kRelockTries && step >= g_lockLostAt + kRelockFirst + kRelockEvery * g_relockTries) {
                s.buttons &= ~pad::kZL;  // (let go for this read; held again on the next: a new press)
                ++g_relockTries;
                LOG("[vr] lock-on: ZL pressed again to take a target (%d of %d)", g_relockTries, kRelockTries);
            }
        } else if (!(s.buttons & pad::kZL)) {
            g_lockLostAt = 0;  // (ZL let go by the player: nothing to take again)
        }
        if (g_lockLostAt && g_relockTries >= kRelockTries && step > g_lockLostAt + kRelockFirst + kRelockEvery * kRelockTries)
            g_lockLostAt = 0;
        g_padZL = (s.buttons & pad::kZL) != 0;  // (diagnostics: the lock-on's losses)
        g_padA = (s.buttons & pad::kA) != 0;    // (diagnostics: A in a parry's window)
        g_padZLShield = usable && holding;
    }
    // right stick: turning; while Link aims an item (bow, hookshot, boomerang) it aims as on the GamePad
    const uint32_t link = g_link.link;
    // The hookshot and the grappling hook in first person with their hand tracked: the hand aims them (subject_angle
    // overrides the stick's aim), so the stick turns the view and Link with it, as without them (reported in the
    // headset: holding either, he could not turn). Pointing follows the turn (g_map)
    const uint16_t aimItem = link ? ld16(link + 0x69B0) : 0;
    // (the bow too: it aims along its arrow, between the hands, bow_aim; asked for: turn with the right stick while the
    // bow is out)
    // (and the boomerang, as the hookshot, on land and on the boat: taken out, Link aims it at once (BOOMERANG_SUBJECT
    // 0x80, on the boat SHIP_BOOMERANG 0x8B, also while it flies), so the stick never turned while it was out; asked
    // for, 2026-11-06: "can't rotate ... holding the boomerang", "the hookshot ... can rotate". Its own aiming procedure
    // counts too, whatever is equipped: vr_sword.h aimed_item)
    const uint16_t handAimItem = aimed_item(link ? ld32(link + kCurProc) : 0, aimItem);
    const bool aimByHand = (handAimItem == kItemHookshot || handAimItem == kItemGrapplingHook || bow_in_hand(handAimItem) ||
                            handAimItem == kItemBoomerang) &&
                           !g_thirdPerson.load() &&
                           g_input.valid && g_input.hand[aim_side(c, handAimItem)].active;
    const bool aiming = link && mods::camera_mouse::aiming_item(ld32(link + kCurProc)) && !aimByHand;
    // on a ladder or a ledge in first-person play the view's base turns to Link (docs/VR_BODY_FOLLOW.md, "Ladders",
    // "Ledges")
    const bool ladder = link && g_link.valid && g_head.calibrated() && first_person_play() &&
                        rig_follows_link_proc(ld32(link + kCurProc));
    // locked onto a person, an item or an enemy in first-person play: the view's base turns to the target
    // (docs/VR_BODY_FOLLOW.md, "Lock-on"); the right stick waits, as on a ladder
    // the spin attack and the Hurricane Spin in first-person play: the view's base turns with Link (docs/VR_CONTROLS.md,
    // "Spin attacks")
    const bool spin = c.spinCamera && !ladder && link && g_link.valid && g_head.calibrated() && first_person_play() &&
                      spin_attack_proc(ld32(link + kCurProc));
    const bool lockOnPossible = !ladder && haveHead && link && g_link.valid && g_head.calibrated() && first_person_play();
    const bool lockOn = lockOnPossible && g_lockOn.update(ld32(link + kCurProc), yaw_of(head.head.orientation), locked_on(link));
    if (!lockOnPossible) g_lockOn.reset();
    const bool windCompass = aspect::wind_compass_shown();
    {
        static bool wasCompass = false;
        if (windCompass != wasCompass) {
            wasCompass = windCompass;
            LOG("[vr] wind compass: %s", windCompass ? "shown in the middle of the view; the right stick points it"
                                                     : "closed");
        }
    }
    {
        static bool wasLockOn = false;
        if (lockOn != wasLockOn) {
            wasLockOn = lockOn;
            LOG("[vr] lock-on: %s", lockOn ? "the view turns to bring the target in front of where you looked"
                                           : "ended; the view is free again");
        }
    }
    g_boatAimStick = !wheel && aiming && boat_view_mode(g_view.mode) && aspect::gameplay_camera();
    if (wheel) {
        // the item wheel chooses with it: no turning, nothing to the game
    } else if (g_boatAimStick) {
        // aiming on the boat (the bow, the boomerang, the hookshot: Link's ship procedures 0x8B to 0x8D turn him to the
        // game's camera, setBodyAngleToCamera) in the neck view or the Free Roam Camera: the right stick aims, as in third
        // person; the view's turn and slide wait. They had taken the stick, so the aim could not be moved (2026-11-06)
        s.rx = std::clamp(s.rx + right.stickX, -1.0f, 1.0f);
        s.ry = std::clamp(s.ry + right.stickY, -1.0f, 1.0f);
        g_turner.update(0, dt, c);
    } else if (telescope_view()) {
        // (2026-11-14, players: "allow the player to use R-stick to turn and use the telescope when its out") looking
        // through the telescope the view is the game's own camera (its subject camera) turned by the head, as in an event,
        // so a turn of the view had no effect and the game never got the stick: the right stick goes to the game, whose
        // "Look Around" turns the telescope (and Link) with it
        s.rx = std::clamp(s.rx + right.stickX, -1.0f, 1.0f);
        s.ry = std::clamp(s.ry + right.stickY, -1.0f, 1.0f);
        g_turner.update(0, dt, c);
        static bool logged = false;
        if (!logged && (right.stickX != 0 || right.stickY != 0)) {
            logged = true;
            LOG("[vr] telescope: the right stick goes to the game (its Look Around)");
        }
    } else if (command_mode() && !ld8(play() + 0x5292) && !gfx::display_gamepad_menu_open()) {
        // (2026-12-01, the owner: "when i used command mode i cant rotate the camera with R-stick, we need to be able to
        // rotate the camera when we are in control of any NPC or statue") a partner controlled (Medli, Makar, a stone
        // head: the play's player 0 not Link) is not a play camera to the view (aspect.cpp play_camera), so the view is
        // the game's camera turned by the head, as in an event: the view's turn had no effect and the game never got
        // the stick. Its sideways push goes to the game, whose camera turns round the partner as on the GamePad. Its
        // down push stays Return (ZR, above), so only the sideways push is given: no tilt with each Return
        s.rx = std::clamp(s.rx + right.stickX, -1.0f, 1.0f);
        g_turner.update(0, dt, c);
        static bool logged = false;
        if (!logged && right.stickX != 0) {
            logged = true;
            LOG("[vr] command mode: the right stick turns the game's camera round the partner");
        }
    } else if (free_roam_head_turn(c)) {
        // the Free Roam Camera with the Cyclos Hands on: the right stick turns the view about the head, as the neck view
        // (smooth each frame in CameraOverride, or snap here); nothing to the game's camera
        if (c.turn == Turn::Smooth)
            g_smoothTurn.read = std::chrono::steady_clock::now();
        else
            g_head.boat_turn(g_turner.update(right.stickX, dt, c));
    } else if (g_view.mode == ViewMode::FreeRoam && aspect::gameplay_camera() && !g_baton.conducting()) {
        // the Free Roam Camera: the right stick slides it (CameraOverride), nothing to the game's camera
        g_turner.update(0, dt, c);
    } else if (g_view.mode == ViewMode::Neck && aspect::gameplay_camera() && !g_baton.conducting()) {
        // the neck view: the right stick turns the view as in first person (vr.turn: smooth each frame in CameraOverride,
        // or snap here), about the view's place on the neck; nothing to the game's camera
        if (c.turn == Turn::Smooth)
            g_smoothTurn.read = std::chrono::steady_clock::now();
        else
            g_head.boat_turn(g_turner.update(right.stickX, dt, c));
    } else if (g_baton.conducting()) {
        float x = 0, y = 0;
        baton_stick(baton.dir[1], x, y);  // the beat: the game's C-stick, left 3/4, right 6/4
        s.rx = std::clamp(s.rx + x, -1.0f, 1.0f);
        s.ry = std::clamp(s.ry + y, -1.0f, 1.0f);
        g_turner.update(0, dt, c);  // no turning while conducting: the stick waits
    } else if (windCompass) {
        // the wind compass after the Wind's Requiem: the right stick points it, as the left stick does (the game reads
        // the left stick's direction); no turning meanwhile
        const Stick point = dead_zone({right.stickX, right.stickY}, c.stickDeadZone);
        if (point.x != 0 || point.y != 0) {
            s.lx = std::clamp(point.x, -1.0f, 1.0f);
            s.ly = std::clamp(point.y, -1.0f, 1.0f);
        }
        g_turner.update(0, dt, c);
    } else if (aiming) {
        s.rx = std::clamp(s.rx + right.stickX, -1.0f, 1.0f);
        s.ry = std::clamp(s.ry + right.stickY, -1.0f, 1.0f);
    } else if (g_thirdPerson.load() && aspect::gameplay_camera()) {
        s.rx = std::clamp(s.rx + right.stickX, -1.0f, 1.0f);  // third person: turns the game's camera, as on the GamePad
    } else if (ladder || lockOn) {
        g_turner.update(0, dt, c);  // on a ladder or ledge, or locked on, the view's base belongs to Link (below): the stick waits
    } else if (c.turn == Turn::Smooth) {
        g_smoothTurn.read = std::chrono::steady_clock::now();  // (turned by each frame: CameraOverride)
    } else {
        const float turn = g_turner.update(right.stickX, dt, c);
        g_head.turn(turn);  // (a snap: frame_correct turns Link's body with it every pass)
    }
    g_smoothTurn.allowed = c.turn == Turn::Smooth && !wheel && !g_baton.conducting() && !windCompass && !aiming &&
                           !telescope_view() && !command_mode() &&
                           !(g_thirdPerson.load() && aspect::gameplay_camera() && g_view.mode != ViewMode::Neck &&
                             !free_roam_head_turn(c)) &&
                           !ladder && !lockOn && !spin;
    // the body's facing (docs/VR_BODY_FOLLOW.md): in first-person play it is Link's while the game turns him (moving,
    // lock-on, attacks, items, events: his heading back into the tracking space), and follows the head while he
    // stands (link_executing then turns him with it); elsewhere (third person, menus) it follows the head for the
    // shoulders and swings as before
    g_head.stop_rig_turn();  // (set again below on a ladder or ledge or during a lock-on)
    if (haveHead) {
        const uint32_t l = g_link.link;
        const bool gameTurns = l && g_link.valid && g_head.calibrated() && first_person_play() &&
                               (!body_follow_proc(ld32(l + kCurProc)) || g_stickBack);  // (backwards: body_follows_head)
        const bool was = g_body.following;
        if (g_baton.conducting() && conducting_first_person(l)) {
            // conducting in first person: the body (and his head with it) faces where the hands are held, forward,
            // with no more slack than 5 degrees (asked for in the headset). The hands' places when conducting began,
            // not where they are now: the beat moves the right hand left and right, and the body would sway with it.
            // Checked before gameTurns: where the game counts conducting as normal play, that took his facing from
            // the game, which turns him round when he conducts (in VR: backwards; seen in the headset)
            float yaw = yaw_of(head.head.orientation);
            Vec3 at;
            const bool settled = g_baton.hands_centre(at);
            if (!settled && (left.active || right.active))
                at = left.active && right.active ? (left.grip.position + right.grip.position) * 0.5f
                     : left.active                ? left.grip.position
                                                  : right.grip.position;
            const Vec3 d = at - head.head.position;
            if ((settled || left.active || right.active) && std::sqrt(d.x * d.x + d.z * d.z) > 0.1f)
                yaw = std::atan2(-d.x, -d.z);  // (as yaw_of: forward -z)
            g_body.update(yaw, dt, 0);
            // (diagnostics) once a second while conducting: where the body is turned to, against Link's facing
            static auto lastLog = std::chrono::steady_clock::time_point{};
            if (const auto now = std::chrono::steady_clock::now(); now - lastLog > std::chrono::seconds(1)) {
                lastLog = now;
                const float deg = 180.0f / kPi;
                LOG("[vr] Wind Waker body: hands %.0f (%s), head %.0f, body %.0f -> Link should face %.0f; he faces %.0f "
                    "(model) %.0f (heading)",
                    double(yaw * deg), settled ? "settled" : "now", double(yaw_of(head.head.orientation) * deg),
                    double(g_body.yaw * deg), double(link_facing(g_map.heading, g_body.yaw) * deg),
                    double(s16_to_radians(int16_t(ld16(l + kShapeAngleY))) * deg),
                    double(s16_to_radians(int16_t(ld16(l + kHeading))) * deg));
            }
        } else if (spin) {
            // a spin attack or the Hurricane Spin: the view's base follows his model's facing round (turned each frame,
            // CameraOverride, fast enough to keep up with a turn in half a second), the body keeping the yaw it had when
            // the spin began, as on a ladder, so the head still looks round freely; when the spin ends he faces where he
            // began and the view is free again
            g_body.following = false;
            // (his model as drawn: the spin attack turns him in its animation and leaves his facing, shape_angle, as it
            // was; the Hurricane Spin adds its turn to the facing only at its end (procCutTurn, procCutRoll). Followed
            // by the line between his shoulders, the clavicles' origins, which the arm tracking never moves: its turn
            // since the spin began, added to the facing he began with. The facing itself if the joints are not there;
            // the view did not turn at all with it alone: reported in the headset, 2026-11-04)
            static bool spinWas = false;
            static float spinFacing0 = 0, spinShoulders0 = 0;
            static float spinDir = 0;  // the spin attack's way round: the game's sword's sweep (+1 / -1; 0 not yet)
            const float shapeFacing = s16_to_radians(int16_t(ld16(l + kShapeAngleY)));
            // (taken where his body is drawn, before Hide Link's body / arms fold the shoulders onto his neck: read
            // from his matrices here, both shoulders were one point and the view stayed still; play test, 2026-11-04)
            // (the sword first: the game's sword tip as his animation swings it round; the shoulders as drawn if not)
            const float swordYaw = g_gameSwordYaw.load(std::memory_order_relaxed);
            const float drawnShoulders = g_drawnShoulders.load(std::memory_order_relaxed);
            const bool bySword = std::isfinite(swordYaw);
            const float shoulders = bySword ? swordYaw : drawnShoulders;
            const bool haveShoulders = std::isfinite(shoulders);
            // (diagnostics: every few steps of a spin, both sources and his model's joints from the game's own matrices)
            {
                static int tick = 0;
                if (!g_spinActive) tick = 0;
                if (tick++ % 5 == 0) {
                    uint16_t n = 0;
                    const uint32_t body = matrices_of(ld32(l + kBodyModel), n);
                    Vec3 across{};
                    float y0 = NAN, y1 = NAN;
                    if (body && n > kClavicleJoints[1]) {
                        across = read_joint(body, kClavicleJoints[1]).pos - read_joint(body, kClavicleJoints[0]).pos;
                        y0 = yaw_of(read_joint(body, 0).rot);
                        y1 = yaw_of(read_joint(body, 1).rot);
                    }
                    LOG("[vr] spin diag: step %llu action 0x%X facing %.0f; sword %.0f; drawn shoulders %.0f; game matrices %u joints, "
                        "shoulders %.1f apart yaw %.0f, joint 0 yaw %.0f, joint 1 yaw %.0f", (unsigned long long)interp::logic_steps(),
                        ld32(l + kCurProc), double(shapeFacing * 180.0f / kPi), double(swordYaw * 180.0f / kPi),
                        double(drawnShoulders * 180.0f / kPi), unsigned(n),
                        double(length(across)), double(std::atan2(across.x, across.z) * 180.0f / kPi),
                        double(y0 * 180.0f / kPi), double(y1 * 180.0f / kPi));
                }
            }
            static float spinLast = 0;
            if (!g_spinActive) {
                spinDir = 0;
                g_spinActive = true;
                spinFacing0 = shapeFacing;
                spinShoulders0 = shoulders;
                spinWas = haveShoulders;
                spinLast = shoulders;
                g_spinTurned = 0;
                g_spinFromShoulders = haveShoulders;
                g_spinBySword = bySword;
            } else if (haveShoulders && spinWas) {
                g_spinTurned += wrap_radians(shoulders - spinLast);  // (diagnostics: the log at its end)
                spinLast = shoulders;
            }
            // The turn itself, as the game makes it (asked for: "when the sword animation starts, do a 360 turn at the
            // same speed as the sword's"; procCutTurn, procCutRoll):
            // - the spin attack (0x55): one whole turn over the animation's cutting frames, 3 to 18.5 of
            //   mFrameCtrlUnder[0] (the attack's cylinder armed, the kaiten-giri sound, the trail fading at 18.5), by its
            //   frame, so at the sword's own speed; the way the game's sword swept (else the Hurricane Spin's way, m34EC
            //   counting down)
            // - the Hurricane Spin (0x56): his facing plus m34EC, the turn the game adds to his model each step and into
            //   his facing at its end; its end (0x57): the facing
            constexpr uint32_t kFrameCtrlUnderFrame = 0x5898 + 4, kSpinTurn = 0x6934;  // (mFrameCtrlUnder[0].mFrame, m34EC)
            constexpr float kCutFirst = 3.0f, kCutLast = 18.5f;
            const uint32_t spinProc = ld32(l + kCurProc);
            float facing = shapeFacing;
            if (spinProc == 0x55) {
                if (spinDir == 0 && haveShoulders && spinWas && std::fabs(g_spinTurned) > 0.09f)
                    spinDir = g_spinTurned > 0 ? 1.0f : -1.0f;  // (the sword's sweep, once it has gone 5 degrees)
                const float frame = float(ldf32(l + kFrameCtrlUnderFrame));
                const float share = std::isfinite(frame) ? std::clamp((frame - kCutFirst) / (kCutLast - kCutFirst), 0.0f, 1.0f)
                                                         : 0.0f;
                facing = wrap_radians(spinFacing0 + (spinDir != 0 ? spinDir : -1.0f) * 2.0f * kPi * share);
            } else if (spinProc == 0x56) {
                facing = wrap_radians(shapeFacing + s16_to_radians(int16_t(ld16(l + kSpinTurn))));
            }
            g_head.set_rig_turn({true, false, rig_heading_for(facing, g_body.yaw), kSpinTurnResponse});
        } else if (ladder) {
            // on a ladder or a ledge the view's base turns until the body's facing is Link's (his model's: climbing
            // down or stepping off an edge the game turns him round to the ladder or wall; sliding along a ledge he
            // keeps facing the wall while he moves sideways); the body keeps the yaw it had when he got on, so the head
            // looks round freely and cannot undo it
            g_body.following = false;
            // (sidling along a wall: his animated head's yaw, which looks along the wall while his model faces out)
            const float facing = rig_facing(ld32(l + kCurProc), s16_to_radians(int16_t(ld16(l + kShapeAngleY))),
                                            g_link.headToEye);
            g_head.set_rig_turn({true, false, rig_heading_for(facing, g_body.yaw)});  // (turned each frame: CameraOverride)
        } else if (lockOn) {
            // locked on: the game turns Link to the target (his model's facing). The view's base turns, the short way
            // and eased (as on a ladder), until that facing maps onto the anchor, the head's yaw when the lock began;
            // the body's yaw stays Link's heading, as when the game turns him, so it reaches the anchor with the base.
            // The head's own turns change neither: it looks round freely, and the headset's pose is never touched
            float facing = s16_to_radians(int16_t(ld16(l + kShapeAngleY)));
            // in a parry's move (docs/VR_CONTROLS.md, "Parry attacks") towards the enemy itself, not his facing: he jumps
            // over it facing his take-off's way and lands behind it, where the view is to face its back to finish the
            // attack (asked for in the headset); turned faster, keeping up with the move
            const bool parry = parry_move(ld32(l + kCurProc));
            if (parry) {
                const uint32_t target = ld32(l + kLockOnActor);
                const Vec3 to = target ? ld_vec(target + kPos) - ld_vec(l + kPos) : Vec3{};
                if (target && finite(to) && (std::fabs(to.x) + std::fabs(to.z)) > 1.0f) facing = std::atan2(to.x, to.z);
            }
            g_head.set_rig_turn({true, true, rig_heading_for(facing, g_lockOn.anchor), parry ? 10.0f : 4.0f});  // (turned each frame: CameraOverride)
            g_body.set(body_yaw_of(g_link.heading, g_map.heading));
        } else if (gameTurns) {
            g_body.set(body_yaw_of(g_link.heading, g_map.heading));
        } else {
            // with Detached Arms the body also turns towards where the hands reach (the arms may leave the shoulders,
            // the body still follows them)
            float follow = yaw_of(head.head.orientation);
            if (c.detachedArms) {
                const bool both = left.active && right.active;
                const Vec3 mid = both ? (left.grip.position + right.grip.position) * 0.5f
                                      : left.active ? left.grip.position : right.grip.position;
                follow = body_follow_yaw(follow, left.active || right.active, mid - head.head.position);
            }
            // standing in first-person play it faces the head at once: no slack, no easing. The turn is about his eyes
            // (room_scale_move), so it no longer swings the view, which the slack was for. In every first-person mode,
            // seated or standing, with vr.roomScale on or off (that only moves him when you walk)
            // (for kAfterLockTurnSeconds after a lock-on ends he turns to the head smoothly, not at once: the head had
            // looked away from the target while he faced it, and the lock let go: he turned 155 degrees in one step, a
            // hitch at every release in a play test, 2026-11-04)
            constexpr float kAfterLockTurnSeconds = 1.0f;
            static float sinceLock = 1e9f;
            sinceLock = lockOn ? 0.0f : sinceLock + dt;
            if (l && g_link.valid && g_head.calibrated() && first_person_play() && body_follow_proc(ld32(l + kCurProc))) {
                if (sinceLock < kAfterLockTurnSeconds) g_body.set(turn_towards(g_body.yaw, follow, dt, 8.0f, 3.0f));
                else g_body.set(follow);
            }
            else
                g_body.update(follow, dt, c.bodyFollowDegrees * kPi / 180.0f);
        }
        static bool wasSpin = false;
        if (!spin) g_spinActive = false;
        if (spin != wasSpin) {
            wasSpin = spin;
            if (spin)
                LOG("[vr] spin attack: the view turns round with Link (action 0x%X)", l ? ld32(l + kCurProc) : 0u);
            else
                LOG("[vr] spin attack: over, the view is free again; it followed %s, %.0f degrees",
                    g_spinBySword ? "the game's sword" : g_spinFromShoulders ? "his shoulders" : "his facing (no sword, no shoulders)",
                    double(g_spinTurned * 180.0f / kPi));
        }
        static bool wasLadder = false;
        if (ladder != wasLadder) {
            wasLadder = ladder;
            if (ladder)
                LOG("[vr] %s: the view turns to face the way Link faces", sidle_proc(ld32(l + kCurProc)) ? "wall (his head)"
                    : hang_proc(ld32(l + kCurProc)) ? "ledge" : "ladder");
            else
                LOG("[vr] ladder/ledge: the view is free again");
        }
        // WWHD_VR_TRACE_LEDGE=1: twice a second on a ladder or ledge, Link's action, position, facing and travel and
        // the view's base, the head's own yaw and the yaw they make together (all degrees)
        static const bool traceLedge = [] { const char* e = std::getenv("WWHD_VR_TRACE_LEDGE"); return e && *e == '1'; }();
        static int ledgeTick = 0;
        if (traceLedge && ladder && ++ledgeTick % 45 == 1) {
            const float deg = 180.0f / kPi, headYaw = yaw_of(head.head.orientation);
            LOG("[vr] ledge: proc 0x%X at %.0f %.0f %.0f facing %.0f travel %.0f frame %.0f; base %.0f body %.0f head %.0f "
                "view %.0f",
                ld32(l + kCurProc), double(g_link.pos.x), double(g_link.pos.y), double(g_link.pos.z),
                double(s16_to_radians(int16_t(ld16(l + kShapeAngleY))) * deg),
                double(s16_to_radians(int16_t(ld16(l + kHeading))) * deg), double(g_link.heading * deg),
                double(g_map.heading * deg), double(g_body.yaw * deg), double(headYaw * deg),
                double(wrap_radians(g_map.heading + headYaw) * deg));
        }
        static const bool trace = [] { const char* e = std::getenv("WWHD_VR_TRACE_BODY"); return e && *e == '1'; }();
        if (trace && g_body.following != was)
            LOG("[vr] body: %s (head %.0f degrees from it)", g_body.following ? "follows the head" : "faces the head",
                double(wrap_radians(yaw_of(head.head.orientation) - g_body.yaw) * 180.0f / kPi));
    }
    // the TV's layouts outside normal play: the menu scenes' (title, file select) and the text and textboxes of
    // conversations and cutscenes drawn smaller (as if farther), the text optionally moved up or down; the gameplay
    // HUD keeps its size
    const bool gameplay = aspect::gameplay_or_conducting();  // (a conversation in first person: its text, shrunk)
    const bool talk = !gameplay && talk_first_person();       // (its text held in the world: CameraOverride)
    const bool menu = !gameplay && menu_stage(stage_name());
    // the telescope: its eyepiece (the game's mask: black around a round view, the zoom gauge) at full size and
    // enlarged until its black covers the whole eye picture, which is taller than the 16:9 layout space
    const bool scope = telescope_view();
    // a Picto Box (docs/VR_PICTO_BOX.md): its viewfinder (the black frame around the picture's window, the zoom gauge,
    // the count) at vr.pictoBoxSize of its full size, centred (picto_frame_scale; full size put the zoom gauge outside
    // what the lenses show). The photo is the part inside the frame (aspect.cpp), so it shrinks with it. No eyepiece fill
    const bool picto = !scope && picto_view();
    float layoutScale = picto ? picto_frame_scale() : gameplay ? 1.0f : 1.0f / (menu ? c.menuZoomOut : c.textZoomOut);
    // (2026-11-14, players: "when you play a song in first person the UI is too close to the player they can't read the
    // full screen so move it away further") while Link conducts, the layouts (the bar of notes and beat, a song's
    // message) at vr.batonUiSize of their size, as if farther away
    // (2026-11-14, asked for: "when the player uses the windwaker and the attempt fails, the dialog box telling you it
    // didnt work appears off screen, have it show up in the center like the rest of the wind waker UI") A failed song
    // stops the metronome (conducting) while Link is still in the Wind Waker's actions (TactWait 0x9A, TactPlay 0x9B):
    // its message was drawn at the flat screen's full size, the box at its bottom below the view. The song's size holds
    // while he is in those actions too (a conversation's text there as well: held where you look, at that size)
    const uint32_t tactProc = g_link.valid && g_link.link ? ld32(g_link.link + kCurProc) : 0;
    const bool inTact = tactProc == 0x9A || tactProc == 0x9B;
    if (!scope && !picto && ((gameplay && conducting()) || ((gameplay || talk) && inTact))) {
        layoutScale = std::clamp(c.batonUiSize, 0.3f, 1.0f);
        static bool loggedTactOnly = false;
        if (!conducting() && !loggedTactOnly) {
            loggedTactOnly = true;
            LOG("[vr] Wind Waker: a message with the metronome stopped (action 0x%X): drawn at the song screen's size %.2f",
                tactProc, double(layoutScale));
        }
    }
    if (scope) {
        // (2026-11-14, players: "too zoomed in and can't see the controls for it") the eyepiece (its round view, the zoom
        // gauge, the stick prompts) at vr.telescopeSize of its full size, centred, as the Picto Box's viewfinder: it had
        // been enlarged until its black covered the whole eye picture (about 1.9 times on a PS VR2's) and then taken at
        // 0.85 of that, so the gauge and the prompts were outside what the lenses show. Outside the layout's area the eye
        // copies fill black, as round the Picto Box's frame (the shares are of the UI layer's image: the drawn field)
        layoutScale = std::clamp(c.telescopeSize, 0.5f, 1.0f);
        Fov f;
        const float uiAspect = projection(f) ? std::max(0.5f, fov_aspect(f))
                               : eye_image_aspect() > 0 ? std::max(0.5f, eye_image_aspect()) : 16.0f / 9.0f;
        const float cover = std::max(1.0f, (16.0f / 9.0f) / uiAspect);  // the layout's height share is 1/cover
        // (2026-11-14 in the headset: "telescope needs more black fill it doesn't fully cover everything yet") only a
        // square round the round view is copied (as wide as it is tall, in the drawn field's tangents): the game's mask
        // leaves the 16:9 screen's sides beside the circle open, which showed the world there
        // (and 2026-11-14 again: "need more black to fill openings on top and bottom between the telescope UI and our black
        // fill": the game's mask does not reach the 16:9 screen's top and bottom either) the square is kScopeSquare of
        // the screen's height, round the round view
        constexpr float kScopeSquare = 0.88f;
        const float eh = std::min(1.0f, kScopeSquare * layoutScale / cover);
        float ew = std::min(1.0f, layoutScale * (uiAspect >= 16.0f / 9.0f ? (16.0f / 9.0f) / uiAspect : 1.0f));
        if (projection(f) && std::tan(f.right) > 0 && std::tan(f.up) > 0)
            ew = std::min(ew, eh * std::tan(f.up) / std::tan(f.right));
        set_eyepiece(ew, eh);
    } else if (picto) {
        // the viewfinder at its smaller size: outside the layout's area the eye copies fill black, as around the
        // telescope's eyepiece, so the frame's black reaches the edges of the view (the 3D window around the smaller
        // frame no longer shows; seen in the headset)
        // (the shares are of the UI layer's image, where the viewfinder is drawn: the drawn field's shape, which the
        // eye copies place per eye, vr_vulkan.cpp eye_part)
        Fov f;
        const float uiAspect = projection(f) ? std::max(0.5f, fov_aspect(f))
                               : eye_image_aspect() > 0 ? std::max(0.5f, eye_image_aspect()) : 16.0f / 9.0f;
        const float cover = std::max(1.0f, (16.0f / 9.0f) / uiAspect);  // the layout's height share is 1/cover
        set_eyepiece(std::min(1.0f, layoutScale * (uiAspect >= 16.0f / 9.0f ? (16.0f / 9.0f) / uiAspect : 1.0f)),
                     std::min(1.0f, layoutScale / cover));
    } else {
        set_eyepiece(0, 0);
    }
    set_layout_scale(layoutScale);
    // (a conversation in first person, a song's lesson too: both offsets set each frame by CameraOverride, talk_text_anchor)
    if (ui::pad_sets_layout_offsets(talk_first_person())) {
        set_layout_offset_y(gameplay || menu || scope || picto ? 0.0f : c.textHeight);
        set_layout_offset_x(0.0f);
    }
    static int lastKind = -1;
    static uint64_t g_textSince = 0;
    static bool g_textShot = false;
    const int kind = scope ? 3 : picto ? 4 : gameplay ? 0 : menu ? 1 : 2;
    if (kind != lastKind) {
        lastKind = kind;
        LOG("[vr] layouts: %s, drawn at %.2f of their size (frame %llu)",
            kind == 3 ? "telescope eyepiece" : kind == 4 ? "Picto Box viewfinder" : kind == 0 ? "gameplay HUD" : kind == 1 ? "menu scene" : "conversation / cutscene text", double(layoutScale),
            static_cast<unsigned long long>(interp::logic_steps()));
        g_textSince = interp::logic_steps();
        g_textShot = false;
    }
    // test: WWHD_VR_SHOT_TEXT=1 takes a screenshot 2 s into each conversation or cutscene (its text typed out)
    static const bool shotText = [] { const char* e = std::getenv("WWHD_VR_SHOT_TEXT"); return e && *e == '1'; }();
    if (shotText && kind == 2 && !g_textShot && g_textSince > 600 && interp::logic_steps() >= g_textSince + 60) {
        g_textShot = true;
        screenshot::request();
    }
}

// ---- movement angle
// (a player's report, 2026-11-14: "when they release from the rope swing ... they dont fly far enough to make it to the
// next rope") On a rope the game builds the swing from the stick pushed forward or back of the way Link faces (within
// about 45 degrees: procRopeSwing's getDirectionFromAngle 0 or 1), and turns him round the rope with the stick to either
// side; his release flies 15 x and rises 30 x the swing's share of its most. In first person the stick's forward was the
// head's: with the view turned away from him (the player's log: smooth turns while on the rope), forward read as a side
// and turned him instead of swinging, so the swing stayed small. On a rope the stick is taken from the way he faces:
// forward and back always swing him, the sides turn him, wherever you look. Hanging, climbing and swinging
// (ROPE_SWING 0x78 .. ROPE_MOVE 0x7D, ROPE_UP_HANG 0x7F); not the rope's throw and catch
bool rope_stick_proc(uint32_t proc) { return (proc >= 0x78 && proc <= 0x7D) || proc == 0x7F; }
// (2026-12-01, the owner: "when i was climbing and i look with my head to the left or right and try to climb up, link stops,
// he should still be able to climb regardless of where i am looking, same thing happens when we pull and push boxes") the
// same for the actions where the stick's direction is read against the way Link faces a wall or a box: up the stick is
// up the wall or into the box, wherever you look. Hanging from a ledge (daPyProc_HANG_* 0x2B .. 0x31), pushing and
// pulling (PUSH_PULL_WAIT 0x32, PUSH_MOVE 0x33, PULL_MOVE 0x34: their _init functions 023ECF74, 0243D06C, 0243D118 pass
// these to commonProcInit 023DFDD8), a ladder (LADDER_* 0x38 .. 0x3C) and a vine wall (CLIMB_UP_START 0x3D,
// CLIMB_DOWN_START 0x3E, CLIMB_MOVE_UP_DOWN 0x3F, CLIMB_MOVE_SIDE 0x40: 02418530, 023F7AB0, 02418008, 0242924C).
// WWHD_VR_WALL_STICK=0: the head's heading there as before
bool wall_stick_proc(uint32_t proc) {
    static const bool on = [] { const char* e = std::getenv("WWHD_VR_WALL_STICK"); return !(e && *e == '0'); }();
    return on && ((proc >= 0x2B && proc <= 0x34) || (proc >= 0x38 && proc <= 0x40));
}
// (a player's report with a video and logs, 2026-11-14, "Rope Stuck 2": in first person Link let go but stayed on the
// rope; 3rd person jumped off every time. The log: let go at full speed, then "rope: swinging" again within a step or
// two) Falling, the game catches any rope his body touches (changeRopeSwingProc), the one he let go of included. As he
// left it the stick went back to the head's heading: with the view turned from the way he flew, the held stick steered
// him back or across, into the rope he had just left. Until he lands or catches something (kRopeAirSteps at most), the
// stick stays with the way he faces, as on the rope: held forward, he goes on the way he jumped
constexpr uint64_t kRopeAirSteps = 45;  // (1.5 s)
uint64_t g_ropeAirUntil = 0;
bool rope_air_stick(uint32_t proc) { return proc == 0x27 && interp::logic_steps() < g_ropeAirUntil; }
// (a player's video and log, 2026-11-14, "Rope Stuck Test 2": the stick above did not help. The log: A let him go each
// time (fall, forward 15, rising 27.5), and in 4 of 6 jumps "caught a rope again" 1 or 2 steps later: still touching
// the rope he left, the fall's catch (changeRopeSwingProc: any rope his body cylinder touches, the game keeping no
// note of the one just left) took him straight back onto it, and he swung on it again. Asked for: "A should allow the
// player to jump off the rope every time".) In first person, for kRopeAirSteps after letting go, the rope he let go of
// is not caught (another rope is, as before)
constexpr uint32_t kRopeKeepActor = 0x65A8 + 4;  // daPy_lk_c::mActorKeepRope.mActor (the rope he holds)
constexpr uint32_t kLinkCyl = 0x765C;             // daPy_lk_c::mCyl (dCcD_Cyl): his body's collider
constexpr uint32_t kCylCo = 0xDC;                 // dCcD_GObjInf::mGObjCo
uint32_t g_ropeHeld = 0, g_ropeLeft = 0;
bool rope_catch_blocked(Cpu* cpu, uint32_t link) {
    if (!running() || !cpu || !link || !g_ropeLeft || g_thirdPerson.load()) return false;
    if (interp::logic_steps() >= g_ropeAirUntil) return false;
    const Cpu saved = *cpu;
    const bool hit = guest_call(cpu, GC(0x02516464), {link + kLinkCyl}) & 0xFF;  // dCcD_GObjInf::ChkCoHit
    const uint32_t actor = hit ? guest_call(cpu, GC(0x02515BBC), {link + kLinkCyl + kCylCo}) : 0;  // GetCoHitAc
    *cpu = saved;
    if (!actor || actor != g_ropeLeft) return false;
    static uint64_t lastLog = ~0ull;
    if (g_ropeAirUntil != lastLog) {
        lastLog = g_ropeAirUntil;
        LOG("[vr] rope: not caught again by the rope he let go of (first person; the jump takes him off it)");
    }
    return true;
}
// (a vine wall: the way Link faced as he took hold, controlled_angle_hook; off as soon as he is in any other action)
bool g_onVine = false;
int16_t g_vineFacing = 0;
int16_t controlled_angle_hook(int16_t original) {
    if (!running()) return original;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_link.valid || !g_link.link || ld32(g_link.link + kCurProc) < 0x3D || ld32(g_link.link + kCurProc) > 0x40)
        g_onVine = false;
    if (!g_head.calibrated() || !g_haveWanted || !g_haveCameraHeading || !aspect::gameplay_camera()) return original;
    if (g_thirdPerson.load()) return original;  // third person: the stick moves relative to the game's camera
    if (!g_stickPushed) {
        // the stick is released: the game's angle follows its camera; learn the constant between the two
        const int16_t measured = int16_t(uint16_t(original) - uint16_t(radians_to_s16(g_cameraHeading)));
        const int16_t snapped = snap_angle_offset(measured);
        if (snapped == measured || (uint16_t(snapped) & 0x3FFF) == 0) {
            if (!g_haveAngleOffset || snapped != g_angleOffset)
                LOG("[vr] movement: the game's angle is the camera's heading + 0x%04X", unsigned(uint16_t(snapped)));
            g_angleOffset = snapped;
            g_haveAngleOffset = true;
        }
    }
    if (!g_haveAngleOffset) return original;
    if (g_link.valid && g_link.link &&
        (rope_stick_proc(ld32(g_link.link + kCurProc)) || rope_air_stick(ld32(g_link.link + kCurProc))))
        return controlled_angle(s16_to_radians(int16_t(ld16(g_link.link + kShapeAngleY))), g_angleOffset);
    if (g_link.valid && g_link.link && wall_stick_proc(ld32(g_link.link + kCurProc))) {
        static uint32_t loggedProc = 0;
        const uint32_t proc = ld32(g_link.link + kCurProc);
        if (proc != loggedProc) {
            loggedProc = proc;
            LOG("[vr] movement: action 0x%X (%s): the stick from the way Link faces, wherever you look", proc,
                proc <= 0x31 ? "a ledge" : proc <= 0x34 ? "pushing or pulling" : proc <= 0x3C ? "a ladder" : "a vine wall");
        }
        // (2026-12-05, a player's report with a video and log: "In first person you can't move left or right on the vines
        // in the Earth Temple ... up and down though"; third person works. The log: CLIMB_MOVE_SIDE 0x40 entered 15 times,
        // each followed by CLIMB_MOVE_UP_DOWN 0x3F, and "faced past 100 degrees from the view ... action 0x40") on a vine
        // wall the stick is read against the way Link faced when he took hold of it (the wall), kept until he leaves it:
        // read against his facing now, his body turning in the side move turned the stick's left or right into up or down,
        // and the side move ended at once. WWHD_VR_VINE_LATCH=0: his facing now, as before
        static const bool vineLatch = [] { const char* e = std::getenv("WWHD_VR_VINE_LATCH"); return !(e && *e == '0'); }();
        const bool vine = proc >= 0x3D && proc <= 0x40;
        if (vineLatch && vine) {
            if (!g_onVine) {
                g_onVine = true;
                g_vineFacing = int16_t(ld16(g_link.link + kShapeAngleY));
                LOG("[vr] movement: on a vine wall: the stick kept to the way Link faced as he took hold (%.0f degrees) "
                    "until he leaves it", double(g_vineFacing) * 180.0 / 32768.0);
            }
            return controlled_angle(s16_to_radians(g_vineFacing), g_angleOffset);
        }
        return controlled_angle(s16_to_radians(int16_t(ld16(g_link.link + kShapeAngleY))), g_angleOffset);
    }
    return controlled_angle(g_wantedHeading, g_angleOffset);
}
// (diagnostics, with the rope's stick above) once a step: the swing on a rope (mProcVar2 +0x691A, of 12000 at most, 1500
// on a special rope) and, when Link lets go of a swinging rope, how big it was and how fast he leaves
void rope_swing_watch(uint32_t link) {
    static uint32_t lastProc = 0;
    static int16_t lastSwing = 0, peak = 0;
    static uint64_t lastStep = ~0ull;
    const uint64_t step = interp::logic_steps();
    if (step == lastStep || !link) return;
    lastStep = step;
    const uint32_t proc = ld32(link + kCurProc);
    static uint64_t letGoAt = 0;
    if (proc != 0x27 && step >= 1) g_ropeAirUntil = std::min(g_ropeAirUntil, step);  // (landed or caught: ended)
    if (proc == 0x78) {
        const int16_t swing = int16_t(ld16(link + 0x691A));
        if (lastProc != 0x78) {
            if (letGoAt && step - letGoAt <= 15)
                LOG("[vr] rope: caught a rope again %llu steps after letting go (%s)", (unsigned long long)(step - letGoAt),
                    g_thirdPerson.load() ? "third person" : "first person");
            letGoAt = 0;
            peak = 0;
            LOG("[vr] rope: swinging (%s)", g_thirdPerson.load() ? "third person: the stick from the game's camera"
                                                                 : "first person: the stick from the way Link faces");
        }
        peak = std::max(peak, swing);
        lastSwing = swing;
        g_ropeHeld = ld32(link + kRopeKeepActor);
    } else if (lastProc == 0x78 && !rope_stick_proc(proc)) {
        LOG("[vr] rope: let go with the swing at %d (%.0f%% of 12000; the biggest this swing %d): forward speed %.1f, "
            "rising %.1f (action 0x%X)", int(lastSwing), double(lastSwing) / 120.0, int(peak),
            double(float(ldf32(link + kSpeedF))), double(float(ldf32(link + kSpeed + 4))), proc);
        letGoAt = step;
        if (proc == 0x27 && !g_thirdPerson.load()) {
            g_ropeAirUntil = step + kRopeAirSteps;
            g_ropeLeft = g_ropeHeld;  // (not caught again by it: rope_catch_blocked)
        }
    }
    // (2026-12-03, the owner: "i still can't climb on top of the peg") each change between rope actions (0x77..0x7F),
    // with what the top's check reads (f_02434120: Link's facing, mShapeAngle.y +0x32A, within 45 degrees of the face
    // found above him, and the flag +0x69C0 that allows it), the view's heading, the left grip (the turn to the view,
    // rope_turn_to_view: hanging or climbing 0x79..0x7B with it held) and the stick: one line a change, no cost between
    {
        const bool ropeNow = proc >= 0x77 && proc <= 0x7F, ropeWas = lastProc >= 0x77 && lastProc <= 0x7F;
        if (proc != lastProc && (ropeNow || ropeWas)) {
            static int logged = 0;
            if (logged++ < 200) {
                const float facing = float(int16_t(ld16(link + kShapeAngleY))) * 180.0f / 32768.0f;
                float look = NAN;
                xr::Views v;
                if (g_head.calibrated() && game_views(display_time(), v))
                    look = float(radians_to_s16(wrap_radians(g_map.heading + yaw_of(v.head.orientation)))) * 180.0f / 32768.0f;
                float off = look - facing;
                off = std::fmod(off + 540.0f, 360.0f) - 180.0f;
                LOG("[vr] rope: action 0x%X -> 0x%X (%s): Link faces %.0f degrees, the view %.0f (%.0f apart); left grip %s; "
                    "stick %.2f,%.2f; the top's allowed flag %u; Link at height %.1f", lastProc, proc,
                    proc == 0x7F ? "onto the top" : proc == 0x7A ? "climbing up" : proc == 0x7B ? "climbing down"
                    : proc == 0x79 ? "hanging still" : proc == 0x78 ? "swinging" : proc == 0x77 ? "taking hold" : ropeNow ? "on the rope" : "off the rope",
                    double(facing), double(look), double(off), g_gripLatch[0].closed ? "held (turning him to the view while hanging or climbing)" : "open",
                    double(g_input.hand[0].stickX), double(g_input.hand[0].stickY), unsigned(ld32(link + 0x69C0)),
                    double(float(ldf32(link + kPos + 4))));
            }
        }
    }
    lastProc = proc;
}

// the left grip held on a rope in first person: Link turns to where you look (vr_locomotion.h rope_turn), before his
// logic. Only his facing: his way of moving (current.angle) is the game's there
void rope_turn_to_view(uint32_t link) {
    if (!first_person_play() || !g_head.calibrated() || !g_link.valid || link != g_link.link) return;
    if (!rope_turn_proc(ld32(link + kCurProc)) || !g_gripLatch[0].closed) return;
    xr::Views v;
    if (!game_views(display_time(), v)) return;
    const float look = g_map.heading + yaw_of(v.head.orientation);
    if (!std::isfinite(look)) return;
    const uint16_t to = uint16_t(rope_turn(int16_t(ld16(link + kShapeAngleY)), radians_to_s16(wrap_radians(look))));
    st16(link + kShapeAngleY, to);
    st16(kKeptShapeAngleY, to);
}

// ---- arms
bool shield_hand(const Joint& to, const Config& c, int d, Quat& handRot);  // (below: the shield hand on its handle)
void link_arms(uint32_t link) {
    GameWorkTimer workTimer(GameWork::Arms);  // (docs/VR_PERFORMANCE.md: the VR work on the game thread)
    if (!running() || !link) return;
    const Config c = config();
    std::lock_guard<std::mutex> lock(g_mutex);
    const uint32_t model = ld32(link + kBodyModel);
    const uint32_t block = model ? ld32(model + kMtxBlock) : 0;
    const uint32_t mtx = block ? ld32(block + kMtxBlockMatrices) : 0;
    if (!mtx || ld16(block + 0x2C) <= 12) return;
    auto read = [&](int j) {
        float m[12];
        for (int i = 0; i < 12; ++i) m[i] = float(ldf32(mtx + j * 48 + i * 4));
        return joint_from_matrix(m);
    };
    auto write = [&](int j, const Joint& joint) {
        float m[12];
        matrix_from_joint(joint, m);
        for (int i = 0; i < 12; ++i) stf32(mtx + j * 48 + i * 4, m[i]);
    };
    if (g_armsCheckedLink != link) {
        // the joint numbers must give two arms of believable bone lengths (game units; Link's arm is about 30)
        g_armsCheckedLink = link;
        g_armsOk = true;
        g_hingeLocal[0] = g_hingeLocal[1] = {};
        for (const auto& a : kArmJoints) {
            const ArmJoints arm{read(a[0]), read(a[1]), read(a[2])};
            const float u = length(arm.lower.pos - arm.upper.pos), l = length(arm.hand.pos - arm.lower.pos);
            LOG("[vr] arm joints %d/%d/%d: upper arm %.1f, forearm %.1f units", a[0], a[1], a[2], double(u), double(l));
            g_armsOk = g_armsOk && plausible_arm(arm, 3.0f, 80.0f);
        }
        if (!g_armsOk) LOG("[vr] Link's arm joints do not look like arms: the arms keep the animation");
        if (g_armsOk) {
            set_link_arm_length(0.5f * (length(read(kArmJoints[0][1]).pos - read(kArmJoints[0][0]).pos) +
                                        length(read(kArmJoints[0][2]).pos - read(kArmJoints[0][1]).pos) +
                                        length(read(kArmJoints[1][1]).pos - read(kArmJoints[1][0]).pos) +
                                        length(read(kArmJoints[1][2]).pos - read(kArmJoints[1][1]).pos)));
            LOG("[vr] world scale %.1f units per metre%s", double(world_scale()),
                vr::config().matchLinkBody ? " (matched to Link's arms)" : "");
        }
        // the clavicles: a short bone from them to each upper arm (else the shoulders stay as animated)
        g_claviclesOk = g_armsOk;
        for (int side = 0; side < 2; ++side) {
            const float d = length(read(kArmJoints[side][0]).pos - read(kClavicleJoints[side]).pos);
            LOG("[vr] clavicle joint %d: %.1f units to the upper arm", kClavicleJoints[side], double(d));
            g_claviclesOk = g_claviclesOk && std::isfinite(d) && d > 1.0f && d < 25.0f;
        }
        if (g_armsOk && !g_claviclesOk) LOG("[vr] the clavicles do not check out: the shoulders keep the animation");
    }
    // The hands' frames (the wrists' straight line, controller to hand, the mirror between the hands) are measured
    // from his idle pose, and only once his shoulders stand clearly apart across his heading. Measured on the Link's
    // first step after a scene change, he could be mid-turn (action 0x89, turned 180 degrees at once) with his
    // shoulders 3 units apart: the mirror read -0.74 0.67 0.51 (an idle pose reads 1 -1 1), passed as clear, and both
    // hands held the sword and shield turned the wrong way round until the next scene (headset, 2026-11-11). Until a
    // clear pose comes, the last good measurement is kept.
    if (g_armsOk && g_armsPosedLink != link) {
        const Vec3 right = heading_right(s16_to_radians(int16_t(ld16(link + kHeading))));
        const Vec3 at = ld_vec(link + kPos);
        const float a = dot(read(kArmJoints[0][0]).pos - at, right);
        const float b = dot(read(kArmJoints[1][0]).pos - at, right);
        const bool apart = std::isfinite(a) && std::isfinite(b) && std::fabs(a - b) > 20.0f && std::fabs(a - b) < 60.0f;
        // the hands' frames mirrored: Link's left hand's axes reflected across his body against his right hand's (an
        // idle pose reads each axis within 0.1 of 1 or -1; under 0.8 the hands are not in it)
        const Joint l = read(kArmJoints[0][2]), r = read(kArmJoints[1][2]);
        float dots[3];
        for (int ax = 0; ax < 3; ++ax) {
            const Vec3 e{ax == 0 ? 1.0f : 0.0f, ax == 1 ? 1.0f : 0.0f, ax == 2 ? 1.0f : 0.0f};
            Vec3 la = rotate(l.rot, e);
            la = la - right * (2.0f * dot(la, right));
            dots[ax] = dot(la, rotate(r.rot, e));
        }
        // (2026-11-13) an idle pose reads each axis within 0.1 of 1 or -1: clear only at 0.9 and more, and for the first
        // measurement of a session too. With 0.8 a Quest 3S player's hands were measured from a pose reading 0.82 -0.87
        // 0.95 after a scene change, and a PC player's first one from -0.49 0.48 0.88 (taken as the first, unclear): the
        // controllers' rotation onto the hands was then off by tens of degrees ("palms down, hands horizontal while I
        // hold the controllers upright") until the next scene. Until a clear pose comes the arms keep the animation (the
        // first time) or the last good measurement (after)
        constexpr float kClearMirror = 0.9f;
        const bool clear = std::fabs(dots[0]) > kClearMirror && std::fabs(dots[1]) > kClearMirror &&
                           std::fabs(dots[2]) > kClearMirror;
        if (!apart || !clear) {
            if (g_armsWaitLink != link)
                LOG("[vr] hands: not measured yet (shoulders %.1f and %.1f units to Link's right; mirror %.2f %.2f %.2f): "
                    "not his idle pose, the last measurement kept until it is", double(a), double(b), double(dots[0]),
                    double(dots[1]), double(dots[2]));
            g_armsWaitLink = link;
        } else {
            g_armsPosedLink = link;
            // which set is his left arm: its shoulder lies to the left of his heading (else the controllers would
            // drive the opposite arms and the elbows bend to the inside)
            const bool swapped = a > b;
            g_jointSet[0] = swapped ? 1 : 0;
            g_jointSet[1] = swapped ? 0 : 1;
            LOG("[vr] arm sides: joints %d %.1f, joints %d %.1f units to Link's right: left arm %d", kArmJoints[0][0],
                double(a), kArmJoints[1][0], double(b), kArmJoints[g_jointSet[0]][0]);
            // each hand's straight-wrist direction: the forearm's, in the hand joint's frame (his idle pose)
            const Vec3 fwdIdle = heading_dir(s16_to_radians(int16_t(ld16(link + kHeading))));
            const float clearness = std::min({std::fabs(dots[0]), std::fabs(dots[1]), std::fabs(dots[2])});
            const bool clearest = clear && clearness > g_idleForeClear;
            if (clearest) g_idleForeClear = clearness;
            for (int set = 0; set < 2; ++set) {
                const Joint hand = read(kArmJoints[set][2]), fore = read(kArmJoints[set][1]);
                if (clearest) {
                    g_idleForeRot[set] = normalize(conjugate(hand.rot) * fore.rot);
                    g_idleForePos[set] = rotate(conjugate(hand.rot), fore.pos - hand.pos);
                    LOG("[vr] Power Bracelets: the %s forearm's place on the hand from his idle pose (clear %.2f): %.1f units "
                        "from it", set ? "right" : "left", double(clearness), double(length(g_idleForePos[set])));
                }
                g_wristStraight[set] = normalize(rotate(conjugate(hand.rot), normalize(hand.pos - fore.pos)), {0, 0, 1});
                g_handLevelUp[set] = level_hand_up(hand.rot, g_wristStraight[set], fwdIdle);
                g_ctrlToHand[set] = controller_to_hand(level_hand(hand.rot, g_wristStraight[set], fwdIdle), fwdIdle);
                g_ctrlToHandOk[set] = std::isfinite(g_ctrlToHand[set].x) && std::isfinite(g_ctrlToHand[set].w);
            }
            if (clear) {
                g_mirrorSign = {dots[0] > 0 ? 1.0f : -1.0f, dots[1] > 0 ? 1.0f : -1.0f, dots[2] > 0 ? 1.0f : -1.0f};
                g_mirrorKnown = true;
            }
            LOG("[vr] hands mirrored: axes %.2f %.2f %.2f%s", double(dots[0]), double(dots[1]), double(dots[2]),
                clear ? "" : " (not clear: the right hand's grip is not mirrored)");
        }
    }
    // Link's position and heading for this step. This hook runs inside his execute, before link_executed records
    // them in g_link: g_link.pos is still the step before. Measuring his head, shoulders and the arms' targets
    // against it put everything one step's travel behind him while he moved (measured with WWHD_VR_TRACE_LAG: the
    // hands' targets 17 to 23 cm behind the controllers while running, under 1 cm standing).
    const Vec3 stepPos = ld_vec(link + kPos);
    const float stepHeading = link_frame_heading(link);
    // third person: no motion controls, the arms play the game's animation (they fade over 0.15 s, as on a lost
    // controller, and back in first person)
    // Link's body held steady against the eyes in first person. The camera's eye height and forward offset are held
    // through the stride (the camera does not move on its own), but the running animation lifts and drops his whole
    // skeleton with every stride: under a still camera his body bobbed and shook while he moved (reported in the
    // headset). After his animation (this hook runs right after his model's calc) and before the arms and what the
    // game attaches to his hands, the skeleton is moved as a whole so his head joint stays at a settled place in his
    // own frame (his position and heading): through the stride's bob (measured 8 to 17 units a second; a 9-unit dead zone),
    // following real changes of posture over 0.3 s. Only where his bones are drawn changes, never his position,
    // collision or animation; third person and events show the game's own.
    // Not while he crouches or crawls (daPyProc CROUCH_DEFENSE 0x0C to CRAWL_END 0x12): this runs inside his model's calc
    // (jointCB1), and the game then takes his head's top from the head joint moved here (execute: mpCLModel->calc,
    // mHeadTopPos from CL_JNT_HEAD_JNT + 40, checkRoofRestart at once). Ducking into a crawl the head drops fast and the
    // hold, lagging 0.3 s, lifted the skeleton up to 12 units: in a crawl tunnel his head's top was then above the
    // roof and the game's roof check voided him out mid-crawl (CRAWL_MOVE 0x10; it skips only the crawl's start and
    // end), a quarter heart lost: the owner's logs, the Windfall rat holes (stage Pnezumi) 2026-12-04 and 2026-12-06.
    // The view follows those postures anyway (eye_height_follows); the hold starts afresh after them
    const uint32_t holdProc = ld32(link + kCurProc);
    const bool lowPosture = holdProc >= 0x0C && holdProc <= 0x12;
    if (lowPosture && g_bodySeeded) {
        g_bodySeeded = false;
        LOG("[vr] body hold: off while Link crouches or crawls (action 0x%X): his head as the game animates it, for its "
            "roof check", holdProc);
    }
    if (running() && play_view() && !g_thirdPerson.load() && !c.showBody && !lowPosture) {
        const uint16_t n = ld16(block + 0x2C);
        const Vec3 head = read(kHeadJointIndex).pos;
        const Vec3 fwd = heading_dir(stepHeading), right = heading_right(stepHeading);
        const Vec3 rel = head - stepPos;
        const Vec3 local{dot(rel, right), rel.y, dot(rel, fwd)};
        if (finite(local) && n > kHeadJointIndex && n <= 64) {
            if (!g_bodySeeded || g_bodyLink != link) {
                g_bodyHold.reset(local);
                g_bodySeeded = true;
                g_bodyLink = link;
            }
            g_bodyHold.update(local, 9.0f, kStepSeconds, 0.3f);
            const Vec3 held = g_bodyHold.value;
            Vec3 d = right * (held.x - local.x) + Vec3{0, held.y - local.y, 0} + fwd * (held.z - local.z);
            // at most 12 units, scaled rather than skipped (skipping a larger one, while the hold catches up with a
            // lean into a run, made the body jump between moved and not)
            if (length(d) > 12.0f) d = d * (12.0f / length(d));
            static const bool traceBody = [] { const char* e = std::getenv("WWHD_VR_TRACE_HAND"); return e && *e == '1'; }();
            if (traceBody) {
                static float lo = 1e9f, hi = -1e9f, worst = 0;
                static int m = 0;
                lo = std::min(lo, local.y);
                hi = std::max(hi, local.y);
                worst = std::max(worst, length(d));
                if (++m == 30) {
                    LOG("[vr] body trace: the animation's head rose and fell %.2f units in a second; moved back by up to %.2f",
                        double(hi - lo), double(worst));
                    m = 0; lo = 1e9f; hi = -1e9f; worst = 0;
                }
            }
            if (finite(d) && length(d) > 1e-4f) {
                for (uint32_t i = 0; i < n; ++i) {
                    const uint32_t at = mtx + i * 48;
                    stf32(at + 12, float(ldf32(at + 12)) + d.x);
                    stf32(at + 28, float(ldf32(at + 28)) + d.y);
                    stf32(at + 44, float(ldf32(at + 44)) + d.z);
                }
                st16(block + kMtxBlockFlags, uint16_t(ld16(block + kMtxBlockFlags) | kMatricesChanged));
            }
        }
    }
    const bool on = g_armsOk && c.armIK && g_head.calibrated() && g_input.valid && play_view() && !g_thirdPerson.load();
    xr::Views v;
    bool haveHead = on && game_views(display_time(), v);
    // the headset's pose through a short tracking gap too: the arms keep their targets (as the controllers do)
    {
        static xr::Views lastViews;
        static std::chrono::steady_clock::time_point lastAt{};
        const auto now = std::chrono::steady_clock::now();
        if (haveHead) {
            lastViews = v;
            lastAt = now;
        } else if (on && lastViews.valid && now - lastAt < std::chrono::seconds(2)) {
            v = lastViews;
            haveHead = true;
        }
    }
    bool changed = false;
    // detached arms (vr.detachedArms): eased in and out over a quarter of a second, so switching it never snaps
    // (True size: always detached, so the hands reach your controllers from well above his shoulders)
    g_detachWeight = std::clamp(g_detachWeight + (c.detachedArms || c.trueSize ? 1.0f : -1.0f) * kStepSeconds / 0.25f,
                                0.0f, 1.0f);
    // the game's shield hand as its animation posed it, before the arms below: what the shield's own axes are learnt
    // from (measure_held)
    g_animShieldHand = read(kArmJoints[1][2]);
    g_animShieldHandFresh = true;
    g_animHand[0] = read(kArmJoints[0][2]);
    g_animHand[1] = g_animShieldHand;
    g_animHandFresh = true;
    // (Link turned away from the head: walking backwards, g_stickBack, the game turns him round to walk that way while
    // the controllers stay in front of the head, and each arm reached across his back for the controller on the other
    // side: the hands crossed, reported in the headset. While he faces more than 100 degrees from the head (back under
    // 80) the arms take the game's animation; his hands are behind the view then)
    // Not with the Deku Leaf (its fan swing and glide): the swing turns him round past 100 degrees, and at every use the
    // arms went to the animation and back, the hands and the shield on them popping into view (reported in the headset)
    // Nor while aiming an item (the bow, hookshot, boomerang, grappling hook: aiming_item, standing or moving): the game
    // turns him to the aim, and the bow's aim is the line between his hands (bow_aim). Turned away (that line pointing
    // back, the drawing hand past the bow hand), the arms took the animation, the aim came from the animation's hands
    // and kept him turned: the arms, the aim and the shots no longer followed the controllers until the bow was put
    // away (reported with a video, 2026-11-04: "frozen and I can't aim")
    static bool facesAway = false;
    const uint32_t armProc = ld32(link + kCurProc);
    // (nor in a spin attack or the Hurricane Spin: the view turns round with him, spin_attack_proc, and the arms, on the
    // controllers, with it; the spin turned his model past 100 degrees and both arms went to the animation and back in
    // every spin of a play test, 2026-11-04, the hand and sword not turning round with the view)
    // (nor locked on: the game turns him to the target while the view turns there too, eased; moving back locked on, the
    // turn left him past 100 degrees from the head and the arms took the animation, the sword and shield out of his
    // hands, play test 2026-11-04)
    // (and for kAfterLockSteps after a lock-on ends: moving back, the game let go of its target and turned him round
    // to walk away before the walk backwards, g_backStep, turned him back; the arms took the animation between: play
    // test, 2026-11-04)
    constexpr uint64_t kAfterLockSteps = 30;  // (a second: the smooth turn back to the head after it, too)
    static uint64_t lastLockedStep = 0;
    if (locked_on(link)) lastLockedStep = interp::logic_steps();
    const bool justLocked = lastLockedStep && interp::logic_steps() <= lastLockedStep + kAfterLockSteps;
    // (nor on the boat: he sits facing its way, so looking round from the tiller turned the arms to the animation and the
    // hands and what they held out of view; 2026-11-06, the boat's weapons to work as on land)
    if (armProc == kProcLeafSwing || armProc == kProcLeafGlide || mods::camera_mouse::aiming_item(armProc) ||
        ship_ride_proc(armProc) || spin_attack_proc(armProc) || locked_on(link) || justLocked ||
        // (nor while the stick is pushed back: the walk backwards, g_backStep, turns him to face the head, and the step or
        // two the game turns him round first took the arms to the animation, the sword and shield out of his hands)
        g_stickBack || g_backStep)
        facesAway = false;
    else if (haveHead) {
        const float off = std::fabs(wrap_radians(stepHeading - link_facing(g_map.heading, yaw_of(v.head.orientation))));
        // (2026-11-15) nor while the stick moves him a way within 100 degrees of the view (g_stickPushed, not g_stickBack),
        // or for kAfterStickSteps after: he walks that way, at most 100 degrees off the view, and faces further away
        // only while the game turns him to it. Circling both sticks in opposite ways (moving round while the view
        // turns the other way) left him past 100 degrees for moments at a time, and each time both arms went to the
        // animation and back in 0.15 s: the hand and what it held flipped and spun (the Hookshot, the Skull Hammer's
        // free hand, the Deku Leaf), and with the leaf his animated arms were seen away from the view (a player's
        // video, 2026-11-15). Walking backwards keeps its own exemption (g_stickBack, g_backStep)
        constexpr uint64_t kAfterStickSteps = 15;  // (half a second: he finishes the turn after the stick lets go)
        static uint64_t lastStickStep = 0;
        if (g_stickPushed && !g_stickBack) lastStickStep = interp::logic_steps();
        const bool turningToStick = lastStickStep && interp::logic_steps() <= lastStickStep + kAfterStickSteps;
        const bool wouldFaceAway = off > (facesAway ? 80.0f : 100.0f) * kPi / 180.0f;
        facesAway = wouldFaceAway && !turningToStick;
        // (proof it ran, every 10 s while it does: the steps the arms stayed on the controllers that would have gone
        // to the animation, and how far he faced from the view)
        static int keptSteps = 0;
        static float keptMax = 0;
        static uint64_t lastKeptStep = ~0ull;
        static auto keptSince = std::chrono::steady_clock::now();
        if (wouldFaceAway && turningToStick && interp::logic_steps() != lastKeptStep) {
            lastKeptStep = interp::logic_steps();
            ++keptSteps;
            keptMax = std::max(keptMax, off);
        }
        if (keptSteps && std::chrono::steady_clock::now() - keptSince > std::chrono::seconds(10)) {
            LOG("[vr] arms kept on the controllers while Link turns to the stick (10 s): %d steps he faced past 100 "
                "degrees from the view (at most %.0f), action 0x%X, held item 0x%X",
                keptSteps, double(keptMax * 180.0f / kPi), unsigned(armProc), unsigned(ld16(link + 0x69B0)));
            keptSteps = 0;
            keptMax = 0;
            keptSince = std::chrono::steady_clock::now();
        } else if (!keptSteps) {
            keptSince = std::chrono::steady_clock::now();
        }
    }
    for (int side = 0; side < 2; ++side) {
        // Link's left arm follows the left controller, his right arm the right one
        const auto& hand = g_input.hand[side];
        // (carrying something overhead: the game's carry pose. The carried actor is placed from his hands as drawn; with
        // them at the controllers a pot sat there, low and against his body, and broke on him when thrown, in first
        // person: reported in the headset. It is not drawn in first person, hides_held_object, so nothing is seen of it)
        const bool carrying = carries_overhead(link) && !carried_bomb(link);  // (a bomb: in the hand, the arms tracked)
        // gliding on the Deku Leaf (daPyProc_FAN_GLIDE_e): the arms at the controllers, each hand turned as the game's
        // glide pose turns it (below), so the leaf stands up over your hands, where you see it floating down (asked for
        // in the headset, 2026-11-03). It was the game's whole pose, the leaf above his head, out of the first-person
        // view; before that the hands took the controllers' turn and the leaf hung down at the left hand, unseen
        const bool gliding = ld32(link + kCurProc) == kProcLeafGlide;
        // hanging from a ledge (hang_proc): the game's pose, his hands on the edge. The shimmy moves him by how far his
        // hands' gap changes in the animation (procHangMove: mNormalSpeed from mLeftHandPos and mRightHandPos, read from
        // the hand joints right after this hook); at the controllers that gap hardly changed, and he could not move left
        // or right in first person (a player's video, 2026-11-09: "Can't Ledge Shimmy")
        // (2026-12-05, a player's report and two logs: "In first person you can't move left or right on the vines in the
        // Earth Temple ... up and down though", third person works; Link stayed in CLIMB_MOVE_SIDE 0x40 for seconds without
        // moving, the arms re-aimed to the controllers meanwhile) on a vine wall (CLIMB_UP_START 0x3D .. CLIMB_MOVE_SIDE
        // 0x40) too: the game's pose, his hands on the vines, as on a ledge
        const bool vineWall = armProc >= 0x3D && armProc <= 0x40;
        const bool hanging = hang_proc(armProc) || vineWall;
        const bool tracked = haveHead && hand.active && !carrying && !facesAway && !hanging;
        {
            static bool wasTracked[2] = {};
            if (tracked != wasTracked[side]) {
                wasTracked[side] = tracked;
                const char* why = tracked ? "follows the controller again"
                                  : hanging && vineWall ? "stops: Link climbs a vine wall (the game's pose: his hands move him along it)"
                                  : hanging ? "stops: Link hangs from a ledge (the game's pose: his hands move him along it)"
                                  : carrying ? "stops: Link carries something overhead (the game's carry pose)"
                                  : facesAway ? "stops: Link faces away from the head (walking backwards)"
                                  : !g_armsOk ? "stops: Link's arm joints did not check out"
                                  : !c.armIK ? "stops: arm IK is off"
                                  : !g_head.calibrated() ? "stops: not recentred yet"
                                  : !g_input.valid ? "stops: no controller input"
                                  : !play_view() ? "stops: not normal play (an event, cutscene or menu)"
                                  : g_thirdPerson.load() ? "stops: third-person view (motion controls off)"
                                  : !haveHead ? "stops: the headset's pose was lost for more than 2 s"
                                  : "stops: the controller's pose was lost for more than 2 s";
                // (with Link's action: on the boat it should never be "faces away", ship_ride_proc)
                LOG("[vr] %s arm %s (action 0x%X)", side ? "right" : "left", why, unsigned(armProc));
                if (!tracked && g_armsOk && c.armIK && g_head.calibrated() && g_input.valid && !play_view()) {
                    // which of normal play's conditions failed (aspect.cpp play_camera) and Link's action: a Quest 3
                    // report had both arms drop and Link stop while walking backwards, with no log of why
                    const uint32_t pl = play(), l = ld32(pl + GI(0x5B34));
                    LOG("[vr] %s arm: not normal play: Link's action 0x%X, event %u, controlled %d, flags 5BB2 %u 5BB3 %u "
                        "514C %u, 101F36CC %u, 101EA069 %u", side ? "right" : "left", l ? ld32(l + kCurProc) : 0u,
                        unsigned(ld8(pl + 0x5292)), int(l && ld32(pl + GI(0x5B2C)) == l), unsigned(ld8(pl + GI(0x5BB2))),
                        unsigned(ld8(pl + GI(0x5BB3))), unsigned(ld8(pl + 0x5140 + 12)), unsigned(ld32(GD(0x101F36CC))),
                        unsigned(ld8(GD(0x101EA069))));
                }
            }
        }
        // (into and out of the Deku Leaf's glide over kGlideFadeSeconds: in 0.15 s the leaf popped from the hand to over
        // his head, reported in the headset)
        static float glideFade[2] = {};
        glideFade[side] = gliding ? kGlideFadeSeconds : std::max(0.0f, glideFade[side] - kStepSeconds);
        const float fadeSeconds = gliding || glideFade[side] > 0 ? kGlideFadeSeconds : 0.15f;
        g_armWeight[side] =
            std::clamp(g_armWeight[side] + (tracked ? 1.0f : -1.0f) * kStepSeconds / fadeSeconds, 0.0f, 1.0f);
        if (!g_armWeight[side] || !tracked) continue;  // tracking lost: the animation (no target to blend to)
        const int* j = kArmJoints[g_jointSet[side]];
        ArmJoints anim{read(j[0]), read(j[1]), read(j[2])};
        const Quat glideHandRot = anim.hand.rot;  // (gliding: the game's pose turns the hand to hold the leaf up)
        Joint clavicle = read(kClavicleJoints[g_jointSet[side]]), clavicleOut = clavicle;
        // The shoulder held steady against the run cycle: the animation lifts and drops Link's shoulders with every
        // stride, and an arm hanging from them carried the hand and the sword up and down while he ran (reported in
        // the headset; worst at full reach, where the hand is clamped to the reach around the shoulder). The upper
        // arm's root is kept at a settled place in Link's own frame (his position and heading): it holds through
        // the bob (measured: it rises and falls 7 to 16 units a second while running; a 9-unit dead zone) and follows a
        // real change of posture (crouching, climbing); the clavicle turns to put it there, at most about 34 degrees,
        // so the arm keeps its bones.
        if (g_claviclesOk) {
            const Vec3 fwd = heading_dir(stepHeading), right = heading_right(stepHeading);
            const Vec3 rel = anim.upper.pos - stepPos;
            const Vec3 local{dot(rel, right), rel.y, dot(rel, fwd)};
            auto& held = g_shoulderHold[side];
            if (!g_shoulderSeeded[side] || g_shoulderLink != link) {
                held.reset(local);
                g_shoulderSeeded[side] = true;
                if (side == 1) g_shoulderLink = link;
            }
            held.update(local, 9.0f, kStepSeconds, 0.3f);
            if (static const bool traceHand = [] { const char* e = std::getenv("WWHD_VR_TRACE_HAND"); return e && *e == '1'; }();
                traceHand && side == 1) {
                static float lo = 1e9f, hi = -1e9f;
                static int n = 0;
                lo = std::min(lo, local.y);
                hi = std::max(hi, local.y);
                if (++n == 30) {
                    LOG("[vr] shoulder trace: the animation's right shoulder rose and fell %.2f units in a second; held at %.2f",
                        double(hi - lo), double(held.value.y));
                    n = 0; lo = 1e9f; hi = -1e9f;
                }
            }
            const Vec3 want = stepPos + right * held.value.x + Vec3{0, held.value.y, 0} + fwd * held.value.z;
            const Vec3 C = clavicle.pos;
            Quat q = rotation_between(anim.upper.pos - C, want - C);
            const float angle = angle_between(q, Quat{});
            if (angle > 0.6f) q = slerp(Quat{}, q, 0.6f / angle);
            auto carry = [&](Joint& jt) {
                jt.rot = normalize(q * jt.rot);
                jt.pos = C + rotate(q, jt.pos - C);
            };
            if (finite(want) && angle > 1e-5f) {
                carry(anim.upper);
                carry(anim.lower);
                carry(anim.hand);
                clavicle.rot = normalize(q * clavicle.rot);
                clavicleOut = clavicle;
            }
            // what the turn cannot reach (the bob along the clavicle itself): the arm moved onto the held place, up
            // to 6 units (the shoulder's skin stretches that little, at the edge of the first-person view)
            const Vec3 rest = want - anim.upper.pos;
            if (finite(rest) && length(rest) < 6.0f) {
                anim.upper.pos = anim.upper.pos + rest;
                anim.lower.pos = anim.lower.pos + rest;
                anim.hand.pos = anim.hand.pos + rest;
            }
            if (static const bool traceShoulder = [] { const char* e = std::getenv("WWHD_VR_TRACE_HAND"); return e && *e == '1'; }();
                traceShoulder && side == 1) {
                static float worst = 0;
                static int m = 0;
                worst = std::max(worst, length(anim.upper.pos - want));
                if (++m == 30) {
                    LOG("[vr] shoulder trace: after the clavicle, at most %.2f units from its held place", double(worst));
                    m = 0; worst = 0;
                }
            }
        }
        const float linkArm = length(anim.lower.pos - anim.upper.pos) + length(anim.hand.pos - anim.lower.pos);
        // (True size: your hands where they are, not scaled to his shorter arm: the controller's offset from your eyes
        // taken as it is, at the world's own scale)
        const float playerArmUnits = c.trueSize ? linkArm : c.realArmLength * world_scale();
        // from the eyes, not the shoulders: the hand is drawn in the direction you see the controller in (the
        // camera's own position for this step: Link's eyes plus the head's lean)
        // (HeadController::step_head: this step's room-scale walk in the origin, stepPos has it too)
        const Vec3 eyes = g_head.step_head(v.head, stepPos + g_link.eyeOffset + Vec3{0, g_link.eyeHeight, 0},
                                           c.heightOffset, c.maxHeadOffset, world_scale()).position;
        const Vec3 offset = to_game_dir(g_map, hand.grip.position - v.head.position) * world_scale();
        const Vec3 seen = eye_wrist_target(eyes, offset, linkArm, playerArmUnits);
        Vec3 wrist = keep_in_view(eyes, seen, anim.upper.pos, linkArm * 0.98f);
        // detached arms: the hand goes where you see the controller, not held to his shoulder's reach. Beyond it the
        // whole arm (upper arm, forearm, hand) moves out from the shoulder by what the reach lacks, at most one arm's
        // length; every bone keeps its length and the solver below poses it as always. Faded with the arm (tracking
        // lost: the animation's arm, where it was)
        const float detach = g_detachWeight * g_armWeight[side];
        if (c.trueSize && finite(seen) && g_armWeight[side] > 0) {
            // True size (asked for, 2026-11-20: "the hands detach from the body ... the hands must be able to move
            // freely"): the hand exactly at the controller, with no reach limit. The (hidden) arm is carried from your
            // own shoulder (below and beside your eyes) out along the line to the hand, so the hand is never held back
            // by his arm's length; its wrist and twist limits are open (detached: the hand turns as the controller).
            // Faded with the arm (tracking lost: the animation's arm)
            const float w = g_armWeight[side];
            wrist = lerp(wrist, seen, w);
            const Vec3 youForward = to_game_dir(g_map, rotate(yaw_quat(g_bodyYaw), {0, 0, -1}));
            const Vec3 root = true_size_arm_root(true_size_shoulder(eyes, youForward, side ? 1 : -1, world_scale()), wrist,
                                                 linkArm * 0.98f);
            const Vec3 shift = (root - anim.upper.pos) * w;
            if (finite(shift)) {
                anim.upper.pos = anim.upper.pos + shift;
                anim.lower.pos = anim.lower.pos + shift;
                anim.hand.pos = anim.hand.pos + shift;
            }
        } else if (detach > 0 && finite(seen)) {
            wrist = lerp(wrist, seen, detach);
            const Vec3 shift = detached_shift(anim.upper.pos, wrist, linkArm * 0.98f, linkArm) * detach;
            anim.upper.pos = anim.upper.pos + shift;
            anim.lower.pos = anim.lower.pos + shift;
            anim.hand.pos = anim.hand.pos + shift;
        }
        {
            // (diagnostics, the input summary) the controller's place beyond what his arm reaches: the hand cannot be
            // where you see the controller (Link's body away from you, or turned from where you face)
            const float beyond = length(eye_wrist_target(eyes, offset, linkArm, playerArmUnits) - anim.upper.pos) - linkArm;
            if (beyond > 2.0f) {
                ++g_outOfReach[side];
                g_maxOutOfReach[side] = std::max(g_maxOutOfReach[side], beyond);
            }
        }
        {
            auto& lag = g_lag[side];
            const Vec3 target = eye_wrist_target(eyes, offset, linkArm, playerArmUnits);
            const uint64_t st = interp::logic_steps();
            const Quat rot = to_game_orientation(g_map, hand.aim.orientation);
            if (!lag.valid) lag.prev = lag.cur = target, lag.prevRot = lag.curRot = rot;
            else if (st != lag.step) { lag.prev = lag.cur; lag.cur = target; lag.prevRot = lag.curRot; lag.curRot = rot; }
            else lag.cur = target, lag.curRot = rot;
            lag.step = st;
            lag.k = linkArm / std::max(1e-3f, playerArmUnits);
            lag.valid = true;
        }
        const Vec3 point = to_game_dir(g_map, rotate(hand.aim.orientation, {0, 0, -1}));
        // natural motion (vr_arm.h): the elbow between the animation's side and down / out / back from Link's body
        // (smoothed), the shoulder following extended reaches, the wrist within its range, the controller's roll
        ArmStyle style;
        // from your body's facing (you may have turned away from Link's heading) and where the hand is
        const Vec3 bodyForward = to_game_dir(g_map, rotate(yaw_quat(g_bodyYaw), {0, 0, -1}));
        Vec3 natural = natural_pole_body(bodyForward, side ? 1 : -1, wrist - anim.upper.pos, linkArm);
        // the sword hand: its hand is turned to the sword (below); the elbow goes where the forearm lines up with that
        // hand, so the wrist stays straight (asked for in the headset: the wrist bent up to hold the sword). Of the
        // elbows that reach the wrist, the one nearest the straight-wrist elbow (the wrist less the forearm along the
        // hand's line); the controller still decides the sword's direction.
        const bool swordHand = c.trackedSword && g_held.sword && g_held.gameHand >= 0 && side == dominant_side(c) &&
                               g_grip[g_jointSet[side]].valid;
        if (side == dominant_side(c) && !swordHand) g_swordRotValid = false;
        Quat swordWant;
        if (swordHand) {
            g_swordRot = held_sword_rotation(sword_base(hand), c);
            g_swordRotValid = true;
            // the mirrored grip's candidate that turns the hand nearest to its controller's way (g_gripCand)
            {
                const int set = g_jointSet[side];
                Grip* cand = g_gripCand[set];
                if (cand[0].valid && cand[1].valid && g_ctrlToHandOk[set]) {
                    constexpr float kGripSwitch = 0.5f;  // radians (about 30 degrees) nearer before changing
                    const Quat natural = normalize(to_game_orientation(g_map, hand.aim.orientation) * g_ctrlToHand[set]);
                    float off[2];
                    for (int k = 0; k < 2; ++k)
                        off[k] = angle_between(normalize(g_swordRot * conjugate(cand[k].rot)), natural);
                    int& choice = g_gripChoice[set];
                    const int was = choice;
                    if (choice < 0) choice = off[1] < off[0] ? 1 : 0;
                    else if (off[1 - choice] + kGripSwitch < off[choice]) choice = 1 - choice;
                    if (choice != was) {
                        static int lines = 0;
                        if (lines++ < 100)
                            LOG("[vr] sword grip: the hand %s on the %s candidate (%.0f degrees from the controller's way; the "
                                "other %.0f)", was < 0 ? "set" : "turned half round the blade", choice ? "second" : "first",
                                double(off[choice] * 180.0f / kPi), double(off[1 - choice] * 180.0f / kPi));
                    }
                    g_grip[set] = cand[choice];
                }
            }
            swordWant = normalize(g_swordRot * conjugate(g_grip[g_jointSet[side]].rot));
            const Vec3 along = rotate(swordWant, g_wristStraight[g_jointSet[side]]);
            const Vec3 elbowWant = wrist - along * length(anim.hand.pos - anim.lower.pos);
            const Vec3 axis = normalize(wrist - anim.upper.pos);
            Vec3 toward = elbowWant - anim.upper.pos;
            toward = toward - axis * dot(toward, axis);
            if (finite(toward) && length(toward) > 1e-3f) natural = normalize(toward);
        }
        const float k = 1.0f - std::exp(-kStepSeconds / 0.1f);
        g_elbowPole[side] = normalize(lerp(g_elbowPole[side], natural, k), natural);
        style.pole = g_elbowPole[side];
        style.poleBlend = 1.0f;  // not the idle animation's elbow: it sways with his breathing while you hold still
        style.twist = controller_roll(hand.aim.orientation);
        // detached arms: the hand bends and twists as far as the controller (80 and 100 degrees otherwise)
        style.wristLimit = detached_limit(style.wristLimit, kPi, detach);
        style.twistLimit = detached_limit(style.twistLimit, kPi, detach);
        // an empty hand: its roll the controller's from level, not added to the animation's (which turned with his body:
        // the hands rolled over when he ran left or right, reported with a video). A held item keeps the game's hold
        // (2026-11-14) except the bow: its hand is held rigidly to its controller as an empty hand is. With the game's
        // hold, its roll was the animation's plus the controller's, and the animation rolled the hand as Link moved left
        // or right while aiming: the bow in it turned over and back ("the bow keeps flipping around upside down", a
        // player's video). Asked for: the bow moves and turns only as the player's hand does (place_held places it
        // from the same controller frame)
        // (2026-11-15) the Hookshot and the Deku Leaf the same way (not the leaf's glide: its hand takes the glide pose's
        // turn, below): their hand's roll was the animation's plus the controller's, and the run animation turned it as
        // Link went round, the item spinning or flipping in the hand (a player's video, 2026-11-15: both sticks circled)
        // (2026-11-20, a player's video: "with Hammer out holding the two analog sticks at opposite directions will still
        // make the left hand flip around") the Skull Hammer too: the game holds it in Link's left hand, VR in the right;
        // the left kept the game's two-handed hold, its roll the run and turn animation's, and flipped as he went round
        const uint16_t handItem = game_item(link);
        const bool bowHand = (bow_in_hand(handItem) || handItem == kItemHookshot || handItem == kItemSkullHammer ||
                              (handItem == kItemDekuLeaf && !gliding)) &&
                             g_held.gameHand == kArmJoints[g_jointSet[side]][2];
        {
            static uint16_t loggedItem = 0xFFFF;
            if (bowHand && handItem != loggedItem && g_ctrlToHandOk[g_jointSet[side]]) {
                loggedItem = handItem;
                LOG("[vr] held item 0x%X: its hand held rigidly to the %s controller (the animation's roll left out)",
                    unsigned(handItem), side ? "right" : "left");
            }
            if (!bowHand && g_held.gameHand < 0) loggedItem = 0xFFFF;
        }
        if (g_held.gameHand != kArmJoints[g_jointSet[side]][2] || bowHand) {
            if (!bowHand) style.levelUp = g_handLevelUp[g_jointSet[side]];
            // (2026-11-10: held rigidly to the controller instead; the roll from level spun the hanging hands as the
            // player walked round, there being no level with the hand pointing down)
            if (g_ctrlToHandOk[g_jointSet[side]]) {
                style.rigid = true;
                style.ctrl = to_game_orientation(g_map, hand.aim.orientation);
                style.ctrlToHand = g_ctrlToHand[g_jointSet[side]];
            }
        }
        ArmJoints posed = pose_arm_natural(anim, g_claviclesOk ? &clavicle : nullptr, wrist, point, style,
                                           g_armWeight[side], &clavicleOut, &g_hingeLocal[side]);
        if (!finite(posed.hand.pos) || !finite(posed.lower.pos)) continue;
        // (diagnostics, 2026-11-13: a Quest 3S player's empty hands showed open, palms forward and down, fingers up, while
        // he held the controllers upright; a video) every 5 s per hand: what the controller reports (its aim and grip
        // poses' forward and up, in degrees: pitch above level, roll of its up from vertical) and where the drawn hand's
        // fingers point (the straight-wrist direction measured from his idle pose), and how it is driven
        {
            static std::chrono::steady_clock::time_point lastHandLog[2];
            const auto now = std::chrono::steady_clock::now();
            if (now - lastHandLog[side] > std::chrono::seconds(5) && hand.active) {
                lastHandLog[side] = now;
                const float deg = 180.0f / kPi;
                auto pitch = [&](Vec3 f) { return std::asin(std::clamp(normalize(f).y, -1.0f, 1.0f)) * deg; };
                auto roll = [&](Quat q) {
                    const Vec3 f = normalize(rotate(q, Vec3{0, 0, -1})), u = rotate(q, Vec3{0, 1, 0});
                    Vec3 level = Vec3{0, 1, 0} - f * f.y;  // world up across the forward
                    if (length(level) < 1e-3f) return 0.0f;
                    level = normalize(level);
                    return std::atan2(dot(cross(level, u), f), dot(level, u)) * deg;
                };
                const int set = g_jointSet[side];
                const Vec3 fingers = rotate(posed.hand.rot, g_wristStraight[set]);
                const Vec3 palm = rotate(posed.hand.rot, Vec3{0, 1, 0});
                LOG("[vr] hand pose (%s): aim pitch %.0f roll %.0f, grip pitch %.0f roll %.0f (degrees, tracking space); "
                    "the drawn hand's fingers pitch %.0f, its local up pitch %.0f (game space); driven %s, measured %s, "
                    "held item %s, weight %.2f",
                    side == 0 ? "left" : "right", double(pitch(rotate(hand.aim.orientation, Vec3{0, 0, -1}))),
                    double(roll(hand.aim.orientation)), double(pitch(rotate(hand.grip.orientation, Vec3{0, 0, -1}))),
                    double(roll(hand.grip.orientation)), double(pitch(fingers)), double(pitch(palm)),
                    style.rigid ? "rigidly by the aim pose" : "by the animation and the controller's roll",
                    g_ctrlToHandOk[set] ? "yes" : "not yet", g_held.gameHand == kArmJoints[set][2] ? "yes" : "no",
                    double(g_armWeight[side]));
            }
        }
        // the sword hand holds the sword: turned so the game's grip holds while the blade follows this controller
        // (the wrist stays where the IK put it; the controller still decides the hand's orientation, through the sword)
        if (swordHand) {
            posed.hand.rot = slerp(posed.hand.rot, swordWant, g_armWeight[side]);
            // the wrist in line with the forearm (vr.swordWristStraight, 1 by default): the hand turned down onto the
            // forearm's line, keeping its twist; the sword, attached to the hand, turns with it (asked for in the
            // headset: the wrist bent up to hold the sword). The elbow above already lines the forearm up as far as
            // the arm allows; this takes the rest. The swing's detection still reads the controller, its collision the
            // drawn blade.
            // No longer (2026-11-03): straightened, the hand turned off the handle the sword is placed from, by as much as
            // it straightened (reported with a video: "hand still disconnects from handle"). The hand and the sword are
            // one piece now (docs/VR_HELD_ITEMS.md, "One piece"): the hand is exactly on the grip; the elbow above still
            // lines the forearm up as far as the arm allows
            // (diagnostics, WWHD_VR_TRACE_LAG=1) how far the wrist bends off the forearm's line, every 2 s
            if (static const bool traceBend = [] { const char* e = std::getenv("WWHD_VR_TRACE_LAG"); return e && *e == '1'; }();
                traceBend) {
                static double sum = 0, worst = 0;
                static int n = 0;
                const Vec3 fore = normalize(posed.hand.pos - posed.lower.pos);
                const Vec3 handLine = rotate(posed.hand.rot, g_wristStraight[g_jointSet[side]]);
                const double bend = std::acos(std::clamp(double(dot(fore, handLine)), -1.0, 1.0)) * 180.0 / kPi;
                sum += bend;
                worst = std::max(worst, bend);
                if (++n == 60) {
                    LOG("[vr] sword wrist: bent %.0f degrees off the forearm on average, %.0f at most", sum / n, worst);
                    sum = worst = 0;
                    n = 0;
                }
            }
        }
        // the off hand, empty, the same way: its wrist in line with the forearm, its twist kept (asked for in the headset: the
        // left hand tilted up off the arm). Not while it holds something turned by its controller: the shield, or an item
        // held and aimed with it (the bow, the hookshot, the grappling hook: aim_side)
        // (not for a hand held rigidly to its controller, style.rigid: the forearm's line follows the elbow, which follows
        // the body's turn, and the left hand twisted with every turn of the body; a player's video, 2026-11-10, "the left
        // hand still rotates when turning left or right or moving in a circle")
        if (!style.rigid && side != dominant_side(c) && c.swordWristStraight > 0 && !g_held.shieldOnHand &&
            aim_side(c, ld16(link + 0x69B0)) != side) {
            const Vec3 fore = normalize(posed.hand.pos - posed.lower.pos);
            const Vec3 handLine = rotate(posed.hand.rot, g_wristStraight[g_jointSet[side]]);
            const Quat straighten = slerp(Quat{}, rotation_between(handLine, fore),
                                          std::clamp(c.swordWristStraight, 0.0f, 1.0f) * g_armWeight[side]);
            if (finite(fore) && finite(handLine)) posed.hand.rot = normalize(straighten * posed.hand.rot);
        }
        // the shield hand on the shield's handle, as the sword hand is on the sword's (shield_hand)
        if (side != dominant_side(c)) {
            Quat onHandle;
            if (shield_hand(posed.hand, c, dominant_side(c), onHandle))
                posed.hand.rot = normalize(slerp(posed.hand.rot, onHandle, g_armWeight[side]));
        }
        // gliding: the hand where your controller is, turned as the game's glide pose turns it, so the leaf it holds
        // stands up over it (the controller's own turn hung it down, out of view)
        if (gliding) posed.hand.rot = normalize(slerp(posed.hand.rot, glideHandRot, g_armWeight[side]));
        if (g_claviclesOk) write(kClavicleJoints[g_jointSet[side]], clavicleOut);
        write(j[0], posed.upper);
        write(j[1], posed.lower);
        write(j[2], posed.hand);
        g_lag[side].handRot = posed.hand.rot;  // (the hand each pass is turned from: FrameHand::handNow)
        g_lag[side].haveHand = finite(posed.hand.pos);
        // diagnostics (WWHD_VR_TRACE_HAND=1): the posed hand against the eyes, per step, with Link's speed
        if (static const bool traceHand = [] { const char* e = std::getenv("WWHD_VR_TRACE_HAND"); return e && *e == '1'; }();
            traceHand && side == 1) {
            static Vec3 lastRel, lastPos;
            static double jitter = 0, speed = 0, wristJitter = 0;
            static Vec3 lastWrist;
            static int n = 0;
            const Vec3 rel = posed.hand.pos - eyes, wr = wrist - eyes;
            if (n) {
                jitter += length(rel - lastRel);
                wristJitter += length(wr - lastWrist);
                speed += length(g_link.pos - lastPos);
            }
            lastRel = rel; lastWrist = wr; lastPos = g_link.pos;
            if (++n == 31) {
                LOG("[vr] hand trace: per step, the hand moved %.2f units against the eyes (its target %.2f) while Link "
                    "moved %.2f", jitter / 30, wristJitter / 30, speed / 30);
                n = 1; jitter = speed = wristJitter = 0;
            }
        }
        changed = true;
        if (!g_handsLogged[side]) {
            g_handsLogged[side] = true;
            auto below = [](Vec3 d) { return std::atan2(-d.y, std::sqrt(d.x * d.x + d.z * d.z)) * 180.0f / kPi; };
            LOG("[vr] first person %s hand: controller %.0f degrees below the eyes, Link's hand %.0f (%.0f units away)",
                side ? "right" : "left", double(below(offset)), double(below(posed.hand.pos - eyes)),
                double(length(posed.hand.pos - eyes)));
        }
    }
    if (changed) st16(block + kMtxBlockFlags, uint16_t(ld16(block + kMtxBlockFlags) | kMatricesChanged));
}

// ---- Link's first-person presentation
namespace {
uint32_t g_statusAddr = 0, g_statusSaved = 0;
// Link's hands as drawn (his logic never sees them). His hands are meshes of a hands model that his draw picks per
// hand (daPy_lk_c::setDrawHandModel, decomp d_a_player_main_01.cpp): fixed ones for the held item (mEquipItem +0x69B0:
// the sword 0x103 shows the left fist 3 and, with a shield, the right hand around its grip 8; 0x100 is nothing), else
// mLeftHandIdx (+0x68DC: 0 his body's open hand, 3 the fist ...) and mRightHandIdx (+0x68DD: 0 open, 8 closed around
// a grip, 9 the fist around a stick ...). The game has the closed right hand; nothing is drawn anew.
// For his draw: the item reads as nothing where the game's fixed sword hands would be wrong (the sword moved to his
// right hand), and the hand indices say which hand is closed (the sword's hand, a pressed grip). Set from his draw
// until just before his next execute (link_executing), not only during his draw: the frames between logic steps are
// drawn from what the game built without calling his draw again (restoring at its end made a hand flicker).
// (Earlier this wrote +0x69B1 and +0x69B3: the item's low byte and the next field, not hand shapes; an empty right
// hand stayed open, reported in the headset.)
constexpr uint32_t kEquipItem = 0x69B0, kLeftHandIdx = 0x68DC, kRightHandIdx = 0x68DD;
constexpr uint16_t kItemNone = 0x100;
constexpr uint8_t kLeftClosed = 3, kRightClosed = 8, kRightFist = 9;  // (9: the fist round a stick's handle)
uint32_t g_handsLink = 0;          // the Link whose values below are saved (0: nothing changed)
uint32_t g_handsLinkId = 0;        // and his process id (vr_sword.h same_link)
uint16_t g_savedItem = 0;
// the item Link holds as the game has it (mEquipItem), also between his draw and his next execute, when the draw may
// have left another value there for his hand shapes (apply_hands)
bool hands_saved(uint32_t link) { return link && same_link(g_handsLink, g_handsLinkId, link, ld32(link + 4)); }
uint16_t game_item(uint32_t link) { return hands_saved(link) ? g_savedItem : ld16(link + kEquipItem); }
uint8_t g_savedHands[2] = {};
int g_drawItemHand = -1;           // this pass: the hand joint another held item was moved to (closed around it), else -1
int g_drawSwordHand = -1;          // this pass: the hand joint the sword was moved to (another than the game's), else -1
int g_drawShieldHand = -1;         // this pass: the hand joint the shield was moved to (another than the game's), else -1
// Link's head in first person (docs/VR_FIRST_PERSON_CAMERA.md). The camera sits at Link's eyes, inside his head: his
// face, hair, hat and bangs would fill the view. Two layers hide them from the gameplay view:
// - the game's own close-camera presentation (camera attention status 0x20) for its material visibility;
// - the head's joints themselves: the body model's head joints (15 and the hat / hair / face joints after it, up to
//   the legs at 0x20, those near the head) and the separate hair and bangs models (mpKatsuraModel +0x44C,
//   mpYamuModel +0x450) are collapsed onto the neck (joint 14), so every vertex skinned to them shrinks into the neck
//   opening (a weight shared with the neck stays between the two; nothing stretches away). The neck itself is
//   collapsed onto its base as well: looking down, its skin was in view below the eyes.
// The collapse is not undone after the draw: the game's update_ubo job thread copies the matrices for the GPU while
// the main thread draws on, so putting them back at the end of Link's draw raced with that copy (the hair stayed in
// view in the first headset test). Link's next execute recomputes them from the animation (J3DModel::calc), so the
// skeleton, the animation and everything read from it are untouched; outside normal play (cutscenes, events, menus)
// nothing is collapsed, so the head is back from the first frame of an event.
constexpr uint32_t kHairModels[] = {0x44C, 0x450};
// the head's joints are 15 to 28 (hat, hair, face); 29 and 30 are his waist and 31 to 40 his legs (measured with
// WWHD_VR_TRACE_SKELETON: the waist and the left thigh are within kHeadRadius of the head joint, and collapsing them
// onto the neck hid his hips and pulled his left leg up: you could not see his whole body). All of 15 to 28 are hidden,
// however far the wind blows the hat (hide_head); kHeadRadius now only checks the head is at the neck
constexpr int kNeckJoint = 14, kHeadJoint = 15, kFirstLegJoint = 29;
constexpr float kHeadRadius = 45.0f;  // game units around the head joint that count as the head (hat tip included)
uint32_t g_headLoggedLink = 0;

uint32_t model_matrices(uint32_t model, uint16_t* count, uint32_t* block = nullptr) {
    const uint32_t b = model ? ld32(model + kMtxBlock) : 0;
    const uint32_t mtx = b ? ld32(b + kMtxBlockMatrices) : 0;
    *count = b ? ld16(b + 0x2C) : 0;
    if (block) *block = b;
    return *count && *count <= 64 ? mtx : 0;
}
Vec3 joint_position(uint32_t mtx, int j) {
    return {float(ldf32(mtx + j * 48 + 12)), float(ldf32(mtx + j * 48 + 28)), float(ldf32(mtx + j * 48 + 44))};
}
// a joint matrix that maps everything onto `point`
void collapse_joint(uint32_t mtx, int j, Vec3 point) {
    for (int r = 0; r < 3; ++r) {
        for (int k = 0; k < 3; ++k) st32(mtx + j * 48 + r * 16 + 4 * k, 0);
    }
    stf32(mtx + j * 48 + 12, point.x);
    stf32(mtx + j * 48 + 28, point.y);
    stf32(mtx + j * 48 + 44, point.z);
}
void mark_changed(uint32_t block) {
    if (block) st16(block + kMtxBlockFlags, uint16_t(ld16(block + kMtxBlockFlags) | kMatricesChanged));
}
// (2026-11-20: Link's head missing in a cutscene, vr_head_keep.h) each fold kept, to be given back on a draw that does
// not hide the head
HeadKeep g_headKeep;
void fold_joint(uint32_t mtx, int j, Vec3 point) {
    const uint32_t addr = mtx + uint32_t(j) * 48;
    auto* words = reinterpret_cast<uint32_t*>(mem::ptr(addr));
    g_headKeep.before_fold(addr, words);
    collapse_joint(mtx, j, point);
    g_headKeep.after_fold(addr, words);
}
// a draw that does not hide the head (the game's camera in an event or cutscene, third person, VR off): the head's
// matrices as the game made them, where its fold from first person still stands (the game has not worked them out
// again: Link held still by the event). Only within Link's own body and hair models as they are now
void give_head_back(uint32_t link) {
    if (g_headKeep.empty()) return;
    struct Range {
        uint32_t from = 0, to = 0, block = 0;
    } ranges[1 + std::size(kHairModels)];
    int nr = 0;
    {
        uint16_t n = 0;
        uint32_t b = 0;
        if (const uint32_t m = link ? model_matrices(ld32(link + kBodyModel), &n, &b) : 0) ranges[nr++] = {m, m + uint32_t(n) * 48, b};
        for (uint32_t off : kHairModels) {
            n = 0;
            b = 0;
            if (const uint32_t h = link ? model_matrices(ld32(link + off), &n, &b) : 0) ranges[nr++] = {h, h + uint32_t(n) * 48, b};
        }
    }
    bool touched[1 + std::size(kHairModels)] = {};
    const int back = g_headKeep.restore([&](uint32_t addr) -> uint32_t* {
        for (int i = 0; i < nr; ++i)
            if (addr >= ranges[i].from && addr + 48 <= ranges[i].to) {
                touched[i] = true;
                return reinterpret_cast<uint32_t*>(mem::ptr(addr));
            }
        return nullptr;
    });
    for (int i = 0; i < nr; ++i)
        if (touched[i]) mark_changed(ranges[i].block);
    if (back) LOG("[vr] Link's head given back for a view that shows it: %d joints still folded from first person "
                  "(the game had not worked them out again)", back);
}
void hide_head(uint32_t link) {
    uint16_t count = 0;
    uint32_t block = 0;
    const uint32_t body = model_matrices(ld32(link + kBodyModel), &count, &block);
    if (!body || count <= kHeadJoint) return;
    const Vec3 neck = joint_position(body, kNeckJoint), head = joint_position(body, kHeadJoint);
    if (!finite(neck) || !finite(head) || length(head - neck) > kHeadRadius) return;
    // the neck too, onto its own base: its skin (drawn by joint 14 alone) was a patch at the bottom of the view when
    // looking down; the collar, shared with the chest, only shrinks towards it (the arms, 5 to 12, come before it)
    fold_joint(body, kNeckJoint, neck);
    int collapsed = 1;
    // every head joint (15 to 28: the hat, the hair, the face), wherever it is: the hat's joints blown by the wind reach
    // past kHeadRadius from the head, and the hat was then drawn into the view (reported in the headset). The waist
    // and legs, which kHeadRadius kept out, are 29 on and never in this range
    for (int j = kHeadJoint; j < std::min<int>(count, kFirstLegJoint); ++j) {
        fold_joint(body, j, neck);
        ++collapsed;
    }
    mark_changed(block);
    for (uint32_t off : kHairModels) {
        uint16_t n = 0;
        uint32_t b = 0;
        const uint32_t m = model_matrices(ld32(link + off), &n, &b);
        if (!m) continue;
        for (int j = 0; j < n; ++j) fold_joint(m, j, neck);
        mark_changed(b);
    }
    if (g_headLoggedLink != link) {
        g_headLoggedLink = link;
        LOG("[vr] first person: Link's head and neck hidden (%d body joints from %d, hair and bangs) at the neck's base",
            collapsed, kNeckJoint);
    }
}
}  // namespace

// Link's hands for this pass: the sword's hand closed around it when the sword was moved to his other hand (the
// hand it left open), and a pressed grip closes the hand its controller drives when that hand holds nothing (a hand
// holding an item keeps the game's grip for it)
void apply_hands(uint32_t link) {
    static const bool testGrip = [] { const char* e = std::getenv("WWHD_VR_TEST_GRIP"); return e && *e == '1'; }();
    bool grip[2] = {};  // Link's left, right hand
    for (int side = 0; side < 2; ++side)
        // (closed by default in first person: no grip to press, asked for with a video of another VR game, the fists
        // fixed on the sword and the shield)
        if ((kFistsClosed || g_gripLatch[side].closed || testGrip) && !g_thirdPerson.load()) grip[g_jointSet[side]] = true;
    const uint16_t item = ld16(link + kEquipItem);
    const int swordHand = g_drawSwordHand, itemHand = g_drawItemHand, shieldHand = g_drawShieldHand;
    g_drawSwordHand = g_drawItemHand = g_drawShieldHand = -1;
    // the hand the shield was moved to closes round its grip, as the game closes its own shield hand with the sword out
    // (setDrawHandModel: the sword with a shield, the right hand 8); open, the hand hung beside the shield (reported in
    // the headset)
    const bool shieldLeft = shieldHand == kArmJoints[0][2], shieldRight = shieldHand == kArmJoints[1][2];
    // (nothing in his hands in first person: on to the open hands below, whatever shapes his animation left)
    const bool emptyHands = item == kItemNone && !g_thirdPerson.load();
    if (swordHand < 0 && itemHand < 0 && shieldHand < 0 && !emptyHands) {
        // nothing to change in this pass: the game's own values (as saved, if an earlier pass of this step changed them)
        if (hands_saved(link)) {
            st16(link + kEquipItem, g_savedItem);
            st8(link + kLeftHandIdx, g_savedHands[0]);
            st8(link + kRightHandIdx, g_savedHands[1]);
        }
        return;
    }
    if (!hands_saved(link)) {  // the game's values of this step, put back by link_executing
        g_handsLink = link;
        g_handsLinkId = ld32(link + 4);
        g_savedItem = item;
        g_savedHands[0] = ld8(link + kLeftHandIdx);
        g_savedHands[1] = ld8(link + kRightHandIdx);
    }
    uint8_t left = g_savedHands[0], right = g_savedHands[1];
    if (swordHand >= 0) {
        // not the game's fixed sword hands (they are on the other side now). Not for the hammer: its own shapes close
        // both hands (setDrawHandModel), and the swing's press read the blanked item between this draw and his next
        // execute, so a hammer swing pressed B and cut with the sword (seen in the headset)
        if (g_savedItem != kItemSkullHammer) st16(link + kEquipItem, kItemNone);
        // the right hand as the game closes it round a stick's handle (9, setDrawHandModel for daPyItem_BOKO_e): its
        // shape around the shield's grip (8) left the fingers open beside the sword's handle (reported in the headset)
        const bool toRight = swordHand == kArmJoints[1][2];
        left = toRight ? (grip[0] || shieldLeft ? kLeftClosed : 0) : kLeftClosed;
        right = toRight ? kRightFist : (grip[1] || shieldRight ? kRightClosed : 0);
    } else {
        if (grip[0] || shieldLeft) left = kLeftClosed;
        else if (emptyHands) left = 0;  // (his body's open hand)
        if (grip[1] || shieldRight) right = kRightClosed;
        else if (emptyHands) right = 0;
        // another item moved to this hand (the bow, the grappling hook in the off hand): closed around it (the game's
        // shapes for it still apply where it fixes them: the bow's while drawn, the grappling hook's)
        if (itemHand == kArmJoints[0][2]) left = kLeftClosed;
        else if (itemHand == kArmJoints[1][2]) right = kRightClosed;
    }
    st8(link + kLeftHandIdx, left);
    st8(link + kRightHandIdx, right);
}

// `count` 3x4 matrices at `mtx` moved rigidly: the point `from` to `at`, turned by `delta`
void move_matrices(uint32_t mtx, int count, Vec3 from, Vec3 at, Quat delta) {
    auto row = [&](int j, int r) { return Vec3{float(ldf32(mtx + j * 48 + r * 16)), float(ldf32(mtx + j * 48 + r * 16 + 4)),
                                               float(ldf32(mtx + j * 48 + r * 16 + 8))}; };
    auto trans = [&](int j) { return Vec3{float(ldf32(mtx + j * 48 + 12)), float(ldf32(mtx + j * 48 + 28)),
                                          float(ldf32(mtx + j * 48 + 44))}; };
    for (int j = 0; j < count; ++j) {
        const Vec3 cols[3] = {Vec3{row(j, 0).x, row(j, 1).x, row(j, 2).x}, Vec3{row(j, 0).y, row(j, 1).y, row(j, 2).y},
                              Vec3{row(j, 0).z, row(j, 1).z, row(j, 2).z}};
        const Vec3 t = at + rotate(delta, trans(j) - from);
        Vec3 n[3];
        for (int k = 0; k < 3; ++k) n[k] = rotate(delta, cols[k]);
        auto component = [](Vec3 v, int i) { return i == 0 ? v.x : i == 1 ? v.y : v.z; };
        for (int r = 0; r < 3; ++r)
            for (int k = 0; k < 3; ++k) stf32(mtx + j * 48 + r * 16 + 4 * k, component(n[k], r));
        stf32(mtx + j * 48 + 12, t.x);
        stf32(mtx + j * 48 + 28, t.y);
        stf32(mtx + j * 48 + 44, t.z);
    }
}
// a model's joints moved rigidly: its root `from` to `at`, turned by `delta`; marked changed for the GPU copy
void move_model(uint32_t model, Vec3 from, Vec3 at, Quat delta) {
    uint16_t count = 0;
    uint32_t block = 0;
    const uint32_t mtx = matrices_of(model, count, &block);
    if (!mtx || count > 32) return;
    move_matrices(mtx, count, from, at, delta);
    st16(block + kMtxBlockFlags, uint16_t(ld16(block + kMtxBlockFlags) | kMatricesChanged));
}
// a model placed with its root at (rot, pos): moved from wherever it is now, so placing it again in a later pass of
// the same step gives the same result
void place_model(uint32_t model, Quat rot, Vec3 pos) {
    uint16_t count = 0;
    const uint32_t mtx = model ? matrices_of(model, count) : 0;
    if (!mtx || count > 32 || !finite(pos)) return;
    const Joint cur = read_joint(mtx, 0);
    if (!finite(cur.pos)) return;
    move_model(model, cur.pos, pos, normalize(rot * conjugate(cur.rot)));
}

// where the held model was placed by Link's last draw: a picked-up weapon is its own actor and is drawn by its own
// draw, which may come before Link's in a frame (then his placement came too late for it: the stick floated where the
// game holds it, away from the tracked hand)
struct HeldTarget { uint32_t model = 0; Quat rot; Vec3 at; bool valid = false; } g_heldTarget;
uint64_t g_linkDrawnFrame = ~0ull;

// The hookshot's tip (its barrel's end, joint kHookshotTip of the held model): Link's draw sets it to the hookshot
// actor's top matrix (daPy_lk_c::draw, setAnmMtx(HOOKSHOT_JNT_HSHOTTIP, hookshot->getMtxTop())), after the held model
// was moved to the tracked hand (link_draw_begin). That matrix comes from the game's own hand, where the aiming
// animation holds it before the view: the barrel stayed there, low in the view, while the hand moved (reported with a
// video: the hookshot arm stuck in place). Resting in the barrel, the tip is put back rigid with the hookshot in the hand
// (its place against the model's root as the model was calculated, before the draw); fired, it is the flying hook and
// stays the game's
constexpr int kHookshotTip = 4;                    // HOOKSHOT_JNT_HSHOTTIP_e
constexpr uint32_t kHookshotTopMtx = 0xD778;       // daHookshot_c's top matrix (getMtxTop)
constexpr float kHookshotRestUnits = 50.0f;        // the actor's top this near the tip's rest: in the barrel (resting it reads
                                                  // 0 or 21.9 on alternate draws; fired, 100 and more)
struct HookshotTip { bool rest = false; Joint local; } g_hookshotTip;
// (2026-12-06) the hookshot's pull, step by step (hook_pull_diag_*: a player's video, Link through the Wind Temple's wall
// at a target); the tip's writes counted here
struct HookPullDiag {
    Vec3 before{}, lastAfter{};
    bool haveLast = false;
    uint32_t procBefore = 0;
    uint64_t tailUntil = 0;
    int lines = 0, tipWrites = 0, tipMisread = 0;
} g_hookDiag;
// (2026-11-15) the hookshot's muzzle and barrel, from its model in the game's files (Link.bfres "hookshot", read with
// gcmodel_tool extents): the barrel's mesh runs along the model's +X from -7.66 to 24.27 units, centred on its Y and Z
// axes; its front end, (24.27, 0, 0), is the hookshot's point (the hook's head, X -0.79 to 18.00 on its tip joint,
// rests inside the barrel). The laser starts there and runs along +X, both from the model as drawn (frame_correct_pose)
constexpr float kHookMuzzleX = 24.27f;
struct HookBarrel { bool valid = false; Vec3 dir; std::chrono::steady_clock::time_point at; } g_hookBarrel;  // (game space)
void hookshot_tip_begin(uint32_t link) {
    g_hookshotTip.rest = false;
    if (!first_person_play() || game_item(link) != kItemHookshot) return;
    const uint32_t actor = ld32(link + kKeptEquipActor);
    uint16_t n = 0;
    const uint32_t mtx = matrices_of(ld32(link + kEquipModel), n);
    if (!actor || !mtx || n <= kHookshotTip) return;
    const Joint root = read_joint(mtx, 0), tip = read_joint(mtx, kHookshotTip);
    float top[12];
    for (int i = 0; i < 12; ++i) top[i] = float(ldf32(actor + kHookshotTopMtx + i * 4));
    const Vec3 actorTip = joint_from_matrix(top).pos;
    if (!finite(root.pos) || !finite(tip.pos) || !finite(actorTip)) return;
    g_hookshotTip.local.rot = normalize(conjugate(root.rot) * tip.rot);
    g_hookshotTip.local.scale = tip.scale;
    g_hookshotTip.local.pos = rotate(conjugate(root.rot), tip.pos - root.pos);
    // (2026-12-06, a player's log: through every pull "out ... 900 units" and "in the barrel ... 0.0 units" alternated,
    // 578 times each: on a draw without a new calculation the tip joint still held the game's last setting, the hook's
    // own place, so the hook far out read as resting, and hookshot_tip_end put the tip back by the hand) resting also
    // needs the hook near the hookshot's own muzzle, from its root as the game calculated it (kHookMuzzleX on +X)
    const Vec3 muzzle = root.pos + rotate(root.rot, Vec3{kHookMuzzleX * root.scale.x, 0, 0});
    const bool nearTip = length(actorTip - tip.pos) < kHookshotRestUnits;
    const bool nearMuzzle = finite(muzzle) && length(actorTip - muzzle) < 2.0f * kHookshotRestUnits;
    if (nearTip && !nearMuzzle) ++g_hookDiag.tipMisread;
    g_hookshotTip.rest = nearTip && nearMuzzle;
    static int logged = -1;
    if (int(g_hookshotTip.rest) != logged) {
        logged = int(g_hookshotTip.rest);
        LOG("[vr] hookshot: its tip %s (the actor's top %.1f units from the barrel)",
            g_hookshotTip.rest ? "in the barrel, kept on the hookshot in the hand" : "out: the game's (the flying hook)",
            double(length(actorTip - tip.pos)));
    }
}
void hookshot_tip_end(uint32_t link) {
    if (!g_hookshotTip.rest) return;
    g_hookshotTip.rest = false;
    uint16_t n = 0;
    uint32_t block = 0;
    const uint32_t mtx = matrices_of(ld32(link + kEquipModel), n, &block);
    if (!mtx || n <= kHookshotTip) return;
    const Joint root = read_joint(mtx, 0);
    if (!finite(root.pos)) return;
    Joint tip = g_hookshotTip.local;
    tip.rot = normalize(root.rot * g_hookshotTip.local.rot);
    tip.pos = root.pos + rotate(root.rot, g_hookshotTip.local.pos);
    float m[12];
    matrix_from_joint(tip, m);
    for (int i = 0; i < 12; ++i) stf32(mtx + kHookshotTip * 48 + i * 4, m[i]);
    st16(block + kMtxBlockFlags, uint16_t(ld16(block + kMtxBlockFlags) | kMatricesChanged));
    ++g_hookDiag.tipWrites;
}

// The shield in the off hand turned by its controller (docs/VR_HELD_ITEMS.md, "The shield's orientation"): flush with
// the body, its face where the controller points (levelled, tilted with the wrist), its top up, its handle at the hand
// `to`, moved by vr.shieldOffset*. One rule for the step's placement and each pass's (frame_correct_pose): placed by it
// at the step and from the posed hand between steps, the two disagreed whenever the wrist rolled and the shield shook
// between them (reported in the headset: "vibrating", "fighting for direction"). False: no controller or axes yet
bool shield_by_controller(const Joint& to, const Config& c, int d, Quat& rot, Vec3& pos) {
    const ShieldAxes& axes = g_shield.axes;
    const auto& ctrl = g_input.hand[1 - d];
    if (!axes.valid() || !g_input.valid || !ctrl.active || !(g_armWeight[1 - d] > 0) || !finite(to.pos)) return false;
    // its face and top: free (vr.shieldFreeRotation), the controller's own forward and top, turned with every roll and
    // twist of the wrist; else levelled, its top straight up
    const Vec3 face = c.shieldFreeRotation ? rotate(ctrl.aim.orientation, Vec3{0, 0, -1}) : shield_face_tilted(ctrl.aim.orientation);
    const Vec3 top = c.shieldFreeRotation ? rotate(ctrl.aim.orientation, Vec3{0, 1, 0}) : Vec3{0, 1, 0};
    rot = shield_rotation(axes, to_game_dir(g_map, face), to_game_dir(g_map, top));
    const Vec3 handInShield = mirror_across_face(rotate(conjugate(g_held.shieldRot), g_held.shieldPos * -1.0f), axes);
    pos = to.pos - rotate(rot, handInShield);
    if (!c.leftHanded) {  // right-handed play: where the offsets were set (in the shield's own frame)
        const Vec3 up = normalize(top - face * dot(top, face)), right = cross(face, up);
        pos = pos + to_game_dir(g_map, right * c.shieldOffsetX + up * c.shieldOffsetY - face * c.shieldOffsetZ) * world_scale();
    }
    return finite(pos);
}
// The shield hand locked to the shield's handle (asked for in the headset, as the sword hand is to the sword): its turn
// is the shield's (shield_by_controller) with the game's own grip on the handle (his right hand's attachment, mirrored
// onto the hand holding it, as the shield is: mirror_held). False: the shield is not in the other hand, or no controller
bool shield_hand(const Joint& to, const Config& c, int d, Quat& handRot) {
    if (!g_held.shieldOnHand || kArmJoints[g_jointSet[1 - d]][2] == kArmJoints[1][2]) return false;
    Quat shieldRot;
    Vec3 shieldPos;
    if (!shield_by_controller(to, c, d, shieldRot, shieldPos)) return false;
    Quat grip = g_held.shieldRot;
    Vec3 gripPos = g_held.shieldPos;
    const int flip = g_shield.axes.valid() ? g_shield.axes.side() : g_held.shieldFlip;
    if (g_mirrorKnown) mirror_held(g_held.shieldRot, g_held.shieldPos, g_mirrorSign, flip, grip, gripPos);
    handRot = normalize(shieldRot * conjugate(grip));
    return true;
}

// (vr_blade_push.h) the drawn sword against the blade the push used this step (the debug check: 10 s push summary)
struct DrawnBladeCheck { float tipOff = 0, turnDeg = 0; uint64_t draws = 0; };
DrawnBladeCheck g_drawnBladeCheck;
void link_draw_begin(uint32_t link) {
    GameWorkTimer workTimer(GameWork::Draw);  // (docs/VR_PERFORMANCE.md: the VR work on the game thread)
    g_statusAddr = 0;
    if (!link) return;
    if (!running()) {
        give_head_back(link);  // (VR ended with his head folded)
        return;
    }
    hookshot_tip_begin(link);  // (before the held model is moved: the tip against it as the game calculated them)
    const Config c = config();
    // (a draw that does not hide his head: the head folded for first person given back, vr_head_keep.h)
    if (!(play_view() && (!c.showBody || c.hideBody || c.trueSize) && int32_t(ld32(link + kCameraInfoIdx)) == 0 &&
          !g_thirdPerson.load()))
        give_head_back(link);
    if (!play_view()) return;
    // after everything below (the sword's shape swap included), whichever way it returns
    struct GrippedHands {
        uint32_t link;
        ~GrippedHands() { apply_hands(link); }
    } grippedHands{link};
    // the game's own close-camera presentation: no head, hair or hat in front of the eyes; arms and legs stay
    const int32_t idx = int32_t(ld32(link + kCameraInfoIdx));
    if ((!c.showBody || c.hideBody || c.trueSize) && idx == 0 && !g_thirdPerson.load()) {  // third person: his whole model, head included
        g_statusAddr = play() + kPlayCameraInfo + uint32_t(idx) * kCameraInfoSize + kAttentionStatus;
        g_statusSaved = ld32(g_statusAddr);
        st32(g_statusAddr, g_statusSaved | kCloseCameraStatus);
        hide_head(link);
    }
    trace_held(link, "draw");
    trace_hand_joint(link, true);
    if (!c.trackedSword || g_thirdPerson.load()) return;  // third person: held items where the game puts them
    // What Link holds, drawn in the hands the player uses (dominant_side), moved rigidly every pass from where the
    // game put it. The game holds the sword in Link's left hand and the shield in his right (he is left-handed):
    // - the sword (blade: mpEquipItemModel; hilt: a model of its own on the same hand) in the sword hand: the grip
    //   in Link's hand as the arm IK posed it, the blade along that controller (the same blade the swing's
    //   collision uses, link_executed); the hilt moves with the blade, so they stay one sword;
    // - another held item (telescope, ...): the game's own attachment, moved to the dominant hand when that is not
    //   the game's;
    // - right-handed, the shield moves to the left hand (the sword's hand and the shield's swap);
    // - nothing in a hand (a sheathed sword, a shield on the back, an item being put away): as the game draws it.
    std::lock_guard<std::mutex> lock(g_mutex);
    for (HandLock& l : g_locks) l.valid = false;  // (taken again below from this step's placement)
    // (the shield's panel: taken again below when the tracked shield is placed, else none: the game's own block)
    bool shieldPanelSet = false;
    struct PanelClear {
        bool& set;
        ~PanelClear() {
            if (set) return;
            std::lock_guard<std::mutex> panelLock(g_panelMutex);
            g_shieldPanel.valid = false;
        }
    } panelClear{shieldPanelSet};
    const int d = dominant_side(c);
    uint16_t bodyCount = 0;
    const uint32_t body = matrices_of(ld32(link + kBodyModel), bodyCount);
    if (!body || bodyCount <= 12 || !g_head.calibrated()) return;
    const int swordHand = kArmJoints[g_jointSet[d]][2], offHand = kArmJoints[g_jointSet[1 - d]][2];
    auto move = move_model;
    auto place = place_model;
    // the shield: from the game's shield hand (Link's right: he is left-handed) to the player's off hand (right-handed:
    // Link's left). His hands' frames are mirror images, so its attachment is mirrored onto the other hand as the
    // sword's grip is (mirror_held): applied unchanged, the right hand's attachment held it upside down in the left
    // (reported in the headset). It is flipped on its axis across its own face, so its top stays up and its crest out
    const int gameShieldHand = kArmJoints[1][2];
    if (offHand != gameShieldHand && g_held.shieldOnHand) {
        const Joint to = read_joint(body, offHand);
        const auto& offController = g_input.hand[1 - d];
        const ShieldAxes& axes = g_shield.axes;
        Quat shieldWorld;
        // turned by the off-hand controller alone (shield_by_controller: flush with the body, its face where the
        // controller points, top up, the handle at the hand; out of the back of the hand it stood sideways, reported in
        // the headset). Not by Link's posed hand: its turn keeps the animation's (the game swings that hand with the
        // sword's attacks)
        if (!shield_by_controller(to, c, d, shieldWorld, g_held.shieldPlaced)) {
            // (no controller, or its axes not learnt yet: the game's attachment mirrored onto the posed hand)
            Quat rot = g_held.shieldRot;
            Vec3 pos = g_held.shieldPos;
            const int flip = axes.valid() ? axes.side() : g_held.shieldFlip;
            // (his rig's mirror not measured: as before, unmirrored, rather than left in the sword's hand)
            if (g_mirrorKnown) mirror_held(g_held.shieldRot, g_held.shieldPos, g_mirrorSign, flip, rot, pos);
            shieldWorld = normalize(to.rot * rot);
            g_held.shieldPlaced = to.pos + rotate(to.rot, pos);
        }
        // one piece with the hand (docs/VR_HELD_ITEMS.md, "One piece"): its place in the hand is taken once, when the hand
        // follows its controller fully, then kept: the shield turns with the hand, 1 to 1, instead of being turned by the
        // controller beside a hand posed apart from it (the hand came loose from it, reported with a video)
        static struct { bool valid = false; uint32_t model = 0; Quat rot; Vec3 pos; float ox = 0, oy = 0, oz = 0; } held;
        const uint32_t shieldModel = ld32(link + kShieldModel);
        if (held.valid && (held.model != shieldModel || held.ox != c.shieldOffsetX || held.oy != c.shieldOffsetY ||
                           held.oz != c.shieldOffsetZ))
            held.valid = false;
        // (off: kept, it rolled with the wrist, its point no longer down, reported in the headset; the controller's
        // levelled orientation each step again, and each pass from the hand as drawn: g_locks)
        if (kShieldPlaceKept && !held.valid && axes.valid() && g_input.valid && offController.active &&
            g_armWeight[1 - d] >= 1.0f && finite(to.pos) && finite(g_held.shieldPlaced)) {
            held = {true, shieldModel, normalize(conjugate(to.rot) * shieldWorld),
                    rotate(conjugate(to.rot), g_held.shieldPlaced - to.pos), c.shieldOffsetX, c.shieldOffsetY, c.shieldOffsetZ};
            LOG("[vr] shield: one piece with the hand from here (its place in the hand kept)");
        }
        if (held.valid) {
            shieldWorld = normalize(to.rot * held.rot);
            g_held.shieldPlaced = to.pos + rotate(to.rot, held.pos);
        }
        place(shieldModel, shieldWorld, g_held.shieldPlaced);
        if (axes.valid() && finite(g_held.shieldPlaced)) {  // its front panel, for the hits on it (shield_check)
            Vec3 e{};
            (&e.x)[axes.face] = axes.faceSign;
            std::lock_guard<std::mutex> panelLock(g_panelMutex);
            g_shieldPanel = {true, link, g_held.shieldPlaced, normalize(rotate(shieldWorld, e))};
            shieldPanelSet = true;
        }
        lock_to_hand(kLockShield, shieldModel, body, offHand);
        g_drawShieldHand = offHand;  // its hand closes round its grip (apply_hands)
        static int loggedWay = -1;
        const int way = axes.valid() && g_input.valid && offController.active && g_armWeight[1 - d] > 0 ? 1 : 0;
        if (way != loggedWay) {
            loggedWay = way;
            LOG("[vr] shield: in Link's %s hand, %s", offHand == kArmJoints[0][2] ? "left" : "right",
                way ? (c.shieldFreeRotation ? "turned freely by its controller (face where it points, top with its top)"
                                            : "turned by its controller (flush with the body: face where it points, top up)")
                    : "the game's attachment mirrored onto the posed hand");
        }
    }
    const uint32_t model = held_model(link);
    g_heldTarget.valid = false;
    if (!model || model != g_held.model || g_held.gameHand < 0) return;
    // the hand it is drawn in: the sword hand, or the off hand for the bow and the grappling hook (off_hand_item)
    const int itemHand = g_held.sword ? swordHand : kArmJoints[g_jointSet[aim_side(c, game_item(link))]][2];
    const Joint hand = read_joint(body, itemHand);
    if (!finite(hand.pos)) return;
    Quat rot;
    Vec3 at;
    const Grip& grip = g_grip[swordHand == kArmJoints[1][2] ? 1 : 0];
    if (g_held.sword && grip.valid && c.armIK) {
        // at the posed hand's grip, turned as the controller holds it this step (g_swordRot; the hand may be turned
        // straight with the forearm, the sword keeps pointing where the controller points)
        rot = g_swordRotValid ? g_swordRot : normalize(hand.rot * grip.rot);
        at = hand.pos + rotate(hand.rot, grip.pos);
        // (2026-12-04, the owner: "a sword is a solid object. Doesn't matter what it touches it never should wobble.
        // It's not rubber") the sword drawn is the tracked one, whatever the blade touches: no turn out of a body.
        // That turn (Phase 8, at most 34 degrees about the grip, its axis new each step from the deepest contact and
        // eased once a draw) wobbled and jerked the sword left and right, also inside bodies one cannot see (a
        // floating immovable one, kind 01D6, for 27 s in a row in the owner's log). The push, its contacts, the
        // blocks and the hands are unchanged: the blade's collision always had the tracked pose
        if (c.swordPush && g_pushBlade.step == interp::logic_steps() && game_item(link) != kItemEnemyWeapon) {
            // (the debug check) the drawn blade against this step's collision blade: the same rotation source, so any
            // turn is a fault; a tip offset is only the controller's newer sample since the step
            const Vec3 tip = at + rotate(rot, g_held.tipLocal), ctip = g_pushBlade.now.tip;
            const Vec3 d = normalize(tip - at), cd = normalize(ctip - g_pushBlade.now.root);
            if (finite(tip) && finite(ctip) && finite(d) && finite(cd)) {
                auto& k = g_drawnBladeCheck;
                k.tipOff = std::max(k.tipOff, length(tip - ctip));
                k.turnDeg = std::max(k.turnDeg, std::acos(std::clamp(dot(d, cd), -1.0f, 1.0f)) * 180.0f / kPi);
                ++k.draws;
            }
        }
        // a picked-up weapon: its handle at the hand (weapon_target)
        if (game_item(link) == kItemEnemyWeapon && weapon_target(link, c, body, rot, at)) {
            // its base in the frame of the hand holding it (g_weaponGrip: each pass then places it from that hand), taken
            // once a step, at its first draw. Taken at every draw it set the controller's pose of that pass against the
            // hand of the step (his skeleton is the step's until the next one), and the pass then placed the stick from
            // the hand as drawn, which follows the controller already: the hand's move since the step counted twice,
            // the stick overshot the hand and came back at each step (reported in the headset: it wobbled and was
            // displaced now and then)
            static uint64_t gripStep = ~0ull;
            const uint64_t step = interp::logic_steps();
            if (step != gripStep || !g_weaponGrip.valid) {
                gripStep = step;
                const Joint held = read_joint(body, swordHand);
                const Quat gripRot = normalize(conjugate(held.rot) * rot);
                const Vec3 gripPos = rotate(conjugate(held.rot), at - held.pos);
                g_weaponGrip.valid = finite(held.pos);
                g_weaponGrip.set = swordHand == kArmJoints[1][2] ? 1 : 0;
                g_weaponGrip.rot = gripRot;
                g_weaponGrip.pos = gripPos;
            }
        }
    } else if (g_held.sword && g_held.haveLast && g_input.valid && g_input.hand[d].active) {
        rot = held_sword_rotation(sword_base(g_input.hand[d]), c);
        at = hand.pos;
    } else if (deku_leaf_item(game_item(link)) && ld32(link + kCurProc) == kProcLeafGlide) {
        // gliding on the Deku Leaf: the game does not draw it from his posed hand (it stayed above his head, where the
        // glide pose holds it, while the hands followed the controllers: "his hands are holding nothing", reported in
        // the headset). Placed from the hand it is measured on (measure_held: the nearest one gliding), as the game's
        // pose holds it there, so it stands up over your hands
        const Joint gh = read_joint(body, g_held.gameHand);
        if (!finite(gh.pos)) return;
        rot = normalize(gh.rot * g_held.itemRot);
        at = gh.pos + rotate(gh.rot, g_held.itemPos);
        // its handle in both hands: the leaf moved so that its joint nearest them (measure_held) is at the midpoint of
        // his two hands as posed
        const Vec3 h1 = read_joint(body, kArmJoints[1][2]).pos;
        const Vec3 mid = finite(h1) ? (gh.pos + h1) * 0.5f : gh.pos;
        if (g_held.leafHandleJoint >= 0 && finite(g_held.leafHandle)) at = mid - rotate(rot, g_held.leafHandle);
        // (diagnostics) once per glide: what is placed, from which hand, and how far from the eyes (the leaf in view?)
        static uint64_t loggedStep = 0;
        if (interp::logic_steps() > loggedStep + 30) {
            const Vec3 eyes = ld_vec(link + kPos) + g_link.eyeOffset + Vec3{0, g_link.eyeHeight, 0};
            LOG("[vr] Deku Leaf glide: item 0x%X model %08X placed from hand joint %d, its handle joint %d in the hand (%.0f "
                "units from it in the game's pose, %.0f from the leaf's root); the root %.0f from the eyes (%.0f above them)",
                game_item(link), model, g_held.gameHand, g_held.leafHandleJoint, double(g_held.leafHandleGap),
                double(length(g_held.leafHandle)), double(length(at - eyes)), double(at.y - eyes.y));
        }
        loggedStep = interp::logic_steps();
    } else if (itemHand == g_held.gameHand && g_bowHold.valid && bow_in_hand(game_item(link))) {
        // the bow in the hand the game holds it in: its place from the aiming pose (g_bowHold), not the game's
        // attachment of this action, which turned it flat or sideways while walking or standing
        // (2026-11-14) turned by its controller alone: the hand's frame the controller's through the hand's fixed offset
        // (what the rigid hand is posed from, link_arms), not the posed hand, which the wrist's limit may turn back from
        // it. At the posed hand's place. Moving left or right while aiming, the bow turned over with the hand's
        // animated roll ("keeps flipping around upside down", a player's video); asked for: it moves and turns only
        // as the player's hand does. Without the controller or its offset, the posed hand as before
        Quat frame = hand.rot;
        {
            const int side = aim_side(c, game_item(link));
            const int set = g_jointSet[side];
            if (g_input.valid && g_input.hand[side].active && g_ctrlToHandOk[set]) {
                const Quat ctrlHand = normalize(to_game_orientation(g_map, g_input.hand[side].aim.orientation) * g_ctrlToHand[set]);
                if (std::isfinite(ctrlHand.x) && std::isfinite(ctrlHand.w)) frame = ctrlHand;
            }
        }
        rot = normalize(frame * g_bowHold.rot);
        at = hand.pos + rotate(frame, g_bowHold.pos);
        g_drawItemHand = itemHand;
    } else if (itemHand != g_held.gameHand) {
        // another item: the game's attachment, on its hand (the dominant one, or the off hand: off_hand_item),
        // mirrored onto it as the shield's is (his hands' frames are mirror images: unmirrored, an item moved to the
        // other hand is held upside down), flipped on its own axis across his body
        Quat r = g_held.itemRot;
        Vec3 p = g_held.itemPos;
        if (g_mirrorKnown) mirror_held(g_held.itemRot, g_held.itemPos, g_mirrorSign, g_held.itemAcross, r, p);
        rot = normalize(hand.rot * r);
        at = hand.pos + rotate(hand.rot, p);
        g_drawItemHand = itemHand;  // its hand closes around it (apply_hands)
        // The Wind Waker points forward, the way its controller points (asked for, 2026-11-10: "sometimes the windwaker
        // turn around and points at link instead of pointing forward ... can only point forward"). Its place in the hand
        // is the game's animation's, taken each step and mirrored onto this hand, and some of the conducting animations
        // turn it round in his hand. Its length axis (its own axis most along the controller's aim, chosen once while
        // held) pointing back against the aim: turned half round about its hand, across, so it points forward again
        if (game_item(link) == kWindWakerItem && g_input.valid) {
            const int side = aim_side(c, game_item(link));
            static int lengthAxis = -1;
            static uint32_t axisModel = 0;
            if (model != axisModel) lengthAxis = -1, axisModel = model;
            if (g_input.hand[side].active) {
                const Vec3 aim = normalize(to_game_dir(g_map, rotate(g_input.hand[side].aim.orientation, Vec3{0, 0, -1})));
                const Vec3 axes[3] = {rotate(rot, Vec3{1, 0, 0}), rotate(rot, Vec3{0, 1, 0}), rotate(rot, Vec3{0, 0, 1})};
                if (lengthAxis < 0 && finite(aim)) {
                    float best = -1;
                    for (int i = 0; i < 3; ++i)
                        if (std::fabs(dot(axes[i], aim)) > best) best = std::fabs(dot(axes[i], aim)), lengthAxis = i;
                    LOG("[vr] Wind Waker: its length is its axis %d (held pointing forward, along the controller)", lengthAxis);
                }
                if (lengthAxis >= 0 && finite(aim) && dot(axes[lengthAxis], aim) < 0) {
                    const Vec3 across = axes[(lengthAxis + 1) % 3];
                    const Quat half = axis_angle(across, kPi);
                    rot = normalize(half * rot);
                    at = hand.pos + rotate(half, at - hand.pos);
                    static uint64_t flipLogStep = 0;
                    static uint32_t flips = 0;
                    ++flips;
                    if (interp::logic_steps() > flipLogStep + 90) {
                        flipLogStep = interp::logic_steps();
                        LOG("[vr] Wind Waker: turned back to point forward (it pointed back at Link; %u frames so far)", flips);
                    }
                }
            }
        }
    } else {
        return;  // already in the dominant hand: the game's own attachment to the posed hand
    }
    // the sword moved by vr.swordOffset* in the sword-hand controller's grip space, so its handle sits in the fist
    // (right-handed play: the game's grip mirrored onto the hand; a picked-up weapon has vr.stickOffset*)
    if (g_held.sword && game_item(link) == kItemSword && !c.leftHanded && g_input.valid && g_input.hand[d].active)
        at = at + to_game_dir(g_map, rotate(g_input.hand[d].grip.orientation,
                                            Vec3{c.swordOffsetX, c.swordOffsetY, c.swordOffsetZ})) * world_scale();
    if (!finite(at)) return;
    ++g_heldPlaced;
    // the sword moved to Link's other hand: his hands are set for it after this (apply_hands)
    if (g_held.sword && swordHand != g_held.gameHand) g_drawSwordHand = swordHand;
    // the blade, and the hilt in the game's place on it: one sword
    g_heldTarget = {model, rot, at, true};
    // the Master Sword's glow (kSwordGlowModel): its base matrix moved as the blade is, before the game calculates it
    // later in this draw. It had stayed where the game holds the sword, in Link's left hand (reported in the headset,
    // right-handed). Moved from the blade's root as it is now, so a later pass of the same step moves it no further
    const uint32_t glow = g_held.sword ? ld32(link + kSwordGlowModel) : 0;
    uint16_t bladeCount = 0;
    const uint32_t bladeMtx = glow ? matrices_of(model, bladeCount) : 0;
    const Joint bladeBefore = bladeMtx ? read_joint(bladeMtx, 0) : Joint{};
    // a picked-up weapon is its own actor: placed in its own draw (after this one), from its own calculation
    if (game_item(link) != kItemEnemyWeapon) place(model, rot, at);
    if (bladeMtx && finite(bladeBefore.pos)) {
        move_matrices(glow + kModelBaseMtx, 1, bladeBefore.pos, at, normalize(rot * conjugate(bladeBefore.rot)));
        static bool logged = false;
        if (!logged) {
            logged = true;
            LOG("[vr] sword: its glow moved with the blade");
        }
    }
    g_linkDrawnFrame = render::frame_count();
    if (g_held.sword && g_held.hiltOnHand) {
        g_held.hiltPlaced = at + rotate(rot, g_held.hiltPos);
        place(ld32(link + kHiltModel), normalize(rot * g_held.hiltRot), g_held.hiltPlaced);
    }
    // one piece with the hand holding it (each pass places it from that hand: frame_correct_pose)
    if (g_held.sword && game_item(link) != kItemEnemyWeapon) {
        lock_to_hand(kLockBlade, model, body, itemHand);
        if (g_held.hiltOnHand) lock_to_hand(kLockHilt, ld32(link + kHiltModel), body, itemHand);
    } else if (deku_leaf_item(game_item(link)) && ld32(link + kCurProc) == kProcLeafGlide) {
        // gliding: the open leaf one piece with its hand too (the blade's slot: no sword is in hand meanwhile). Placed
        // only at the step, it stayed while the hand was re-aimed each pass between steps, and came loose from the
        // hand and back (reported in the headset: "the leaf is moving in and out of Link's hands on its own")
        lock_to_both_hands(kLockBlade, model, body);
    }
}

// ---- the telescope (docs/VR_TELESCOPE.md)
// The game's telescope is its first-person camera (dCamera_c::subjectCamera) with zoom: while Link looks through it
// (player status 0 TELESCOPE_LOOK, play +0x5CD8 bit 0x200000) the camera's field of view narrows from the view's
// (by 0.444 at once, then the zoom the left stick's Y moves between its limits: dCamMath::zoomFovy). In VR the
// headset's field of view replaces the camera's, so that zoom never showed. Its magnification is the ratio of the
// tangents of the normal view's field of view (remembered from normal play) and the telescope's. The Picto Boxes
// (docs/VR_PICTO_BOX.md) aim with the same camera and zoom: the same magnification, from their own field of view, so
// each keeps its own limits.
// the Picto Box's viewfinder size while one is aimed in VR (vr.pictoBoxSize, 0.5 to 1), else 1: the layouts and the
// photo's frame (aspect.cpp picto_factors) take the same value
float picto_frame_scale() {
    if (!running() || telescope_view() || !picto_view()) return 1.0f;
    return std::clamp(config().pictoBoxSize, 0.5f, 1.0f);
}
std::atomic<float> g_normalFovy{0};
float telescope_magnification(float gameFovy) {
    if (!running() || !std::isfinite(gameFovy) || !(gameFovy > 1.0f && gameFovy < 170.0f)) return 1.0f;
    const bool scope = subject_zoom_view();
    if (!scope) {
        if (aspect::gameplay_camera()) g_normalFovy = gameFovy;
        return 1.0f;
    }
    const float normal = g_normalFovy.load() > 1.0f ? g_normalFovy.load() : 60.0f;
    const float m = zoom_magnification(normal, gameFovy);
    static float logged = 0;
    if (std::fabs(m - logged) > 0.25f * std::max(1.0f, logged)) {
        logged = m;
        LOG("[vr] %s: %.1fx (the game's field of view %.1f degrees, normally %.1f)", telescope_view() ? "telescope" : "Picto Box",
            double(m), double(gameFovy), double(normal));
    }
    return m;
}

// ---- pointing aim (docs/VR_AIMING.md)
// the body while aiming: setBodyAngleToCamera turns Link to the aim and bends his spine (mBodyAngle, joint 2 in
// jointBeforeCB) by its pitch. Pointing with a hand, that bent and twisted the body under the head (reported in the
// headset with the bow: the body out of place); the arrows, hooks and boomerang take their direction from
// mBodyAngle, so it stays, and only the spine's pose leaves it out
// (a quarter of the game's size, then a quarter of that: asked for twice in the headset)
// With the red laser on (vr.aimLaser, its dot at the sight's own point, bright on a valid target): not drawn at all,
// two dots showed with the hookshot otherwise (reported in the headset)
float sight_scale() {
    const bool on = running() && !g_thirdPerson.load() && aspect::gameplay_camera();
    const bool laser = on && config().aimLaser;
    static int logged = -1;
    if (on && logged != int(laser)) {
        logged = int(laser);
        LOG("[vr] aiming sight: %s", laser ? "not drawn (the laser's dot marks the point)" : "drawn at 1/16 of the game's size");
    }
    return !on ? 1.0f : laser ? 0.0f : 0.0625f;
}
// ---- the hands every frame (docs/VR_ARM_ANIMATION.md, "Hands every frame")
// The arms are aimed once a step (link_arms) and in-between frames blend two steps' arms, so the drawn hands trailed
// the controllers by about a step, and by a different amount each frame as frames came unevenly: shaking hands while
// moving, turning and stick turning (reported in the headset). Each pass the drawn (blended) arm is re-solved from its
// own shoulder, bone lengths and elbow plane to the wrist moved by how far the controller's target has moved since
// (g_frameHand, from the camera override), and the hand turned by the controller's turn since; his hands model and the
// models he holds move rigidly with the hand. The step's styling (the elbow, the shoulders, the sword's wrist) stays.
constexpr uint32_t kHandsModel = 0xCF4;  // daPy_lk_c::mpHandsModel
constexpr uint32_t kBraceletModel = 0x4434;  // daPy_lk_c::mpPringModel (the Power Bracelets)
float be_float(uint32_t w) {
    w = __builtin_bswap32(w);
    float f;
    std::memcpy(&f, &w, 4);
    return f;
}
uint32_t float_be(float f) {
    uint32_t w;
    std::memcpy(&w, &f, 4);
    return __builtin_bswap32(w);
}
Joint be_joint(const uint32_t* m) {
    float f[12];
    for (int i = 0; i < 12; ++i) f[i] = be_float(m[i]);
    return joint_from_matrix(f);
}
void put_be_joint(uint32_t* m, const Joint& j) {
    float f[12];
    matrix_from_joint(j, f);
    for (int i = 0; i < 12; ++i) m[i] = float_be(f[i]);
}
// a joint moved rigidly with a hand's move
Joint moved_with(const Joint& j, const HandMove& h) {
    Joint out = j;
    out.rot = normalize(h.rot * j.rot);
    out.pos = h.to + rotate(h.rot, j.pos - h.from);
    return out;
}
void hook_laser_drawn(Vec3 muzzleGame, Vec3 barrelGame);  // (the aiming laser, below)
// the arrow square to the bow (g_bowRest): its rest, its way (the bow's +X) and its nock (the drawing hand's place
// along that way, the head kept kHeadPastBow past the rest); false until the bow has been drawn
bool bow_arrow_square(uint64_t pass, Vec3& rest, Vec3& dir, Vec3& nock) {
    const DrawnHand& hs = g_drawnHand[g_jointSet[0]];
    const DrawnHand& hb = g_drawnHand[g_jointSet[1]];
    auto usable = [&](const DrawnHand& h) { return (h.serial == pass || h.serial + 1 == pass) && finite(h.pos); };
    if (!g_bowRest.valid || !usable(hs) || !usable(hb)) return false;
    rest = hb.pos + rotate(hb.rot, g_bowRest.inHand);
    dir = normalize(rotate(hb.rot, g_bowRest.axisInHand));
    if (!finite(rest) || !finite(dir)) return false;
    // beside the grip (kBowRestSideZ), on the side facing the eyes, chosen when the arrow is put on
    const Vec3 side = normalize(rotate(hb.rot, g_bowRest.sideInHand));
    static int chosen = 0;  // 0: not chosen; 1: -Z; 2: +Z
    static bool loggedSide = false;
    if (!g_bowOnBow) chosen = 0, loggedSide = false;
    if (!chosen && finite(side)) {
        chosen = g_passHeadValid && dot(side, g_passHead.position - rest) > 0 ? 2 : 1;
        if (!loggedSide) {
            loggedSide = true;
            LOG("[vr] bow: the arrow beside the grip on its %s side (Z %.2f), the side facing the eyes",
                chosen == 2 ? "+Z" : "-Z", double(kBowRestSideZ[chosen - 1]));
        }
    }
    if (chosen && finite(side)) rest = rest + side * (kBowRestSideZ[chosen - 1] - kBowRest[2]);
    const float back = std::clamp(dot(rest - hs.pos, dir), 2.0f, kArrowLength - kHeadPastBow);
    nock = rest - dir * back;
    return finite(nock);
}
static bool frame_correct_pose(uint32_t model, uint32_t n, uint32_t* w, float t) {
    (void)t;
    if (!model || !w || !running() || g_thirdPerson.load() || !play_view()) return false;
    const uint32_t link = g_link.link;
    if (!link || !g_link.valid) return false;
    const bool body = model == ld32(link + kBodyModel);
    const bool hands = model == ld32(link + kHandsModel);
    const bool heldModel = model == ld32(link + kEquipModel) || model == ld32(link + kHiltModel) ||
                           model == ld32(link + kShieldModel) || model == ld32(link + kSwordGlowModel) ||
                           model == ld32(link + kShieldLightModel);
    // the Power Bracelets: the game copies his forearms into its joints 1 (left) and 2 (right) each step
    // (daPy_lk_c's setItemModel: CL_JNT_LARMB / RARMB); they shook on the re-aimed arms (reported in the headset)
    const bool bracelets = model == ld32(link + kBraceletModel);
    // a weapon picked up from an enemy (the stick): its own actor's model, placed at the tracked hand by its draw
    // (weapon_drawing) once a step's hand; it shook back and forth against the hand while the view turned (the right
    // stick: the hands re-aimed every frame, the stick not; reported in the headset, as the bracelets had)
    const uint32_t keptWeapon = game_item(link) == kItemEnemyWeapon ? ld32(link + kKeptEquipActor) : 0;
    const bool weapon = keptWeapon && model == ld32(keptWeapon + kBokoModel);
    // the arrow on the bow (g_bowLine): the bow aimed in first person, the arrow kept on Link's hand
    const uint32_t keptArrow = keep_bow_hand(link) && bow_in_hand(ld16(link + 0x69B0)) ? ld32(link + kKeptEquipActor) : 0;
    const bool arrow = keptArrow && model == ld32(keptArrow + kArrowModel);
    const bool glow = keptArrow && g_arrowGlow.arrow == keptArrow && model == g_arrowGlow.model &&
                      ld32(g_arrowGlow.actor + kGlowModel) == model;  // (still that effect's model)
    if (!body && !hands && !heldModel && !bracelets && !weapon && !arrow && !glow) return false;
    const Config c = config();
    if (!c.armIK) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_head.calibrated()) return false;
    const uint64_t pass = g_passSerial;
    if (body) {
        bool changed = false;
        // the view's turn by the stick since the step drawn (g_head.turn_total() against the steps' own, blended as Link's model
        // is): his whole body turned by it, about where he stands, every pass. His facing follows a turn only at the
        // next step, and his model between two steps' facings: while the stick turned the view his body trailed it
        // and the arms, on the controllers every pass, twisted against it (reported in the headset). Turns only: not
        // recentring, ladders or ledges (the view turns to Link there)
        const float stepTurn = g_link.turnPrev + (g_link.turnCur - g_link.turnPrev) * std::clamp(t, 0.0f, 1.0f);
        const float bodyTurn = g_head.turn_total() - stepTurn;
        const bool turning = std::isfinite(bodyTurn) && std::fabs(bodyTurn) > 1e-5f && std::fabs(bodyTurn) < 3.0f;
        const Quat turnRot = yaw_quat(turning ? bodyTurn : 0.0f);
        // (about his eye point, blended as the anchor is: where the view turns about; vr_camera.h turn_pivot)
        const float tc = std::clamp(t, 0.0f, 1.0f);
        const Vec3 eyeOffset = g_link.eyeBlendSeeded ? lerp(g_link.prevEyeOffset, g_link.eyeOffset, tc) : g_link.eyeOffset;
        const Vec3 pivot = turn_pivot(lerp(g_link.prevPos, g_link.pos, tc), eyeOffset, g_link.offsetSeeded);
        g_bodyTurn = {turning, pivot, turnRot, pass};
        Joint handBlend[2], lowerBlend[2];  // as blended, before the turn (what models on them are placed against)
        for (int set = 0; set < 2; ++set) {
            const uint32_t jl = uint32_t(kArmJoints[set][1]), jh = uint32_t(kArmJoints[set][2]);
            if (jh < n) handBlend[set] = be_joint(w + 12 * jh);
            if (jl < n) lowerBlend[set] = be_joint(w + 12 * jl);
        }
        if (turning) {
            for (uint32_t j = 0; j < n; ++j) {
                Joint jt = be_joint(w + 12 * j);
                if (!finite(jt.pos)) continue;
                jt.pos = pivot + rotate(turnRot, jt.pos - pivot);
                jt.rot = normalize(turnRot * jt.rot);
                put_be_joint(w + 12 * j, jt);
            }
            changed = true;
        }
        for (int set = 0; set < 2; ++set) {  // each hand as drawn (corrected below where its controller drives it)
            const uint32_t jl = uint32_t(kArmJoints[set][1]), jh = uint32_t(kArmJoints[set][2]);
            g_handMove[set].valid = g_foreMove[set].valid = false;
            if (jh >= n) continue;
            const Joint h = be_joint(w + 12 * jh);
            if (g_drawnHand[set].serial != pass) g_drawnHandPrev[set] = g_drawnHand[set];  // (the pass before: lock_target)
            if (finite(h.pos)) g_drawnHand[set] = {h.rot, h.pos, pass};
            if (const Joint lo = be_joint(w + 12 * jl); jl < n && finite(lo.pos)) g_drawnFore[set] = {lo.rot, lo.pos, pass};
            // (the game's own hand and forearm this pass, blended as every model's joints are and before any turn or
            // controller: what the Power Bracelets' fixed place against the hand is learned from, the same pass's blend
            // as their own copy of his forearm)
            if (finite(handBlend[set].pos)) g_blendHand[set] = {handBlend[set].rot, handBlend[set].pos, pass};
            if (finite(lowerBlend[set].pos)) g_blendFore[set] = {lowerBlend[set].rot, lowerBlend[set].pos, pass};
            if (turning && finite(handBlend[set].pos) && finite(lowerBlend[set].pos)) {
                // (what is on the hand and the forearm turns with them: a controller below may move them further)
                g_handMove[set] = {true, handBlend[set].pos, h.pos, normalize(h.rot * conjugate(handBlend[set].rot)), pass};
                const Joint lo = be_joint(w + 12 * jl);
                g_foreMove[set] = {true, lowerBlend[set].pos, lo.pos, normalize(lo.rot * conjugate(lowerBlend[set].rot)), pass};
            }
        }
        for (int side = 0; side < 2; ++side) {  // (controller side: its Link arm's joints, its tracking weight)
            const int set = g_jointSet[side];
            HandMove& move = g_handMove[set];
            const FrameHand& f = g_frameHand[side];
            const float weight = g_armWeight[side];
            if (!f.valid || f.serial != pass || weight <= 0) continue;
            const uint32_t ju = uint32_t(kArmJoints[set][0]), jl = uint32_t(kArmJoints[set][1]), jh = uint32_t(kArmJoints[set][2]);
            if (jh >= n) continue;
            Joint upper = be_joint(w + 12 * ju), lower = be_joint(w + 12 * jl), hand = be_joint(w + 12 * jh);
            if (!finite(upper.pos) || !finite(lower.pos) || !finite(hand.pos)) continue;
            const ArmChain chain{length(lower.pos - upper.pos), length(hand.pos - lower.pos)};
            if (!(chain.upper > 1.0f && chain.lower > 1.0f)) continue;
            // the elbow's side of the shoulder-to-wrist line, as drawn: the same bend plane
            const Vec3 line = normalize(hand.pos - upper.pos);
            Vec3 pole = (lower.pos - upper.pos) - line * dot(lower.pos - upper.pos, line);
            if (!finite(pole) || length(pole) < 1e-3f) pole = Vec3{0, -1, 0};
            // the controller's place this pass (its offset is against the blended hand: the step's place in the
            // view of now); with the arm's weight below 1, between that and the hand as turned with the body
            const Vec3 target = lerp(hand.pos, handBlend[set].pos + f.delta, weight);
            const ArmSolution sol = solve_arm(upper.pos, target, pole, chain);
            if (!finite(sol.elbow) || !finite(sol.wrist)) continue;
            upper.rot = normalize(rotation_between(lower.pos - upper.pos, sol.elbow - upper.pos) * upper.rot);
            lower.rot = normalize(rotation_between(hand.pos - lower.pos, sol.wrist - sol.elbow) * lower.rot);
            lower.pos = sol.elbow;
            hand.pos = sol.wrist;
            hand.rot = normalize(slerp(normalize(turnRot * handBlend[set].rot),
                                       f.haveHandNow ? f.handNow : normalize(f.turn * handBlend[set].rot), weight));
            // the shield hand on the shield's handle this pass, as at the step (shield_hand)
            if (side != dominant_side(c)) {
                Joint at = hand;
                at.pos = sol.wrist;
                Quat onHandle;
                if (shield_hand(at, c, dominant_side(c), onHandle)) hand.rot = normalize(slerp(hand.rot, onHandle, weight));
            }
            put_be_joint(w + 12 * ju, upper);
            put_be_joint(w + 12 * jl, lower);
            put_be_joint(w + 12 * jh, hand);
            g_drawnHand[set] = {hand.rot, hand.pos, pass};
            g_drawnFore[set] = {lower.rot, lower.pos, pass};
            move.from = handBlend[set].pos;
            move.to = hand.pos;
            move.rot = normalize(hand.rot * conjugate(handBlend[set].rot));
            move.valid = true;
            move.serial = pass;
            HandMove& fore = g_foreMove[set];
            fore.from = lowerBlend[set].pos;
            fore.to = lower.pos;
            fore.rot = normalize(lower.rot * conjugate(lowerBlend[set].rot));
            fore.valid = true;
            fore.serial = pass;
            changed = true;
        }
        static uint64_t logged = 0;
        if (changed && ++logged % 900 == 1) {
            const FrameHand& f = g_frameHand[dominant_side(c)];
            LOG("[vr] hands every frame: arms re-aimed to the controllers (the sword hand's moved %.1f units this frame)",
                f.valid ? double(length(f.delta)) : 0.0);
        }
        return changed;
    }
    // his hands model (each joint with its hand) and what he holds (the whole model with the hand it is on)
    auto nearest = [&](Vec3 at) -> const HandMove* {
        const HandMove* best = nullptr;
        float bestD = 25.0f;
        for (const HandMove& h : g_handMove)
            if (h.valid && h.serial == pass) {
                const float d = length(at - h.from);
                if (d < bestD) bestD = d, best = &h;
            }
        return best;
    };
    bool changed = false;
    if (bracelets) {
        // (2026-11-14 and 2026-11-15, players, three times: the bracelets "rotate around the hands instead of staying in
        // the same spot attached to the hands"; asked for: "lock them into the hands position in 1st person VR mode")
        // The game copies his forearms (CL_JNT_LARMB 7 / RARMB 11) into the bracelets' joints 1 and 2 each step
        // (daPy_lk_c::setItemModel). Before, with empty hands they were moved by the forearm's change (g_foreMove), so
        // they kept the forearm's roll; their turn against the hand was learned again every such frame from that
        // turning source, and with an item out they took the last angle learned plus a turn onto the drawn forearm.
        // Now: ONE fixed place against the hand per arm: the forearm's in his idle pose (g_idleForeRot, measured with the
        // hands; 2026-11-29: "my power braclets in the wrong spot". It was averaged over the first 30 passes whatever his
        // wrist was doing: the locks logged were 24 to 110 degrees off the arm's line, a different one each session), and
        // the bracelet's own in the forearm's frame, averaged over kLearnFrames passes with empty hands, which the wrist
        // does not change. Every pass after, empty hands or an item out, each bracelet is placed rigidly on the hand as drawn
        // (g_drawnHand). Until learned: as before (the forearm's change)
        constexpr int kLearnFrames = 30;
        static Quat lockRot[2];
        static Vec3 lockPos[2];
        static int learnN[2] = {0, 0};
        static Vec3 written[2];  // what was put in the joint last: a pass after that is not the game's own copy
        static bool wrote[2] = {false, false};
        static uint64_t locked = 0, learning = 0, fallback = 0;
        static uint64_t lockedStale = 0, lockedEmpty = 0, lockedItem = 0, lockedNoHand = 0;
        static double proofAngle = 0, proofDist = 0, gameOff = 0, elbowGap = 0, copyGapMin = 1e9;
        static uint64_t learnSeen = 0;
        static auto since = std::chrono::steady_clock::now();
        const bool emptyHands = game_item(link) == kItemNone;
        for (int set = 0; set < 2; ++set) {
            const uint32_t j = uint32_t(set + 1);
            if (j >= n) continue;
            const DrawnHand& hd = g_drawnHand[set];
            const bool fresh = hd.serial == pass || hd.serial + 1 == pass;
            Joint b = be_joint(w + 12 * j);
            const bool gameCopy = !(wrote[set] && same(b.pos, written[set]));
            // learning: the game's forearm copy against the game's own hand, both from THIS pass's blend (g_blendHand,
            // recorded by the body's correction before any turn or controller). (First try, 2026-11-15: against the
            // hand link_arms read at the step, another moment than the blended copy: the place came out 22 and 31 units
            // off, 151 and 77 degrees, and the bracelets were not seen in the headset.) Only when the copy is on the
            // game's forearm this pass (kCopyGap: the same moment and space), else not learned from
            (void)gameCopy;
            const DrawnHand& gh = g_blendHand[set];
            const DrawnHand& gf = g_blendFore[set];
            // (this pass's, or the one before when the bracelets are drawn before his body: the copy's gap from the
            // forearm below decides whether the two are the same moment)
            const bool samePass = gh.serial == gf.serial && (gh.serial == pass || gh.serial + 1 == pass);
            const float copyGap = samePass && finite(b.pos) ? length(b.pos - gf.pos) : 1e9f;
            constexpr float kCopyGap = 2.0f;
            if (learnN[set] < kLearnFrames && emptyHands) {
                ++learnSeen;
                if (samePass) copyGapMin = std::min(copyGapMin, double(copyGap));
            }
            if (learnN[set] < kLearnFrames && emptyHands && samePass && copyGap < kCopyGap && std::isfinite(b.rot.w) &&
                finite(gf.pos) && std::isfinite(gf.rot.w)) {
                const Quat off = normalize(conjugate(gf.rot) * b.rot);  // (in the forearm's frame)
                const Vec3 offPos = rotate(conjugate(gf.rot), b.pos - gf.pos);
                {
                    const float k = 1.0f / float(learnN[set] + 1);
                    lockRot[set] = learnN[set] ? normalize(slerp(lockRot[set], off, k)) : off;
                    lockPos[set] = learnN[set] ? lockPos[set] + (offPos - lockPos[set]) * k : offPos;
                    if (++learnN[set] == kLearnFrames)
                        LOG("[vr] Power Bracelets: the %s one's place on the forearm: offset turn (w x y z) %.4f %.4f %.4f "
                            "%.4f = %.1f degrees from it, place %.2f %.2f %.2f (%.1f units) in the forearm's frame "
                            "(the bracelet joint is the forearm's copy: its origin at the elbow, the band near the wrist), "
                            "from %d passes of the game's own blended pose with empty hands (the copy %.2f units from the "
                            "game's forearm); model joints %u",
                            set ? "right" : "left", double(lockRot[set].w), double(lockRot[set].x),
                            double(lockRot[set].y), double(lockRot[set].z),
                            double(angle_between(lockRot[set], Quat{}) * 180.0f / kPi), double(lockPos[set].x),
                            double(lockPos[set].y), double(lockPos[set].z), double(length(lockPos[set])), kLearnFrames,
                            double(copyGap), n);
                    ++learning;
                }
            }
            // locked: its turn ONLY the drawn hand's times the one fixed offset (nothing from the animation or the
            // forearm). The hand as drawn this pass or the one before; a hand older than that is still the hand (never the
            // forearm again once locked), counted as stale
            const bool everDrawn = hd.serial != ~0ull && finite(hd.pos) && std::isfinite(hd.rot.w);
            if (learnN[set] >= kLearnFrames && everDrawn && g_idleForeClear > 0) {
                const Quat want = normalize(hd.rot * g_idleForeRot[set] * lockRot[set]);
                const Vec3 wantPos = hd.pos + rotate(hd.rot, g_idleForePos[set] + rotate(g_idleForeRot[set], lockPos[set]));
                const Quat gameRot = b.rot;  // (diagnostics: the game's forearm copy this pass, overridden)
                b.rot = want;
                b.pos = wantPos;
                put_be_joint(w + 12 * j, b);
                written[set] = b.pos;
                wrote[set] = true;
                changed = true;
                ++locked;
                if (!fresh) ++lockedStale;
                // (proof, read back from the matrix this pass draws: w is copied to the model's matrices and drawn
                // right after, interp.cpp draw_turned / the blend's draw) its angle and distance from hand * offset
                const Joint back = be_joint(w + 12 * j);
                proofAngle = std::max(proofAngle, double(angle_between(back.rot, want) * 180.0f / kPi));
                proofDist = std::max(proofDist, double(length(back.pos - wantPos)));
                if (std::isfinite(gameRot.w))
                    gameOff = std::max(gameOff, double(angle_between(gameRot, want) * 180.0f / kPi));
                // (where it is: its origin against the drawn forearm's, the elbow; near 0 with the wrist straight, a few
                // units with it bent. Far off: the band is not on the arm and is not seen)
                if (g_drawnFore[set].serial == pass && finite(g_drawnFore[set].pos))
                    elbowGap = std::max(elbowGap, double(length(wantPos - g_drawnFore[set].pos)));
                if (emptyHands) ++lockedEmpty; else ++lockedItem;
                continue;
            }
            if (learnN[set] >= kLearnFrames) ++lockedNoHand;  // (locked, but no drawn hand yet: the fallback below)
            // not learned yet (or no drawn hand this pass): as before, moved by the forearm's change
            const HandMove& f = g_foreMove[set];
            if (f.valid && f.serial == pass) {
                b = moved_with(b, f);
                put_be_joint(w + 12 * j, b);
                written[set] = b.pos;
                wrote[set] = true;
                changed = true;
            }
            ++fallback;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - since >= std::chrono::seconds(10)) {
            since = now;
            if (locked || learning || fallback)
                LOG("[vr] Power Bracelets (10 s): %llu placed locked to the hand (%llu with empty hands, %llu with an "
                    "item out, %llu from a hand older than a pass); drawn bracelet against hand * offset: %.3f degrees, "
                    "%.3f units at most (must be 0); its origin up to %.1f units from the drawn elbow (on the arm: about "
                    "0 to 8); the game's forearm copy was up to %.0f degrees off it (overridden); %llu learning passes "
                    "(left %d, right %d of %d; %llu empty-hand passes looked at, the copy at least %.2f units from the "
                    "game's forearm in them, under 2 needed); %llu by the forearm (%llu of them locked but no drawn hand "
                    "yet)",
                    (unsigned long long)locked, (unsigned long long)lockedEmpty, (unsigned long long)lockedItem,
                    (unsigned long long)lockedStale, proofAngle, proofDist, elbowGap, gameOff,
                    (unsigned long long)learning, learnN[0], learnN[1], kLearnFrames, (unsigned long long)learnSeen,
                    copyGapMin > 1e8 ? -1.0 : copyGapMin, (unsigned long long)fallback, (unsigned long long)lockedNoHand);
            locked = learning = fallback = 0;
            lockedStale = lockedEmpty = lockedItem = lockedNoHand = 0;
            proofAngle = proofDist = gameOff = elbowGap = 0;
            copyGapMin = 1e9;
            learnSeen = 0;
        }
        return changed;
    }
    if (weapon) {
        // rigidly in the hand as drawn this pass (g_drawnHand, g_weaponGrip): its base at that hand times its grip, its
        // joints moved there from the base their (blended) root is in. The hand's place of the pass before when the
        // weapon is drawn before the body in a pass
        const int set = g_jointSet[dominant_side(c)];
        const DrawnHand& hd = g_drawnHand[set];
        const bool fresh = hd.serial == pass, stale = hd.serial + 1 == pass;
        if (!g_weaponGrip.valid || !g_weaponGrip.rootValid || g_weaponGrip.set != set || !(fresh || stale)) {
            ++g_weaponPlaced.none;
            return false;
        }
        const Quat baseRot = normalize(hd.rot * g_weaponGrip.rot);
        const Vec3 basePos = hd.pos + rotate(hd.rot, g_weaponGrip.pos);
        const Joint root = be_joint(w);
        const Quat fromRot = normalize(root.rot * conjugate(g_weaponGrip.rootRot));
        const Vec3 fromPos = root.pos - rotate(fromRot, g_weaponGrip.rootPos);
        if (!finite(basePos) || !finite(fromPos)) { ++g_weaponPlaced.none; return false; }
        HandMove m;
        m.valid = true;
        m.from = fromPos;
        m.to = basePos;
        m.rot = normalize(baseRot * conjugate(fromRot));
        for (uint32_t j = 0; j < n; ++j) put_be_joint(w + 12 * j, moved_with(be_joint(w + 12 * j), m));
        ++(fresh ? g_weaponPlaced.fresh : g_weaponPlaced.stale);
        return true;
    }
    if (glow) {  // on the arrow as it is drawn this pass: the same line, from the same hands
        Vec3 rest, dir, nock;
        if (!bow_arrow_square(pass, rest, dir, nock)) return false;
        const DrawnHand& hs = g_drawnHand[g_jointSet[0]];
        const DrawnHand& hb = g_drawnHand[g_jointSet[1]];
        const Quat inv = conjugate(hb.rot);
        ArrowOnBow a;
        if (!arrow_on_bow(hs.pos, hb.pos, hb.rot, rotate(inv, rest - hb.pos), rotate(inv, dir), kArrowLength - kHeadPastBow, a))
            return false;
        const Joint root = be_joint(w);
        if (!finite(root.pos)) return false;
        HandMove m;
        m.valid = true;
        m.from = root.pos;
        m.to = a.glow;
        m.rot = normalize(a.rot * conjugate(root.rot));
        for (uint32_t j = 0; j < n; ++j) put_be_joint(w + 12 * j, moved_with(be_joint(w + 12 * j), m));
        return true;
    }
    if (arrow) {
        // along the line from the drawing hand (the left, vr_bow.h) through the bow hand, as drawn this pass (or the
        // pass before, drawn before his body); its model's +Z is the way it flies, its origin the nock (a stuck arrow's
        // model is placed 50 units back from where it hit: setStopActorMatrix; placed at the head, the whole arrow stood
        // an arrow's length ahead of the hand, reported in the headset)
        const DrawnHand& hs = g_drawnHand[g_jointSet[0]];
        const DrawnHand& hb = g_drawnHand[g_jointSet[1]];
        auto usable = [&](const DrawnHand& h) { return h.serial == pass || h.serial + 1 == pass; };
        if (!usable(hs) || !usable(hb) || !finite(hs.pos) || !finite(hb.pos)) return false;
        // (through the bow's arrow rest as drawn, kBowRest, g_bowRest: its place in the bow hand's frame, from this pass's
        // or the last's bow; the bow hand itself until the bow has been drawn)
        const Vec3 bowPoint = g_bowRest.valid ? hb.pos + rotate(hb.rot, g_bowRest.inHand) : hb.pos;
        {
            static int onRest = 0, onHand = 0;
            static double moved = 0;
            static auto since = std::chrono::steady_clock::now();
            if (g_bowRest.valid) ++onRest, moved += double(length(bowPoint - hb.pos));
            else ++onHand;
            if (std::chrono::steady_clock::now() - since > std::chrono::seconds(10)) {
                if (onRest || onHand)
                    LOG("[vr] bow: the arrow through the bow's rest %d passes (%d through the bow hand: no bow drawn yet); the "
                        "rest %.1f units from the bow hand's joint on average (in the hand: %.1f %.1f %.1f)", onRest, onHand,
                        onRest ? moved / onRest : 0.0, double(g_bowRest.inHand.x), double(g_bowRest.inHand.y),
                        double(g_bowRest.inHand.z));
                onRest = onHand = 0;
                moved = 0;
                since = std::chrono::steady_clock::now();
            }
        }
        Vec3 sqRest, sqDir, sqNock;
        const bool square = bow_arrow_square(pass, sqRest, sqDir, sqNock);
        const Vec3 nock = square ? sqNock : hs.pos, toBow = bowPoint - nock;
        if (!(length(toBow) > 1.0f)) return false;
        const Vec3 dir = square ? sqDir : normalize(toBow);
        {
            // (proof, every 10 s: passes square to the bow, and how far that turned it from the line between the hands)
            static int sq = 0, between = 0;
            static double turned = 0, turnedMax = 0;
            static auto since2 = std::chrono::steady_clock::now();
            if (square) {
                ++sq;
                const double a = std::acos(std::clamp(double(dot(sqDir, normalize(bowPoint - hs.pos))), -1.0, 1.0)) * 180.0 / kPi;
                if (std::isfinite(a)) turned += a, turnedMax = std::max(turnedMax, a);
            } else {
                ++between;
            }
            if (std::chrono::steady_clock::now() - since2 > std::chrono::seconds(10)) {
                if (sq || between)
                    LOG("[vr] bow: the arrow square to the bow %d passes (%d between the hands: no bow drawn yet); %.1f degrees "
                        "from the line between the hands on average, %.1f at most", sq, between, sq ? turned / sq : 0.0,
                        turnedMax);
                sq = between = 0;
                turned = turnedMax = 0;
                since2 = std::chrono::steady_clock::now();
            }
        }
        Vec3 head = nock + dir * kArrowLength;
        const float past = dot(head - bowPoint, dir);
        if (past < kHeadPastBow) head = head + dir * (kHeadPastBow - past);
        // its roll from the bow hand's up (the fletching turns with the bow)
        Vec3 side = cross(rotate(hb.rot, Vec3{0, 1, 0}), dir);
        if (!(length(side) > 1e-3f)) side = cross(Vec3{0, 1, 0}, dir);
        if (!(length(side) > 1e-3f)) side = Vec3{1, 0, 0};
        side = normalize(side);
        const Quat rot = from_basis(side, cross(dir, side), dir);
        const Joint root = be_joint(w);
        if (!finite(root.pos) || !finite(head)) return false;
        HandMove m;
        m.valid = true;
        m.from = root.pos;
        m.to = head - dir * kArrowLength;  // (the nock: at the drawing hand, or behind it with the head held past the bow)
        m.rot = normalize(rot * conjugate(root.rot));
        for (uint32_t j = 0; j < n; ++j) put_be_joint(w + 12 * j, moved_with(be_joint(w + 12 * j), m));
        {
            std::lock_guard<std::mutex> lock(g_bowLineMutex);
            g_bowLine = {true, nock, dir, head, keptArrow};
        }
        if (square) g_arrowRest = {true, rotate(conjugate(hb.rot), sqRest - hb.pos)};  // (arrow_glow_base: the same line)
        return true;
    }
    // the sword and the shield: one piece with the hand holding them, placed from it as drawn this pass, their root
    // where it was in that hand at the step (g_locks). Drawn before his body in a pass, the hand is the last pass's
    // carried on by its own last move: as it was, while Link moved the sword trailed the hand by a pass, by a different
    // amount as the order changed, and flickered about it (reported in the headset)
    auto handNow = [&](int set, Quat& rot, Vec3& pos) {
        const DrawnHand& hd = g_drawnHand[set];
        if (!finite(hd.pos)) return 0;
        rot = hd.rot;
        pos = hd.pos;
        if (hd.serial == pass) return 1;
        if (hd.serial + 1 != pass) return 0;
        const DrawnHand& before = g_drawnHandPrev[set];
        if (before.serial + 1 == hd.serial && finite(before.pos) && length(hd.pos - before.pos) < 30.0f)
            pos = hd.pos + (hd.pos - before.pos);
        return 2;
    };
    auto lockTarget = [&](const HandLock& l, Quat& rot, Vec3& to) {
        Quat hr;
        Vec3 hp;
        const int how = handNow(l.set, hr, hp);
        if (!how) return 0;
        if (l.both) {  // (the leaf's glide: from both hands' midpoint, turned with the left hand)
            Quat hr1;
            Vec3 hp1;
            const int how1 = handNow(1, hr1, hp1);
            if (!how1) return 0;
            rot = normalize(hr * l.rot);
            to = (hp + hp1) * 0.5f + rotate(hr, l.pos);
            return std::max(how, how1);
        }
        rot = normalize(hr * l.rot);
        to = hp + rotate(hr, l.pos);
        // the shield: by the same rule as at the step (its controller, levelled), at the hand as drawn; from the hand's
        // turn instead, it rolled with the wrist between steps and was levelled again at each, shaking
        if (&l == &g_locks[kLockShield]) {
            Joint at;
            at.rot = hr;
            at.pos = hp;
            Quat r;
            Vec3 p;
            if (shield_by_controller(at, c, dominant_side(c), r, p)) rot = r, to = p;
        }
        return how;
    };
    for (const HandLock& l : g_locks) {
        if (!l.valid || l.model != model) continue;
        const Joint root = be_joint(w);
        Quat rot;
        Vec3 to;
        const int how = finite(root.pos) ? lockTarget(l, rot, to) : 0;
        if (!how) {
            ++g_lockPlaced.none;
            break;
        }
        ++(how == 1 ? g_lockPlaced.fresh : g_lockPlaced.carried);
        HandMove m;
        m.valid = true;
        m.from = root.pos;
        m.to = to;
        m.rot = normalize(rot * conjugate(root.rot));
        for (uint32_t j = 0; j < n; ++j) put_be_joint(w + 12 * j, moved_with(be_joint(w + 12 * j), m));
        return true;
    }
    // the Master Sword's glow: its root on the blade's root as the blade is placed this pass (its base is the blade's
    // root at the step: link_draw_begin). Moved from where the drawn glow is this pass, which between steps is the
    // blend of two steps' places, not the step's: from the step's place it landed off the blade by Link's move since,
    // flickering while he ran (reported in the headset: "sync sword glow to the sword")
    if (model == ld32(link + kSwordGlowModel) && g_locks[kLockBlade].valid) {
        Quat rot;
        Vec3 to;
        const Joint root = be_joint(w);
        if (finite(root.pos) && lockTarget(g_locks[kLockBlade], rot, to)) {
            HandMove m;
            m.valid = true;
            m.from = root.pos;
            m.to = to;
            m.rot = normalize(rot * conjugate(root.rot));
            for (uint32_t j = 0; j < n; ++j) put_be_joint(w + 12 * j, moved_with(be_joint(w + 12 * j), m));
            return true;
        }
    }
    // the Mirror Shield's glow: on the shield as it is placed this pass (its base is the shield's: shield_light_base)
    if (model == ld32(link + kShieldLightModel) && g_locks[kLockShield].valid) {
        Quat rot;
        Vec3 to;
        const Joint root = be_joint(w);
        if (finite(root.pos) && lockTarget(g_locks[kLockShield], rot, to)) {
            HandMove m;
            m.valid = true;
            m.from = root.pos;
            m.to = to;
            m.rot = normalize(rot * conjugate(root.rot));
            for (uint32_t j = 0; j < n; ++j) put_be_joint(w + 12 * j, moved_with(be_joint(w + 12 * j), m));
            return true;
        }
    }
    // what is on no hand turns with his body (g_bodyTurn: the stick's turn since the step)
    const bool bodyTurning = g_bodyTurn.valid && g_bodyTurn.serial == pass;
    auto turned = [&](Joint jt) {
        jt.pos = g_bodyTurn.pivot + rotate(g_bodyTurn.rot, jt.pos - g_bodyTurn.pivot);
        jt.rot = normalize(g_bodyTurn.rot * jt.rot);
        return jt;
    };
    if (hands) {
        for (uint32_t j = 0; j < n; ++j) {
            Joint jt = be_joint(w + 12 * j);
            if (const HandMove* h = finite(jt.pos) ? nearest(jt.pos) : nullptr) {
                put_be_joint(w + 12 * j, moved_with(jt, *h));
                changed = true;
            } else if (bodyTurning && finite(jt.pos)) {
                put_be_joint(w + 12 * j, turned(jt));
                changed = true;
            }
        }
        return changed;
    }
    const Joint root = be_joint(w);
    const HandMove* h = finite(root.pos) ? nearest(root.pos) : nullptr;
    if (!h && bodyTurning && finite(root.pos)) {  // (on his back, say: the sheathed sword, the shield)
        for (uint32_t j = 0; j < n; ++j) put_be_joint(w + 12 * j, turned(be_joint(w + 12 * j)));
        return true;
    }
    if (!h) return false;
    for (uint32_t j = 0; j < n; ++j) put_be_joint(w + 12 * j, moved_with(be_joint(w + 12 * j), *h));
    // the bow's arrow rest as drawn this pass (kBowRest through its root's whole matrix: a mirrored hold stays mirrored),
    // kept in the bow hand's frame for the arrow (drawn before or after the bow in a pass)
    if (model == ld32(link + kEquipModel) && bow_in_hand(ld16(link + 0x69B0))) {
        float m[12];
        for (int i = 0; i < 12; ++i) m[i] = be_float(w[i]);
        const Vec3 rest{m[0] * kBowRest[0] + m[1] * kBowRest[1] + m[2] * kBowRest[2] + m[3],
                        m[4] * kBowRest[0] + m[5] * kBowRest[1] + m[6] * kBowRest[2] + m[7],
                        m[8] * kBowRest[0] + m[9] * kBowRest[1] + m[10] * kBowRest[2] + m[11]};
        const DrawnHand& hb = g_drawnHand[g_jointSet[1]];
        if (finite(rest) && finite(hb.pos) && (hb.serial == pass || hb.serial + 1 == pass)) {
            const Vec3 inHand = rotate(conjugate(hb.rot), rest - hb.pos);
            const Vec3 axis = normalize(Vec3{m[0], m[4], m[8]});  // (the bow's +X as drawn: its matrix's first column)
            const Vec3 sideAxis = normalize(Vec3{m[2], m[6], m[10]});  // (its +Z: the third column)
            if (length(inHand) < 40.0f && finite(axis) && finite(sideAxis))
                g_bowRest = {true, inHand, rotate(conjugate(hb.rot), axis), rotate(conjugate(hb.rot), sideAxis)};
        }
    }
    // the hookshot's muzzle and barrel as drawn this pass (its model's root, moved with the hand: kHookMuzzleX on its +X)
    if (model == ld32(link + kEquipModel) && game_item(link) == kItemHookshot) {
        const Joint r = be_joint(w);
        if (finite(r.pos) && std::isfinite(r.rot.w) && std::isfinite(r.scale.x))
            hook_laser_drawn(r.pos + rotate(r.rot, Vec3{kHookMuzzleX * r.scale.x, 0, 0}), rotate(r.rot, Vec3{1, 0, 0}));
    }
    // the bow's string at the drawing hand while the arrow is on (g_bowString): the string bends back with the hand
    if (g_bowOnBow && g_bowString.model == model && g_bowString.joint > 0 && uint32_t(g_bowString.joint) < n) {
        const DrawnHand& sh = g_drawnHand[g_jointSet[0]];  // (the arrow's hand: the left, vr_bow.h)
        if ((sh.serial == pass || sh.serial + 1 == pass) && finite(sh.pos)) {
            for (const int sjIndex : {g_bowString.joint, g_bowString.joint2}) {  // (the top and bottom halves)
                if (sjIndex <= 0 || uint32_t(sjIndex) >= n) continue;
                Joint sj = be_joint(w + 12 * uint32_t(sjIndex));
                Vec3 r, d, nk;
                sj.pos = bow_arrow_square(pass, r, d, nk) ? nk : sh.pos;  // (square to the bow: drawn to the arrow's nock)
                put_be_joint(w + 12 * uint32_t(sjIndex), sj);
            }
        }
    }
    return true;
}
// Link's body hidden in first person (vr.hideBody, docs/VR_FIRST_PERSON_CAMERA.md "Hiding the body"): only his arms,
// his hands and what they hold are drawn. Each pass, after the arms were posed and the hands' moves taken from them
// (frame_correct_pose: his hands model and what he holds are placed from those), the body's drawn joint matrices except
// the arms' (5 to 12: the clavicles, upper arms, forearms and the body's own hands, an empty hand being a mesh of his
// body) map everything onto his neck's base, the point the head is already collapsed onto: his torso, legs, head and
// clothes draw nothing, and the skin shared between his shoulders and chest shrinks towards the neck rather than
// stretching across. The shield and sword while they are on his back go too. Only these drawn matrices change, never
// his animation's (his next pass draws him from those again): third person, events and the setting switched off draw
// him as before at once. Switching shapes off instead did not hide him: his draw enters his model with the visibility it
// sets itself
constexpr uint32_t kFirstArmJoint = 5, kLastArmJoint = 12;
static bool hides_from_view(uint32_t link, uint32_t model) {
    // (True size: his body is not under your view: not drawn, nor are his arms (hide_arms); only his hands, free at the
    // controllers: link_arms)
    if (!(config().hideBody || config().trueSize) || g_thirdPerson.load() ||
        !(aspect::gameplay_camera() || redead_first_person()) || subject_zoom_view())
        return false;
    if (model == ld32(link + kBodyModel)) return true;
    // (2026-11-20, a tester's video: "when you move analogs in opposite direction and circle ... the sword sheath circles
    // around you ... All sheaths for all swords on links body must be hidden") the Master Sword's sheath is a model of
    // its own and was drawn, swinging through the view as the hidden body turned under it. Always on his back: hidden
    // like the body. (The Hero's Sword's is a part of the body's own model, hidden with it)
    if (model == ld32(link + kSheathModel)) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            LOG("[vr] first person: the Master Sword's sheath hidden with Link's body");
        }
        return true;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (model == ld32(link + kShieldModel)) return !g_held.shieldOnHand;
    if (model == ld32(link + kEquipModel)) return g_held.gameHand < 0;  // (sheathed, stowed: on his back)
    // the sword's hilt and glow only with the sword in his hand: holding another item (the Deku Leaf) the sheathed
    // sword's hilt on his back was drawn, and flickered in and out of view as the leaf's models swapped at each use
    // (reported in the headset: "looks like the sword is popping into the view")
    if (model == ld32(link + kHiltModel)) return !(g_held.sword && g_held.gameHand >= 0 && g_held.hiltOnHand);
    if (model == ld32(link + kSwordGlowModel)) return !(g_held.sword && g_held.gameHand >= 0);
    return false;
}
// Link's arms hidden in first person (vr.hideArms, docs/VR_FIRST_PERSON_CAMERA.md "Hiding the arms"): each arm's
// clavicle, upper arm and forearm drawn onto its hand's place, so the arm draws nothing and the hand (and what it
// holds, placed from it before this) stays where it is. Only the drawn matrices, as for the body
static bool hide_arms(uint32_t link, uint32_t model, uint32_t n, uint32_t* w) {
    // (True size: hidden too, whatever vr.hideArms says: only the hands are drawn, free at the controllers. Drawing the
    // arms from your shoulders was tried the same day and taken back after the headset: "the body and arms need to be
    // hidden and need to not be connected to the hands, the hands must be able to move freely")
    if (!(config().hideArms || config().trueSize) || g_thirdPerson.load() ||
        !(aspect::gameplay_camera() || redead_first_person()) || subject_zoom_view())
        return false;
    if (model != ld32(link + kBodyModel)) return false;
    // with his body hidden too (hides_from_view), the arms go onto the neck's base with it: onto the hands, the skin
    // the game weights between a shoulder and his chest stretched from each hand to the neck, a thin green thread from
    // the hands (reported in the headset). His hands are shapes of their own, held by the hand joints alone, so
    // nothing stretches from them
    const bool withBody = hides_from_view(link, model) && n > uint32_t(kNeckJoint);
    bool done = false;
    for (int side = 0; side < 2; ++side) {
        const int set = g_jointSet[side];
        const uint32_t hand = uint32_t(kArmJoints[set][2]);
        if (hand >= n) continue;
        const uint32_t* at = w + 12 * (withBody ? uint32_t(kNeckJoint) : hand);
        const uint32_t x = at[3], y = at[7], z = at[11];
        for (int j : {kClavicleJoints[set], kArmJoints[set][0], kArmJoints[set][1]}) {
            if (j < 0 || uint32_t(j) >= n) continue;
            uint32_t* m = w + 12 * uint32_t(j);
            for (int i = 0; i < 12; ++i) m[i] = 0;
            m[3] = x, m[7] = y, m[11] = z;
        }
        done = true;
    }
    static uint32_t logged = 0;
    if (done && logged != link) {
        logged = link;
        LOG("[vr] first person: Link's arms hidden (vr.hideArms; onto %s); his hands drawn",
            withBody ? "his neck with his hidden body" : "his hands");
    }
    return done;
}
// Link's hand joints as drawn (model units, the game's world, big-endian 3x4 rows) into the tracking space: from this
// pass's head in the game (the camera) to its head in the tracking space, the game's turn undone, its units to metres
void drawn_hands_out(uint32_t n, const uint32_t* w) {
    const float ws = std::max(1.0f, world_scale());
    const Quat back = conjugate(game_rotation(g_map));
    for (int side = 0; side < 2; ++side) {
        const uint32_t hand = uint32_t(kArmJoints[g_jointSet[side]][2]);
        if (hand >= n) continue;
        float f[12];
        for (int i = 0; i < 12; ++i) f[i] = be_float(w[12 * hand + i]);
        const Vec3 ax[3] = {{f[0], f[4], f[8]}, {f[1], f[5], f[9]}, {f[2], f[6], f[10]}};
        const Vec3 t{f[3], f[7], f[11]};
        if (!finite(t) || !finite(ax[0]) || !finite(ax[1]) || !finite(ax[2])) continue;
        float m[16] = {};
        for (int c = 0; c < 3; ++c) {
            const Vec3 a = rotate(back, ax[c]) * (1.0f / ws);
            m[c * 4 + 0] = a.x, m[c * 4 + 1] = a.y, m[c * 4 + 2] = a.z;
        }
        const Vec3 p = g_passXrHead.position + rotate(back, t - g_passHead.position) * (1.0f / ws);
        m[12] = p.x, m[13] = p.y, m[14] = p.z, m[15] = 1.0f;
        handheld::set_drawn_hand(side ? 1 : -1, m, g_jointSet[side] ? 1 : -1);  // (his arm: the shape drawn there)
        static bool logged[2] = {};
        if (!logged[side]) {
            logged[side] = true;
            const float det = dot(ax[0], cross(ax[1], ax[2]));
            LOG("[vr] handheld GamePad: Link's %s hand as drawn taken for its touching hand's shape (joint %u, its matrix's "
                "determinant %.3f: %s)", side ? "right" : "left", hand, double(det), det < 0 ? "mirrored" : "as modelled");
        }
    }
}
bool frame_correct(uint32_t model, uint32_t n, uint32_t* w, float t) {
    bool changed = frame_correct_pose(model, n, w, t);
    if (!model || !w || !n || !running() || !play_view()) return changed;
    const uint32_t link = g_link.link;
    if (!link || !g_link.valid) return changed;
    // (the spin attack's view turn: his shoulders as drawn, before hide_arms and the body's hiding fold them away)
    if (model == ld32(link + kBodyModel) && n > uint32_t(kClavicleJoints[1])) {
        const Vec3 across = be_joint(w + 12 * kClavicleJoints[1]).pos - be_joint(w + 12 * kClavicleJoints[0]).pos;
        g_drawnShoulders.store(finite(across) && across.x * across.x + across.z * across.z > 1.0f
                                   ? std::atan2(across.x, across.z) : NAN, std::memory_order_relaxed);
        // (diagnostics, the spin's view turn: what the drawn body gives, every 2 s)
        static auto last = std::chrono::steady_clock::time_point{};
        if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(2)) {
            last = now;
            const Joint j0 = be_joint(w), j1 = be_joint(w + 12);
            LOG("[vr] spin diag: drawn body %u joints, shoulders %.1f apart (%.1f %.1f %.1f), yaw %.0f; joint 0 at %.1f %.1f "
                "%.1f yaw %.0f, joint 1 yaw %.0f", n, double(length(across)), double(across.x), double(across.y),
                double(across.z), double(std::atan2(across.x, across.z) * 180.0f / kPi), double(j0.pos.x),
                double(j0.pos.y), double(j0.pos.z), double(yaw_of(j0.rot) * 180.0f / kPi), double(yaw_of(j1.rot) * 180.0f / kPi));
        }
    } else if (model == ld32(link + kBodyModel)) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            LOG("[vr] spin diag: drawn body has only %u joints (shoulders are %d and %d)", n, kClavicleJoints[0],
                kClavicleJoints[1]);
        }
    }
    changed |= hide_arms(link, model, n, w);  // (before the body: it reads the hands' places, the body keeps the arms)
    // (the handheld GamePad out) his hand joints as drawn, into the tracking space: the touching hand's depth shape
    // there exactly (the headset, 2026-11-22: "the hands add a weird second hand layer when they pass through the
    // tablet": the shape had been put at the controller, off his drawn hand, and the hole showed the world as a hand)
    if (g_hhWantsHands.load(std::memory_order_relaxed) && model == ld32(link + kBodyModel) && g_passHeadValid)
        drawn_hands_out(n, w);
    if (!hides_from_view(link, model)) return changed;
    // the body: all but the arms onto the neck's base (its drawn place: hide_head collapsed it onto itself); what is on his
    // back: everything onto its root's place
    const bool body = model == ld32(link + kBodyModel);
    if (body && n <= uint32_t(kNeckJoint)) return changed;
    const uint32_t* at = w + 12 * (body ? uint32_t(kNeckJoint) : 0u);
    const uint32_t x = at[3], y = at[7], z = at[11];
    for (uint32_t j = 0; j < n; ++j) {
        if (body && j >= kFirstArmJoint && j <= kLastArmJoint) continue;
        uint32_t* m = w + 12 * j;
        for (int i = 0; i < 12; ++i) m[i] = 0;
        m[3] = x, m[7] = y, m[11] = z;
    }
    static uint32_t logged = 0;
    if (logged != link) {
        logged = link;
        LOG("[vr] first person: Link's body hidden (vr.hideBody); his arms, hands and what he holds drawn");
    }
    return true;
}
// end of input::read() (mods/camera.cpp): the controllers as the GamePad, then the buttons a text prompt (the new save's
// name, overlay/text_entry.h) left held kept from the game until released: the A that pressed OK would otherwise reach
// the game as a new press the moment the prompt closed (the overlay's own release gate covers the desktop's controllers,
// not these)
void filter_pad(input::PadState& s) {
    filter_pad_controllers(s);
    // (upstream v0.6 Automatic prompts follow the device in use: the VR controllers are a controller; without this a
    // key or mouse button used last kept keyboard pictures on screen while playing with the VR controllers)
    if (running()) input_map::note_controller_in_use();
    // the handheld GamePad's touch (update_handheld): the game's own touch screen, as the GamePad window's mouse is;
    // only while the finger is on it (otherwise the desktop's touch, or none, is left as it was)
    static int arrowReads = 0;
    if (g_hhTouching && running() && !(g_hhArrowPress && arrowReads >= kArrowReads)) {
        s.touch = true;
        s.tx = std::clamp(g_hhU, 0.0f, 1.0f);
        s.ty = std::clamp(g_hhV, 0.0f, 1.0f);
        if (g_hhArrowPress) ++arrowReads;  // (a paging arrow's press: released to the game after kArrowReads reads)
    }
    if (!g_hhTouching || !g_hhArrowPress) arrowReads = 0;
    static uint32_t held = 0;
    if (!running()) {  // (the desktop: the overlay's own gate, as before)
        held = 0;
        return;
    }
    if (text_entry::active()) held = s.buttons;  // (the game gets nothing meanwhile: overlay::blocks_input)
    else held &= s.buttons;                      // released ones go
    s.buttons &= ~held;
}
bool menu_open() { return running() && g_menuOpen.load(); }

// B leaves command mode (asked for, 2026-11-11: "when in command mode or using the windwaker in any mode lets allow B
// to exit any windwaker mode"). Conducting already ends on B (daPy_lk_c::checkTactCancelTrigger in procTactWait); a
// song being played ends by itself. Controlling Medli, Makar or a stone head (the Command Melody), the game hands
// Link back on its own return button only (daNpc_Md_c::returnLinkCheck and the others: the game pad's pressed bit 0x20,
// 02007840, the GameCube's R or START; on the ground only, which the game checks). Here, at the start of each logic
// step, after the pad's read and before any actor runs: a partner the player (the play's player 0 not Link) and B just
// pressed (the game pad's bit 2, 020078BC), the return bit is pressed with it. B keeps its own use (Medli's harp light
// let go, Makar's flight), and in the air nothing returns, as before
bool frame_display_time(int64_t& displayNs, int64_t& periodNs) {
    if (!running()) return false;
    displayNs = int64_t(display_time());
    periodNs = int64_t(session().predicted_period());
    return displayNs > 0 && periodNs > 0;
}

bool hammer_tracked(uint32_t link) {
    if (!running() || !link || g_thirdPerson.load()) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_link.valid && link == g_link.link && g_held.hammer;
}

// (diagnostics, 2026-12-01) the actors' culling test (fopAcM_cullingCheck 025D6CE8) hands its decision to a member-function
// pointer kept with the shadow view (sv = *(*(GD(0x101F95D0) + 0x1024)); its object sv+0x610, the pointer at sv+0x7DC:
// this offset s16, vtable index s16 at +0x7DE, a function at +0x7E0 when the index is negative, else the vtable's offset
// s16 at +0x7E2). Which function that is (it counts an actor in a shadow cascade as drawn) is logged once, and again when
// it changes, to find where the cascades enter culling (docs/VR_PERFORMANCE.md, "Disable shadow map"): a few loads a step
static void log_culling_callback() {
    auto guest = [](uint32_t a) { return a >= 0x10000000u && a < 0x50000000u - 0x1000u; };
    const uint32_t root = ld32(GD(0x101F95D0));
    const uint32_t pp = guest(root) ? ld32(root + 0x1024) : 0;
    const uint32_t sv = guest(pp) ? ld32(pp) : 0;
    if (!guest(sv)) return;
    const int16_t adj = int16_t(ld16(sv + 0x7DC)), index = int16_t(ld16(sv + 0x7DE)), voff = int16_t(ld16(sv + 0x7E2));
    const uint32_t word = ld32(sv + 0x7E0);
    const uint32_t obj = sv + 0x610 + uint32_t(int32_t(adj));
    const uint32_t vt = guest(obj) ? ld32(obj + uint32_t(int32_t(voff))) : 0;
    const uint32_t virt = guest(vt) && index >= 0 ? ld32(vt + uint32_t(index) * 8 + 4) : 0;
    static uint32_t lastWord = 1, lastVirt = 1, lastSv = 1;
    static int16_t lastIndex = 0;
    if (word == lastWord && virt == lastVirt && sv == lastSv && index == lastIndex) return;
    lastWord = word, lastVirt = virt, lastSv = sv, lastIndex = index;
    LOG("[vr] culling callback: view %08X, object %08X (this %+d), index %d, word %08X, vtable offset %d: %s %08X "
        "(the cascades' count %u)", sv, obj, int(adj), int(index), word, int(voff), index < 0 ? "function" : "virtual",
        index < 0 ? word : virt, guest(sv) ? ld32(sv + 0x610 + 0x254) : 0u);
}
void logic_step_starting() {
    blade_push_step_start();  // (the blade's lean drawn last step put back before any actor's logic)
    if (!running()) return;
    log_culling_callback();
    const uint32_t kPlayPlayer0 = GI(0x5B2C);  // mPlayerInfo[0].mpPlayer
    constexpr uint32_t kPadTrigger = 0x18, kTrigB = 0x2, kTrigReturn = 0x20;
    const uint32_t pl = play();
    const uint32_t pad = ld32(GD(0x101F5088));  // the game pad's state (as mods/turbo.cpp)
    if (!pl || !pad) return;
    const uint32_t player = ld32(pl + kPlayPlayer0);
    if (!command_mode()) return;
    const uint32_t trig = ld32(pad + kPadTrigger);
    // (Medli holding her harp up to the light, her mirror flag 101D5F3F: B is her own put-away, 0228E8AC, read in the same
    // step. Returned with it, she was putting it away already and the game did not take her pose up again, 022887DC)
    const bool medliHolds = ld16(player + kActorName) == 0x16F && ld8(GD(0x101D5F3F));
    if (command_b_returns((trig & kTrigB) != 0, (trig & kTrigReturn) != 0, medliHolds)) {
        st32(pad + kPadTrigger, trig | kTrigReturn);
        LOG("[vr] command mode: B pressed: the game's return to Link pressed with it (it returns on the ground)");
    }
}

// The shield blocks only what meets its front panel (asked for, 2026-11-12: "blocks only happen if attacks make contact
// with the face of the shield or front of the shield"). The game asks dCcS::ChkShield (02517DEC, hooked: mods/vr_hooks.cpp)
// for each attack that hits a collider whether the hit is on a shield; for Link's body collider (mCyl) it said yes in a
// guard pose for any attacker within 90 degrees of his front, wherever the shield was. In first person with the tracked
// shield in hand, the answer is the shield's own: the attack's collider (its bounding box, every shape's: the
// dCcD_GObjInf's shape attribute at +0xF8, min and max) reaches the shield's panel (a disc of kShieldRadius round its
// centre, as drawn: g_shieldPanel), on its front (the attack's centre in front of the face, or moving into it: its AT
// vector, +0x7C). 1: on the shield (blocked), 0: not, -1: the game decides (third person, no tracked shield, not Link)
// ---- the blade as a solid object (vr_blade_push.h; the owner's spec, docs/VR_SWORD_COMBAT_PLAN.md "The blade is solid")
namespace {
// cCcS (dCcS at its start), filled by cCcS::Set (0200E240) through the step: target bodies at +0x400 (count +0x2804, at
// most 0x300), push bodies at +0x1000 (count +0x2808, at most 0x100)
constexpr uint32_t kCcSTgList = 0x400, kCcSTgCount = 0x2804, kCcSTgMax = 0x300;
constexpr uint32_t kCcSCoList = 0x1000, kCcSCoCount = 0x2808, kCcSCoMax = 0x100;
// a body (cCcD_Obj / dCcD_GObjInf): its target part's settings (mObjTg.mSPrm +0x18, bit 0 on), its push part's
// (mObjCo.mSPrm +0x2C), its vtable (+0x3C: GetShapeAttr in slot 0x2C), its status (+0x44: cCcD_Stts, its push +0x0 as
// PlusCcMove adds it, its actor +0xC, its weight +0x14), the game's shield mark (mGObjTg.mSPrm +0x94: bit 0 (value
// 1) the shield, bit 3 (value 8) its front range only, as dCcS::ChkShield and mods/vr_hooks.cpp read them; value 2 is
// another flag, set on every body of some enemies: taken for the shield until 2026-12-03) and its shape (+0x118: cM3dGCyl base centre, radius +0xC, height +0x10; cM3dGSph
// centre, radius +0xC; cM3dGCps start, end +0xC, radius +0x1C). GetShapeAttr returns +0xF8, its geometry 0x20 into it
constexpr uint32_t kObjTgSPrm = 0x18, kObjCoSPrm = 0x2C, kObjVtbl = 0x3C, kObjShape = 0x118, kSttsWeight = 0x14;
constexpr uint32_t kObjShieldSPrm = 0x94, kVtblGetShapeAttr = 0x2C;
const uint32_t kCylGetShapeAttr = GC(0x025166E8), kSphGetShapeAttr = GC(0x0251684C), kCpsGetShapeAttr = GC(0x02516504);
// an actor (fopAc_ac_c): its position +0x314, its angle +0x320 (y +0x322), its shape's angle +0x328 (x, y +0x32A, z +0x32C)
constexpr uint32_t kActorAngleY = 0x322, kActorShapeX = 0x328, kActorShapeY = 0x32A, kActorShapeZ = 0x32C;

// per enemy kind (its profile name, actor +0x8) overrides of its physical response: <config>/vr_enemy_physics.ini, one
// line a kind, e.g. "0x00D8 mass=2.5 resistance=1 stiffness=1 damping=0.9 friction=0.4 slide=1 balance=1.5 stagger=2
// recovery=1.2" or "0x01C5 immovable". Only the keys given change: the rest stay the kind's defaults from the game's
// weight (default_props). mass/resistance: how hard it is to move; stiffness: how fast the blade's overlap is pushed out;
// damping: the share of the blade's pressing speed it follows (1 rigid, less the blade sinks in); friction: how much a
// slide across it drags it; slide: times the ground's friction on its slide; balance/stagger/recovery: its stagger
struct KindProps {
    int16_t name;
    blade_push::Props props;
    uint32_t set = 0;  // the keys given (bits in the order of kKindKeys)
};
constexpr const char* kKindKeys[] = {"mass", "resistance", "stiffness", "damping", "friction", "slide", "balance", "stagger", "recovery"};
std::vector<KindProps> g_kindProps;
bool g_kindPropsLoaded = false;
void load_kind_props() {
    g_kindPropsLoaded = true;
    const std::string path = host::config_dir() + "/vr_enemy_physics.ini";
    FILE* f = fopen(path.c_str(), "r");
    if (!f) {
        LOG("[vr push] enemy kinds' physics: %s not found, every kind from the game's weight", path.c_str());
        return;
    }
    char line[512];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == ';') continue;
        char* p = line;
        const long name = strtol(p, &p, 0);
        if (p == line) continue;
        KindProps k{int16_t(name), {}, 0};
        bool any = false;
        char key[32];
        float v = 0;
        int used = 0;
        while (*p) {
            while (*p == ' ' || *p == '\t') ++p;
            if (!strncmp(p, "immovable", 9)) { k.props.immovable = true; any = true; p += 9; continue; }
            if (sscanf(p, "%31[a-z]=%f%n", key, &v, &used) != 2) break;
            p += used;
            const std::string kk = key;
            float* field[] = {&k.props.mass, &k.props.resistance, &k.props.stiffness, &k.props.damping, &k.props.friction,
                              &k.props.slide, &k.props.balance, &k.props.stagger, &k.props.recovery};
            const float lo[] = {0.1f, 0.1f, 0.1f, 0.0f, 0.0f, 0.0f, 0.1f, 0.1f, 0.1f};
            const float hi[] = {100.0f, 20.0f, 5.0f, 1.0f, 2.0f, 5.0f, 20.0f, 50.0f, 10.0f};
            for (size_t i = 0; i < std::size(kKindKeys); ++i)
                if (kk == kKindKeys[i]) *field[i] = std::clamp(v, lo[i], hi[i]), k.set |= 1u << i, any = true;
        }
        if (any) g_kindProps.push_back(k);
    }
    fclose(f);
    LOG("[vr push] enemy kinds' physics: %zu kinds from %s, the rest from the game's weight", g_kindProps.size(), path.c_str());
}
blade_push::Props props_of(int16_t name, unsigned weight) {
    if (!g_kindPropsLoaded) load_kind_props();
    blade_push::Props p = blade_push::default_props(weight);
    for (const KindProps& k : g_kindProps) {
        if (k.name != name) continue;
        if (k.props.immovable) p.immovable = true;
        const float* from[] = {&k.props.mass, &k.props.resistance, &k.props.stiffness, &k.props.damping, &k.props.friction,
                               &k.props.slide, &k.props.balance, &k.props.stagger, &k.props.recovery};
        float* to[] = {&p.mass, &p.resistance, &p.stiffness, &p.damping, &p.friction, &p.slide, &p.balance, &p.stagger, &p.recovery};
        for (size_t i = 0; i < std::size(kKindKeys); ++i)
            if (k.set & (1u << i)) *to[i] = *from[i];
        break;
    }
    return p;
}

// an actor's vertical speed (+0x340, units a step) and gravity (+0x374, units a step a step: fopAcM_calcSpeed 025D67A8)
constexpr uint32_t kActorSpeedY = 0x340, kActorGravity = 0x374;

// an enemy touched (this step) or still settling (its push velocity, its lean, its height): state kept between steps
struct Pushed {
    uint32_t actor = 0, stts = 0;
    int16_t name = 0;
    unsigned weight = 0;
    blade_push::State state;
    Vec3 lastPos;
    uint64_t lastStep = 0, touchedStep = 0;
    bool logged = false;
    // this step's
    blade_push::Contact contact;
    int tool = 0;  // (the pusher of its contact: 0 the blade, 1 the left hand, 2 the right)
    float height01 = 0.5f;
    bool shield = false, have = false, inCo = false;
    float top = -1e9f, radius = 20.0f;
    blade_push::Response resp;
    Vec3 bladeVel, omega, bodyVel;
    float ownVy = 0;
    float moveY = 0;
    blade_push::Vertical vertical = blade_push::Vertical::None, lastVertical = blade_push::Vertical::None;
    // the floor under it (the game's line check, each step)
    bool haveFloor = false;
    float overFloor = NAN, floorY = 0;
    bool groundEnemy = true, groundSet = false;  // (on the floor or under gravity when first touched: not a flier)
    bool frozen = false, frozenLogged = false;   // (an enemy frozen by an ice arrow: blade_push_before)
    // what was asked of the game last step and what it did
    Vec3 lastAdded;        // our part of its push field last step (taken back out where the game does not clear it)
    Vec3 asked;            // our move last step (along the floor, and the vertical)
    Vec3 posAtAsk;
    bool checkAsk = false;
    float askSum = 0, gotSum = 0;
    int askSteps = 0;
    // (2026-12-04, the owner: "make sure objects that are meant to be unmoveable can't be pushed ... like large rocks,
    // statues and objects the game puts in your path to stop progress") the game's own say is final: an object it marks
    // immovable (its weight 255, or "immovable" in vr_enemy_physics.ini) is never moved, turned, leaned, lifted or put
    // on the floor; anything else is only turned, leaned or moved up and down once the game itself has moved it by our
    // push (tookEver). One whose own logic never takes the push (a fixed object, a push block, a blocking boulder) is left
    // where it is (refuses): it is never moved directly
    bool immovable = false, tookEver = false, refuses = false;
    // (the height watch)
    float baseY = 0;
    bool baseSet = false, lifted = false;
    uint64_t liftedAt = 0, liftLogAt = 0, debugLogAt = 0;
    int liftLogs = 0, vLogs = 0, debugLogs = 0;
    // (the lean drawn this step: put back at the next step's start)
    bool leanOn = false;
    int16_t leanX = 0, leanZ = 0, wroteX = 0, wroteZ = 0;
};
constexpr int kPushedMax = 24;
Pushed g_pushed[kPushedMax];
// (2026-12-07, the owner: "regular enemies also tip over too ... make sure no enemy can tip over") the kinds whose own
// code set their tilt (shape angle x or z) while our lean was on: our lean was then never put back (blade_push_step_start
// puts it back only where the angle is still ours) and each push step added another, until the enemy lay on its side.
// Such a kind gets no lean from then on (as the flying enemies' list), found at run time for every enemy
bool g_ownTilt[0x10000] = {};
// (no lean onto a body already tilted this far about x or z, whatever tilted it: a lean never adds up past it)
constexpr int16_t kLeanTiltMax = int16_t(30.0f * 32768.0f / 180.0f);
// the debug view's contact
struct PushDebug {
    bool on = false;
    Vec3 point, forceDir, relVel;  // the contact, the applied force's way, the contact point's velocity against the enemy
    float force = 0;
    bool moved = false;
    uint64_t step = 0;
};
PushDebug g_pushDebug;
struct PushStats {
    uint64_t steps = 0, contacts = 0, enemies = 0, immovable = 0, staggers = 0, swept = 0, shield = 0, skipped = 0;
    uint64_t strikes = 0, crossed = 0, refused = 0, held = 0, lifts = 0, landed = 0, sunk = 0, hover = 0, gaveUp = 0;
    uint64_t region[4] = {};
    float deepest = 0, biggest = 0, moved = 0, turned = 0, gameMoved = 0, gameAsked = 0, maxForce = 0, maxImpulse = 0;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
} g_pushStats;
const char* region_name(blade_push::Region r) {
    switch (r) {
    case blade_push::Region::Legs: return "legs";
    case blade_push::Region::Shoulder: return "shoulder";
    case blade_push::Region::Head: return "head";
    default: return "chest";
    }
}
Pushed* pushed_slot(uint32_t actor, uint64_t step, bool make) {
    Pushed* oldest = &g_pushed[0];
    for (Pushed& p : g_pushed) {
        if (p.actor == actor && p.actor) return &p;
        if (p.lastStep < oldest->lastStep) oldest = &p;
    }
    if (!make) return nullptr;
    // (a slot reused: its push taken back out of its old actor's field first, where the game does not clear it)
    if (oldest->actor && oldest->stts && !oldest->inCo && blade_push::hlen(oldest->lastAdded) + std::fabs(oldest->lastAdded.y) > 0 &&
        guest_ok(oldest->stts, 0x18))
        st_vec(oldest->stts, blade_push::push_base(ld_vec(oldest->stts), oldest->lastAdded, false));
    *oldest = {};
    oldest->actor = actor;
    oldest->lastStep = step;
    return oldest;
}
}  // namespace

// step start (logic_step_starting): the lean drawn last step put back, so the enemy's own logic never sees it
void blade_push_step_start() {
    for (Pushed& p : g_pushed) {
        if (!p.leanOn) continue;
        p.leanOn = false;
        if (!guest_ok(p.actor, kActorShapeZ + 2)) continue;
        // (where the actor left our value: put back exactly. Where its own code set the angle meanwhile: our lean taken
        // off what it made of it while that is still nearer the leaned value than the one before our lean (it smoothed
        // or added to our value), left as it is when the actor put it back itself; and that kind leans no more, g_ownTilt)
        const int16_t nowX = int16_t(ld16(p.actor + kActorShapeX)), nowZ = int16_t(ld16(p.actor + kActorShapeZ));
        bool own = false;
        auto put_back = [&](uint32_t off, int16_t now, int16_t wrote, int16_t lean) {
            if (now == wrote) { st16(p.actor + off, uint16_t(int16_t(wrote - lean))); return; }
            if (!lean) return;
            own = true;
            const int16_t before = int16_t(wrote - lean);
            if (std::abs(int(int16_t(now - wrote))) < std::abs(int(int16_t(now - before))))
                st16(p.actor + off, uint16_t(int16_t(now - lean)));
        };
        put_back(kActorShapeX, nowX, p.wroteX, p.leanX);
        put_back(kActorShapeZ, nowZ, p.wroteZ, p.leanZ);
        if (own && !g_ownTilt[uint16_t(p.name)]) {
            g_ownTilt[uint16_t(p.name)] = true;
            LOG("[vr push] kind %04X (actor %08X) sets its own tilt: no lean from the push from now on (x %d -> %d, z %d -> %d "
                "in its step; our lean %d, %d)", unsigned(uint16_t(p.name)), p.actor, int(p.wroteX), int(nowX), int(p.wroteZ),
                int(nowZ), int(p.leanX), int(p.leanZ));
        }
    }
}

bool line_hit(Cpu* cpu, uint32_t link, Vec3 from, Vec3 to, Vec3& at);  // (below: the game's line check)
uint32_t line_push_pull(Cpu* cpu, uint32_t link, Vec3 from, Vec3 to, int16_t angle, uint32_t label, float maxDist, Vec3& at,
                        bool& hit);

// objects the game lets be pushed (push blocks): pushed by the blade as Link pushes them, through the game's own push
// callback of the polygon the blade presses into (line_push_pull), so the game decides everything: which objects take a
// push, along which of their axes, whether the way ahead is clear, its allowed directions, the heavy ones only with the
// Power Bracelets on, and how long a push takes before it slides. Each step the blade's tip is pressed 3 cm or more into
// a face and points into it along the floor (a blade laid on top, or barely touching, does not push), the push's way the
// blade's own along the floor; a swing past a block is too short for the game to move it
namespace {
struct BlockPush {
    uint32_t actor = 0;
    uint64_t firstStep = 0, lastStep = 0;
    Vec3 startPos;
    int steps = 0;
    bool logged = false, movedLogged = false;
};
BlockPush g_blockPush[3];  // (per pusher: the blade, the left hand, the right)
}  // namespace
// the hand a pusher is in (0 left, 1 right): the blade's the sword's hand
int pusher_side(int tool, const Config& c) { return tool == 0 ? dominant_side(c) : tool - 1; }
void blade_push_blocks(Cpu* cpu, uint32_t link, const PushBlade& b, int tool) {
    const uint64_t step = interp::logic_steps();
    const Vec3 along = b.now.tip - b.now.root;
    const float len = length(along), hl = blade_push::hlen(along);
    if (!(len > 1.0f) || hl < 0.5f * len) return;  // (pointing into a face along the floor, not down onto it)
    const float press = 0.03f * world_scale();
    // (the label as Link's push builds it, 0243CEE0: push (1), the heavy bit (8) with the Power Bracelets (0x28) in the
    // bracelet's equipment slot: the save's selected equipment, +0x30)
    uint32_t label = 1;
    const uint32_t save = ld32(kSavePtr);
    if (guest_ok(save, 0x34) && ld8(save + 0x30) == 0x28) label |= 8;
    const int16_t angle = int16_t(std::lround(std::atan2(along.x, along.z) * 32768.0f / kPi));
    Vec3 at;
    bool hit = false;
    // (from the root, so the face found is the one the blade entered: its point 3 cm or more short of the tip)
    const uint32_t actor = line_push_pull(cpu, link, b.now.root, b.now.tip, angle, label, len - press, at, hit);
    if (!actor || !guest_ok(actor, kPos + 12)) return;
    BlockPush& bp = g_blockPush[std::clamp(tool, 0, 2)];
    if (bp.actor != actor || bp.lastStep + 1 < step) {
        bp = {};
        bp.actor = actor, bp.firstStep = step, bp.startPos = ld_vec(actor + kPos);
    }
    bp.lastStep = step;
    ++bp.steps;
    if (!bp.logged) {
        bp.logged = true;
        LOG("[vr push block] %s presses actor %08X (kind %04X), a pushable object, at %.0f %.0f %.0f: pushed the "
            "way %.0f degrees%s (the game decides its axis, its way ahead and how long until it slides)",
            tool == 0 ? "the blade" : tool == 1 ? "the left hand" : "the right hand", actor,
            unsigned(ld16(actor + kActorName)), double(at.x), double(at.y), double(at.z), double(angle) * 180.0 / 32768.0,
            (label & 8) ? ", with the Power Bracelets" : "");
    }
    if (!bp.movedLogged && length(ld_vec(actor + kPos) - bp.startPos) > 1.0f) {
        bp.movedLogged = true;
        LOG("[vr push block] actor %08X (kind %04X) moved by the game after %d steps (%.1f s) of the blade's push",
            actor, unsigned(ld16(actor + kActorName)), bp.steps, double(step - bp.firstStep) / 30.0);
    }
    // (the haptic of a push)
    const Config hc = config();
    if (hc.swordPushHaptic > 0) session().haptic(pusher_side(tool, hc), std::clamp(hc.swordPushHaptic * 0.5f, 0.0f, 1.0f), 0.045f);
}

// (2026-12-04, the owner: "NPC that are friendly can be pushed, can we make sure only enemies and objects that can be
// pushed get pushed, NPCs that are friendly or we can talk to or are extras should be left alone by the push"; a log: Medli,
// kind 016F, the game's weight 254, pushed up to 9.3 units a step and 1,729 units in 10 s, over ledges and into walls)
// What the blade and the hands push: by the game's attention flags (fopAc_ac_c +0x39C, as the project's own actors set
// them, mod_actor.cpp: 0x4 an enemy's lock-on, 0x2 | 0x8 a character's talk, 0x10 a carry): an enemy (0x4), a thing Link
// can carry (0x10: pots, bomb flowers) or one of the game's throwables by kind (pots 0x1C5, rocks 0x1C6 and 0x1C7, barrels
// 0x1C8); never anything Link can talk to (0x2 or 0x8, a carry too: Medli in the Earth Temple). Characters with none of
// these (the extras) are not on the list, so left alone too. Push blocks take the game's own push (blade_push_blocks)
constexpr uint32_t kActorAttention = 0x39C;  // fopAc_ac_c attention flags
constexpr uint32_t kAttnFlagEnemy = 0x4, kAttnFlagTalk = 0x2 | 0x8, kAttnFlagCarry = 0x10;
// (2026-12-05) the companions Link carries, by the game's own object name table (dStage_searchName 025C109C: entries
// {name[8], process u16, subtype u8}): Medli "Md1", Makar "Cb1". Read once, at the first push step (blade_push_before)
int16_t g_companionKinds[2] = {-1, -1};
bool g_companionsRead = false;
int16_t g_phantomGanonKind = -1;  // (read_companion_kinds: by his name in the game's table)
void read_companion_kinds(Cpu* cpu) {
    if (g_companionsRead || !cpu) return;
    g_companionsRead = true;
    static const uint32_t scratch = mem::host_alloc(16, 16);
    if (!scratch) return;
    // (2026-12-08) and Phantom Ganon, Fganon (d_a_fganon): a ghost the blade goes through, as a Poe (ghost_kind)
    const char* names[3] = {"Md1", "Cb1", "Fganon"};
    int16_t kinds[3] = {-1, -1, -1};
    const Cpu saved = *cpu;
    for (int i = 0; i < 3; ++i) {
        std::memset(mem::ptr(scratch), 0, 16);
        std::memcpy(mem::ptr(scratch), names[i], std::strlen(names[i]));
        const uint32_t entry = guest_call(cpu, GC(0x025C109C), {scratch});
        if (entry && guest_ok(entry, 12)) kinds[i] = int16_t(ld16(entry + 8));
    }
    *cpu = saved;
    g_companionKinds[0] = kinds[0], g_companionKinds[1] = kinds[1];
    g_phantomGanonKind = kinds[2];
    LOG("[vr push] companions never pushed: Medli (Md1) kind %04X, Makar (Cb1) kind %04X (the game's object name table; "
        "Medli 016F also by her kind)", unsigned(uint16_t(g_companionKinds[0])), unsigned(uint16_t(g_companionKinds[1])));
    if (g_phantomGanonKind >= 0)
        LOG("[vr push] ghosts never pushed: Poe 00D4, Wizzrobe 00D0, Phantom Ganon (Fganon) kind %04X",
            unsigned(uint16_t(g_phantomGanonKind)));
    else
        LOG("[vr push] ghosts never pushed: Poe 00D4, Wizzrobe 00D0; Phantom Ganon (Fganon) not found in the object name table");
}
// the kinds seen as enemies (their attention's enemy flag), to know one frozen by an ice arrow (frozen_enemy)
int16_t g_enemyKindsSeen[64] = {};
int g_enemyKindsN = 0;
void note_enemy_kind(int16_t kind) {
    for (int i = 0; i < g_enemyKindsN; ++i)
        if (g_enemyKindsSeen[i] == kind) return;
    if (g_enemyKindsN < 64) g_enemyKindsSeen[g_enemyKindsN++] = kind;
}
// (2026-12-06, a player's video and log: a Moblin frozen by an ice arrow, the game's "Pick Up" on it, was lifted by the
// push (9.4 units a step), given back mid-air, and its frozen self moved it down 10 units a step with no floor stop; it
// tipped over and lay half under the floor) frozen: the game lets Link carry it (the carry flag, which let the push in) and
// it is an enemy (its enemy flag, or its kind seen with it)
bool frozen_enemy(uint32_t actor) {
    const uint32_t attn = ld32(actor + kActorAttention);
    if (!(attn & kAttnFlagCarry)) return false;
    if (attn & kAttnFlagEnemy) return true;
    const int16_t kind = int16_t(ld16(actor + kActorName));
    for (int i = 0; i < g_enemyKindsN; ++i)
        if (g_enemyKindsSeen[i] == kind) return true;
    return false;
}
bool push_allowed(uint32_t actor) {
    const uint32_t attn = ld32(actor + kActorAttention);
    const int16_t kind = int16_t(ld16(actor + kActorName));
    if (attn & kAttnFlagEnemy) note_enemy_kind(kind);
    const bool throwable = kind == 0x1C5 || kind == 0x1C6 || kind == 0x1C7 || kind == 0x1C8;
    // (2026-12-05, the owner with a log: "our do not push NPC logic isnt working, Medli still gets pushed": Medli, kind
    // 016F, was left alone at first (attention flags 0), then pushed and lifted once Link could carry her in the Earth
    // Temple: her carry flag let her in as a thing he can carry, and she has no talk flag then) a companion Link carries
    // is a character, never pushed, whatever her flags
    // Medli and Makar: by the game's name table (read_companion_kinds), Medli also by the kind seen in the log
    const bool companion = kind == 0x16F || (kind >= 0 && (kind == g_companionKinds[0] || kind == g_companionKinds[1]));
    // (2026-12-05, the owner with a log: "ghost enemies like the poes can be pushed too, they are ghosts so we should put
    // them on the ignore list": 104 push lines on kind 00D4 in the Earth Temple) a Poe (profile 0xD4, daPw_c; aspect.cpp
    // kPoe) is a ghost: the blade goes through it, never pushed
    // The Wizzrobe too (asked for the same day, "like the ghost Poes": it floats and warps), profile 0xD0
    // (story_enemies_more.h's Wizzrobe row; its fireballs are the same class, left alone with it)
    const bool wizzrobe = kind == 0xD0;
    // (2026-12-08, the owner: "we need to add one more ghost enemy in there, Phantom Ganon") Fganon (d_a_fganon), kind
    // 00F1 (the game's object name table in cking.rpx, 101EE274; the same table gives Medli 016F), also by his name there
    // (read_companion_kinds); his energy balls are another actor (Fgmahou), still pushed as before
    const bool phantomGanon = kind == 0xF1 || (g_phantomGanonKind >= 0 && kind == g_phantomGanonKind);
    const bool ghost = kind == 0xD4 || wizzrobe || phantomGanon;
    const bool ok = !companion && !ghost && !(attn & kAttnFlagTalk) && ((attn & (kAttnFlagEnemy | kAttnFlagCarry)) || throwable);
    if (!ok) {  // (each kind once: what it was left alone as)
        static int16_t logged[64] = {};
        static int n = 0;
        bool seen = false;
        for (int i = 0; i < n; ++i) seen = seen || logged[i] == kind;
        if (!seen && n < 64) {
            logged[n++] = kind;
            LOG("[vr push] actor %08X (kind %04X) left alone by the push: %s (attention flags %08X)", actor,
                unsigned(uint16_t(kind)), phantomGanon ? "Phantom Ganon: a ghost, the blade goes through him, as a Poe"
                                          : wizzrobe ? "a Wizzrobe (or its fireball): the blade goes through it, as a Poe"
                                          : ghost ? "a ghost (a Poe): the blade goes through it"
                                          : companion ? "a companion (Medli or Makar), a character even when he can carry them"
                                          : (attn & kAttnFlagTalk) ? "a character Link can talk to"
                                          : "not an enemy, a thing he can carry or a throwable (an extra, a scenery actor)",
                attn);
        }
    }
    return ok;
}

void blade_push_before(Cpu* cpu, uint32_t ccs) {
    for (Pushed& p : g_pushed) p.have = false, p.top = -1e9f, p.inCo = false;
    if (!running() || !ccs) return;
    read_companion_kinds(cpu);
    const uint64_t step = interp::logic_steps();
    // (the push field: the game zeroes it this step, in cCcS::ClrCoHitInf 0200D3B8 at the start of its collision pass,
    // only for the bodies in its push list; for the rest our last step's is taken back out now, after the actor's execute
    // has moved by it once: it was added up step after step, and the actor moved by the whole total every step)
    {
        const int coCount = int(std::min<uint32_t>(ld32(ccs + kCcSCoCount), kCcSCoMax));
        for (int i = 0; i < coCount; ++i) {
            const uint32_t obj = ld32(ccs + kCcSCoList + uint32_t(i) * 4);
            if (!guest_ok(obj, kObjStts + 4)) continue;
            const uint32_t stts = ld32(obj + kObjStts);
            for (Pushed& p : g_pushed)
                if (p.actor && p.stts == stts) p.inCo = true;
        }
        for (Pushed& p : g_pushed) {
            if (!p.actor || !p.stts) continue;
            if (!p.inCo && (p.lastAdded.x != 0 || p.lastAdded.y != 0 || p.lastAdded.z != 0) && guest_ok(p.stts, 0x18))
                st_vec(p.stts, blade_push::push_base(ld_vec(p.stts), p.lastAdded, false));
            p.lastAdded = {0, 0, 0};
        }
    }
    const Config c = config();
    if (!((c.swordPush && c.trackedSword) || c.handPush) || !first_person_play()) {
        for (Pushed& p : g_pushed) p = {};
        return;
    }
    PushBlade b;
    PushBlade tools[3];
    uint32_t link = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        b = g_pushBlade;
        tools[0] = g_pushBlade, tools[1] = g_pushHands[0], tools[2] = g_pushHands[1];
        link = g_link.valid ? g_link.link : 0;
    }
    // (the pushers this step: the blade (vr.swordPush with the tracked sword) and each hand (vr.handPush), the same
    // physics for all; the blade 3 cm thick, a hand 4 cm)
    bool toolOn[3];
    for (int i = 0; i < 3; ++i) toolOn[i] = tools[i].step != ~0ull && step <= tools[i].step + 1 && link;
    toolOn[0] = toolOn[0] && c.swordPush && c.trackedSword;
    toolOn[1] = toolOn[1] && c.handPush, toolOn[2] = toolOn[2] && c.handPush;
    const bool anyTool = toolOn[0] || toolOn[1] || toolOn[2];
    const float toolRadius[3] = {0.03f * world_scale(), 0.04f * world_scale(), 0.04f * world_scale()};
    ++g_pushStats.steps;
    const uint32_t ship = link ? ld32(play() + kPlayShip) : 0;
    const uint32_t carried = link ? ld32(link + kKeptGrabActor) : 0;
    // every body of the step: the target bodies (the enemy's shape, the ones the sword's hits use) and the push bodies
    auto scan = [&](uint32_t list, uint32_t countAt, uint32_t max, bool target) {
        const int count = int(std::min<uint32_t>(ld32(ccs + countAt), max));
        for (int i = 0; i < count; ++i) {
            const uint32_t obj = ld32(ccs + list + uint32_t(i) * 4);
            if (!guest_ok(obj, kObjShape + 0x20)) continue;
            if (!(ld32(obj + (target ? kObjTgSPrm : kObjCoSPrm)) & 1)) continue;
            const uint32_t stts = ld32(obj + kObjStts);
            if (!guest_ok(stts, 0x18)) continue;
            const uint32_t actor = ld32(stts + kSttsActor);
            if (!actor || actor == link || actor == ship || actor == carried || !guest_ok(actor, kActorShapeZ + 2)) continue;
            if (!push_allowed(actor)) continue;  // (friendly characters and extras: left alone)
            const uint32_t vtbl = ld32(obj + kObjVtbl);
            if (!guest_ok(vtbl, kVtblGetShapeAttr + 4)) continue;
            const uint32_t fn = ld32(vtbl + kVtblGetShapeAttr);
            blade_push::Body body;
            if (fn == kCylGetShapeAttr) {
                body.shape = blade_push::Shape::Cylinder;
                body.a = ld_vec(obj + kObjShape);
                body.radius = float(ldf32(obj + kObjShape + 0xC));
                body.height = float(ldf32(obj + kObjShape + 0x10));
            } else if (fn == kSphGetShapeAttr) {
                body.shape = blade_push::Shape::Sphere;
                body.a = ld_vec(obj + kObjShape);
                body.radius = float(ldf32(obj + kObjShape + 0xC));
            } else if (fn == kCpsGetShapeAttr) {
                body.shape = blade_push::Shape::Capsule;
                body.a = ld_vec(obj + kObjShape);
                body.b = ld_vec(obj + kObjShape + 0xC);
                body.radius = float(ldf32(obj + kObjShape + 0x1C));
            } else {
                ++g_pushStats.skipped;  // (triangles: none of an enemy's bodies)
                continue;
            }
            if (!finite(body.a) || !(body.radius > 0 && body.radius < 2000) || !(body.height >= 0 && body.height < 5000) ||
                (body.shape == blade_push::Shape::Capsule && !finite(body.b)))
                continue;
            // the enemy's top (its touched place's height on it)
            const float top = body.shape == blade_push::Shape::Cylinder ? body.a.y + body.height
                              : body.shape == blade_push::Shape::Sphere ? body.a.y + body.radius
                                                                        : std::max(body.a.y, body.b.y) + body.radius;
            Pushed* known = pushed_slot(actor, step, false);
            if (known && known->lastStep + 1 >= step) known->top = std::max(known->top, top);
            if (!anyTool) continue;
            // (its contact last step: the entry side kept while the same pusher stays in; each pusher tested, the
            // deepest kept)
            const bool was = known && known->state.touching && known->lastStep + 1 >= step;
            blade_push::Contact k;
            int kt = -1;
            for (int ti = 0; ti < 3; ++ti) {
                if (!toolOn[ti]) continue;
                const PushBlade& tb = tools[ti];
                const bool same = was && known->tool == ti;
                const blade_push::Contact kk = blade_push::find_contact(body, tb.before.root, tb.before.tip, tb.now.root,
                                                                        tb.now.tip, toolRadius[ti], same,
                                                                        same ? known->state.normal : Vec3{});
                if (kk.hit && (kt < 0 || kk.depth > k.depth)) k = kk, kt = ti;
            }
            if (kt < 0) continue;
            ++g_pushStats.contacts;
            Pushed* p = known ? known : pushed_slot(actor, step, true);
            p->top = std::max(p->top, top);
            if (p->have && p->contact.depth >= k.depth && !(k.first && p->contact.swept)) continue;  // (its deepest)
            p->have = true;
            p->contact = k;
            p->tool = kt;
            p->stts = stts;
            p->radius = body.radius;
            p->name = int16_t(ld16(actor + kActorName));
            p->weight = ld8(stts + kSttsWeight);
            p->frozen = frozen_enemy(actor);
            if (p->frozen && !p->frozenLogged) {
                p->frozenLogged = true;
                LOG("[vr push] actor %08X (kind %04X) frozen (the game lets Link carry it): pushed along the floor only, "
                    "kept on it and upright (attention flags %08X)", actor, unsigned(uint16_t(p->name)),
                    ld32(actor + kActorAttention));
            }
            {
                // (the shield: marked so, and the blade in front of the enemy, within 45 degrees of its facing)
                const uint32_t sp = target ? ld32(obj + kObjShieldSPrm) : 0;
                const float face = s16_to_radians(int16_t(ld16(actor + kActorShapeY)));
                const Vec3 fwd{std::sin(face), 0, std::cos(face)};
                const Vec3 toBlade = blade_push::hnorm(k.point - ld_vec(actor + kPos));
                p->shield = (sp & 1) && dot(fwd, toBlade) > 0.7071f;
            }
        }
    };
    scan(kCcSTgList, kCcSTgCount, kCcSTgMax, true);
    scan(kCcSCoList, kCcSCoCount, kCcSCoMax, false);
    if (cpu)
        for (int ti = 0; ti < 3; ++ti)
            if (toolOn[ti]) blade_push_blocks(cpu, link, tools[ti], ti);
    // (a slot made this step for an actor whose stts is in the push list: inCo was looked up before it existed)
    {
        const int coCount = int(std::min<uint32_t>(ld32(ccs + kCcSCoCount), kCcSCoMax));
        for (Pushed& p : g_pushed) {
            if (!p.actor || p.inCo || !p.stts) continue;
            for (int i = 0; i < coCount && !p.inCo; ++i) {
                const uint32_t obj = ld32(ccs + kCcSCoList + uint32_t(i) * 4);
                if (guest_ok(obj, kObjStts + 4) && ld32(obj + kObjStts) == p.stts) p.inCo = true;
            }
        }
    }
    // the thing A would lift now (Link's A attention entry, a carry, while A reads Lift or Pick Up): a hand that touches it
    // lifts it (the pad presses A) instead of pushing it
    uint32_t liftId = 0;
    if (link && play()) {
        const uint8_t doStatus = ld8(play() + kPlayDoStatus);
        const uint32_t entry = ld32(link + kLinkAttnEntryA);
        if ((doStatus == kDoStatusLift || doStatus == kDoStatusPickUp) && guest_ok(entry, 0x10) &&
            ld32(entry + kAttListType) == kAttnCarry)
            liftId = ld32(entry + kAttListActorId);
    }
    // each enemy's response: the touched and the ones still settling
    blade_push::Tuning t;
    t.dt = kStepSeconds;
    t.unitsPerMetre = world_scale();
    t.strength = std::clamp(c.swordPushStrength, 0.0f, 100.0f);
    t.softness = std::clamp(c.swordPushSoftness, 0.0f, 0.9f);
    t.groundFriction = std::clamp(c.swordPushSlide, 0.5f, 15.0f);
    t.liftShare = std::clamp(c.swordPushLift, 0.0f, 2.0f);
    t.bladeMass = std::clamp(c.swordPushImpact, 0.2f, 5.0f);
    float deepest = 0;
    const Pushed* deepP = nullptr;
    for (Pushed& p : g_pushed) {
        if (!p.actor) continue;
        const bool settling = p.state.falling || p.lifted;
        if (!p.have && (p.lastStep + 1 < step || (step > p.touchedStep + 90 && !(settling && step < p.touchedStep + 600)))) {
            p = {};  // (gone, or 3 s untouched; one still up or coming down is watched for 20 s)
            continue;
        }
        if (!guest_ok(p.actor, kActorShapeZ + 2) || (p.stts && !guest_ok(p.stts, 0x18))) { p = {}; continue; }
        const Vec3 pos = ld_vec(p.actor + kPos);
        const bool consecutive = p.lastStep + 1 == step && finite(p.lastPos);
        // its own motion since last step: its move less what we asked (its walking, its jumps, the game's other pushes)
        p.bodyVel = {0, 0, 0};
        p.ownVy = 0;
        if (consecutive) {
            const Vec3 d = pos - p.lastPos;
            p.bodyVel = blade_push::flat(d - p.asked) * (1.0f / kStepSeconds);
            const float sp = blade_push::hlen(p.bodyVel), cap = 10.0f * world_scale();
            if (!(sp < cap)) p.bodyVel = sp > 0 && std::isfinite(sp) ? p.bodyVel * (cap / sp) : Vec3{0, 0, 0};
            p.ownVy = d.y - p.asked.y;
        }
        // did the game move it by what we asked? (along the way asked: the proof the game itself lets it be pushed, and
        // that its own movement or animation does not overwrite the push)
        if (p.checkAsk && consecutive) {
            p.checkAsk = false;
            const float askLen = blade_push::hlen(p.asked);
            const float got = dot(blade_push::flat(pos - p.posAtAsk), blade_push::hnorm(p.asked));
            g_pushStats.gameMoved += std::max(0.0f, got);
            g_pushStats.gameAsked += askLen;
            if (askLen > 0.3f) {
                p.askSum += askLen, p.gotSum += got, ++p.askSteps;
                if (got > 0.4f * askLen) p.tookEver = true;
            }
            if (p.askSteps >= 10) {
                if (p.gotSum <= 0.25f * p.askSum && p.askSum > 15.0f && !p.refuses) {
                    p.refuses = true;
                    ++(p.tookEver ? g_pushStats.held : g_pushStats.refused);
                    LOG("[vr push] actor %08X (kind %04X): moved %.1f of %.1f units asked by the game's push over %d steps: "
                        "%s; left where it is", p.actor, unsigned(uint16_t(p.name)), double(p.gotSum), double(p.askSum),
                        p.askSteps, p.tookEver ? "its own logic holds it now (a state or animation that sets its position)"
                                               : "the game never moves it by a push (a fixed object, or one its own logic holds)");
                } else if (p.gotSum > 0.25f * p.askSum) {
                    p.refuses = false;
                }
                p.askSum = p.gotSum = 0, p.askSteps = 0;
            }
        }
        p.lastPos = pos;
        p.lastStep = step;
        // the floor under it: the game's line check from 40 units above its feet (a sink deeper than that is not
        // found; from higher, an overhang or a ceiling above it would be taken for its floor and it put up there) to 6 m
        // below
        {
            Vec3 floorAt;
            p.haveFloor = cpu && link && line_hit(cpu, link, pos + Vec3{0, 40, 0}, pos - Vec3{0, 600, 0}, floorAt);
            p.overFloor = p.haveFloor ? pos.y - floorAt.y : NAN;
            p.floorY = p.haveFloor ? floorAt.y : 0;
        }
        const float ownGravity = float(ldf32(p.actor + kActorGravity));
        const blade_push::Props props = props_of(p.name, p.weight);
        p.immovable = props.immovable;
        // (where it stood when first touched: the floor under it when on it or clearly mid-jump (its vertical speed over 4
        // units a step), else its own height: at a ledge's edge, its centre over the drop, that is the ledge)
        if (!p.baseSet && p.have) {
            const float sy = float(ldf32(p.actor + kActorSpeedY));
            p.baseY = p.haveFloor && (p.overFloor < 8.0f || std::fabs(sy) > 4.0f) ? p.floorY : pos.y;
            p.baseSet = true;
        }
        if (p.have && !p.groundSet) {
            // (a ground enemy: on the floor, or under gravity of its own (mid-jump) when first touched. A flier, neither:
            // never moved up or down by us)
            p.groundSet = true;
            p.groundEnemy = p.haveFloor && (p.overFloor < 8.0f || ownGravity < -0.1f);
        }
        // the vertical: the floor's constraint, our own gravity for a lift or a frozen hover, a sunk one put back
        {
            blade_push::VerticalIn vi;
            vi.overFloor = p.overFloor;
            vi.groundedAtTouch = p.groundSet ? p.groundEnemy : (p.haveFloor && p.overFloor < 8.0f);
            vi.ownVy = p.ownVy;
            vi.ownGravity = std::isfinite(ownGravity) ? ownGravity : 0.0f;
            vi.aboveStart = p.baseSet ? pos.y - p.baseY : NAN;
            if (p.frozen) {
                // a frozen enemy: never lifted and never left in the air (its frozen self falls with no floor stop): held
                // on the floor, put back onto it when off it either way
                p.moveY = p.haveFloor && std::isfinite(p.overFloor) && std::fabs(p.overFloor) < 40.0f
                              ? std::clamp(-p.overFloor, -20.0f, 20.0f) : 0.0f;
                p.vertical = blade_push::Vertical::None;
                p.state.falling = false, p.state.vy = 0;
            } else if (p.immovable || !p.tookEver) {
                // (never moved up or down before the game has moved it by our push: an upward strike's lift waits two
                // steps for that proof, then is dropped)
                p.moveY = 0, p.vertical = blade_push::Vertical::None;
                if (p.immovable || step > p.touchedStep + 2) p.state.falling = false, p.state.vy = 0;
            } else {
                p.moveY = blade_push::vertical_step(vi, t, p.state, p.vertical);
            }
            if (!std::isfinite(p.moveY)) p.moveY = 0;
            using blade_push::Vertical;
            if (p.vertical != p.lastVertical && p.vertical != Vertical::None) {
                if (p.vertical == Vertical::Landed) ++g_pushStats.landed;
                if (p.vertical == Vertical::Sunk) ++g_pushStats.sunk;
                if (p.vertical == Vertical::Hover) ++g_pushStats.hover;
                if (p.vertical == Vertical::GaveUp) ++g_pushStats.gaveUp;
                if (p.vLogs++ < 30)
                    LOG("[vr push floor] actor %08X (kind %04X): %s; %s; its own vertical move %.2f units a step (its speed "
                        "%.2f, gravity %.2f), ours %.2f units this step (%.0f units/s)", p.actor, unsigned(uint16_t(p.name)),
                        blade_push::vertical_name(p.vertical),
                        p.haveFloor ? (p.overFloor >= 0 ? "above the floor" : "BELOW the floor") : "no floor found under it",
                        double(p.ownVy), double(float(ldf32(p.actor + kActorSpeedY))), double(ownGravity), double(p.moveY),
                        double(p.state.vy));
            }
            p.lastVertical = p.vertical;
        }
        // (the height watch: risen 15 units over the floor, a line every half second while up, and when down again)
        if (p.baseSet) {
            const float up = p.haveFloor ? p.overFloor : pos.y - p.baseY;
            auto watchLine = [&](const char* what) {
                if (p.liftLogs++ >= 40) return;
                LOG("[vr push watch] actor %08X (kind %04X) %s: %s %.1f units (the floor at y %.1f); vertical speed %.2f, "
                    "gravity %.2f; touched %s; ours %s (%.0f units/s); %.1f s since first lifted", p.actor,
                    unsigned(uint16_t(p.name)), what, p.haveFloor ? (p.overFloor >= 0 ? "above the floor by" : "BELOW the floor by")
                                                                  : "no floor found; above where first touched by",
                    double(p.haveFloor ? std::fabs(p.overFloor) : pos.y - p.baseY), double(p.floorY),
                    double(float(ldf32(p.actor + kActorSpeedY))), double(ownGravity), p.have ? "now" : "not now",
                    blade_push::vertical_name(p.vertical), double(p.state.vy), p.lifted ? double(step - p.liftedAt) / 30.0 : 0.0);
            };
            if (!p.lifted && up > 15.0f) {
                p.lifted = true, p.liftedAt = step, p.liftLogAt = step;
                watchLine("lifted");
            } else if (p.lifted && up < 5.0f) {
                watchLine("down again");
                p.lifted = false;
            } else if (p.lifted && step >= p.liftLogAt + 15) {
                p.liftLogAt = step;
                watchLine("still up");
            }
        }
        // a hand on the thing A would lift: lifted, not pushed
        bool lifting = false;
        if (p.have && p.tool != 0 && liftId && ld32(p.actor + 4) == liftId && g_gripLatch[p.tool - 1].closed) {
            lifting = true;
            g_liftGripClaim[p.tool - 1] = true;
            if (g_handLiftStep.load(std::memory_order_relaxed) + kCarryThrowGap < step) {
                g_handLiftId.store(liftId, std::memory_order_relaxed);
                g_handLiftHand.store(p.tool - 1, std::memory_order_relaxed);
                g_handLiftStep.store(step, std::memory_order_release);
                LOG("[vr lift] the %s hand touched actor %08X (kind %04X), the thing A lifts (A reads %02X), its grip closed: lifted",
                    p.tool == 1 ? "left" : "right", p.actor, unsigned(uint16_t(p.name)), unsigned(ld8(play() + kPlayDoStatus)));
            }
        }
        // the push along the floor
        blade_push::Input in;
        in.c = p.have && !lifting ? p.contact : blade_push::Contact{};
        p.bladeVel = p.omega = {0, 0, 0};
        if (p.have) {
            const PushBlade& tb = tools[std::clamp(p.tool, 0, 2)];
            p.bladeVel = blade_push::contact_velocity(tb.before.root, tb.before.tip, tb.now.root, tb.now.tip, p.contact.point,
                                                      kStepSeconds, p.omega);
        }
        in.bladeVel = p.bladeVel;
        in.bodyVel = p.bodyVel;
        const float feet = pos.y;
        p.height01 = p.have && p.top > feet + 1.0f ? std::clamp((p.contact.point.y - feet) / (p.top - feet), 0.0f, 1.0f) : 0.5f;
        in.height01 = p.height01;
        in.shield = p.shield;
        in.grounded = p.groundEnemy && p.haveFloor && p.overFloor < t.hoverTolerance;
        p.resp = blade_push::respond(in, props, t, p.state);
        if (p.refuses) p.state.velocity = {0, 0, 0}, p.state.yawRate = 0;  // (no push speed built up against a fixed one)
        if (p.resp.liftVel > 0) ++g_pushStats.lifts;
        if (p.have) {
            p.touchedStep = step;
            ++g_pushStats.enemies;
            if (props.immovable) ++g_pushStats.immovable;
            if (p.contact.swept) ++g_pushStats.swept;
            if (p.contact.first) ++g_pushStats.strikes;
            if (p.contact.crossed) ++g_pushStats.crossed;
            if (p.shield) ++g_pushStats.shield;
            ++g_pushStats.region[int(p.resp.region)];
            if (p.resp.staggered) ++g_pushStats.staggers;
            g_pushStats.deepest = std::max(g_pushStats.deepest, p.contact.depth);
            g_pushStats.maxForce = std::max(g_pushStats.maxForce, p.resp.force);
            g_pushStats.maxImpulse = std::max(g_pushStats.maxImpulse, p.resp.impulse);
            if (p.contact.depth > deepest || !deepP) deepest = p.contact.depth, deepP = &p;
            // (vr.swordPushDebug: every quantity of the contact, each touched enemy every 3rd step)
            if (c.swordPushDebug && step >= p.debugLogAt + 3 && p.debugLogs++ < 400) {
                p.debugLogAt = step;
                const float upm = world_scale();
                const Vec3 vr = blade_push::flat(p.bladeVel - p.bodyVel) - p.state.velocity;
                LOG("[vr push debug] actor %08X (kind %04X, mass %.1f%s): blade at the contact %.2f %.2f %.2f m/s (turning "
                    "%.1f rad/s), the enemy's own %.2f %.2f m/s, ours %.2f %.2f m/s; against it %.2f %.2f m/s: pressing in "
                    "%.2f, sliding %.2f; normal %.2f %.2f%s%s%s; depth %.1f units at %.0f%% along the blade; force %.1f "
                    "(press %.1f, slide %.1f) towards %.2f %.2f, impulse %.2f; moved %.1f units this step%s; floor: %s %.1f, "
                    "its vertical %.2f units a step, %s; %s; %s", p.actor, unsigned(uint16_t(p.name)), double(props.mass),
                    p.shield ? ", shield" : "", double(p.bladeVel.x / upm), double(p.bladeVel.y / upm),
                    double(p.bladeVel.z / upm), double(length(p.omega)), double(p.bodyVel.x / upm), double(p.bodyVel.z / upm),
                    double(p.state.velocity.x / upm), double(p.state.velocity.z / upm), double(vr.x / upm), double(vr.z / upm),
                    double(p.resp.vn), double(p.resp.vt), double(p.contact.normal.x), double(p.contact.normal.z),
                    p.contact.first ? ", arrived" : "", p.contact.swept ? ", swept through" : "",
                    p.contact.crossed ? ", past its middle (entry side kept)" : "", double(p.contact.depth),
                    double(p.contact.along * 100.0f), double(p.resp.force), double(p.resp.normalForce),
                    double(p.resp.tangentForce), double(p.resp.dir.x), double(p.resp.dir.z), double(p.resp.impulse),
                    double(blade_push::hlen(p.resp.move)), p.inCo ? " (the game's push)" : " (the game's push, its push body off)",
                    p.haveFloor ? (p.overFloor >= 0 ? "above by" : "BELOW by") : "none found", double(std::fabs(p.overFloor)),
                    double(p.ownVy), in.grounded ? "grounded" : "not grounded", blade_push::vertical_name(p.vertical),
                    p.immovable ? "immovable (never moved)" : p.refuses ? "not taking the push (left where it is)"
                                                            : p.tookEver ? "taking the push" : "not yet moved by the push");
            }
        }
    }
    if (deepP) {
        const Vec3 rel = blade_push::flat(deepP->bladeVel - deepP->bodyVel) - deepP->state.velocity;
        g_pushDebug = {true, deepP->contact.point, deepP->resp.dir, rel, deepP->resp.force, false, step};
    }
    for (const Pushed& p : g_pushed)  // (the press guard: the blade's own contacts only)
        if (p.have && p.tool == 0 && !props_of(p.name, p.weight).immovable) g_bladeTouchStep.store(step, std::memory_order_relaxed);
}

void blade_push_after(Cpu* cpu) {
    const uint64_t step = interp::logic_steps();
    float pushedNow[2] = {0, 0};  // (the step's biggest push of a touched enemy, by hand: its vibration)
    const Config pc = config();
    (void)cpu;
    for (Pushed& p : g_pushed) {
        if (!p.actor || p.lastStep != step || !guest_ok(p.actor, kActorShapeZ + 2)) continue;
        Vec3 mv = blade_push::flat(p.resp.move);
        const Vec3 posBefore = ld_vec(p.actor + kPos);
        p.posAtAsk = posBefore;
        float moved = blade_push::hlen(mv);
        if (moved > 0.01f && finite(posBefore)) {
            if (p.stts && guest_ok(p.stts, 0x18) && !p.immovable) {
                const Vec3 cur = ld_vec(p.stts);  // (cleared this step by the game, or our last step's already taken out)
                if (finite(cur)) {
                    st_vec(p.stts, cur + mv);  // (cCcD_Stts::PlusCcMove: the actor moves by it in its next execute)
                    p.lastAdded = mv;
                } else {
                    mv = {0, 0, 0}, moved = 0;
                }
            }
            if (p.have && !p.refuses) {
                const int side = std::clamp(pusher_side(p.tool, pc), 0, 1);
                pushedNow[side] = std::max(pushedNow[side], moved);
            }
            g_pushStats.moved += moved;
            g_pushStats.biggest = std::max(g_pushStats.biggest, moved);
            if (g_pushDebug.step == step) g_pushDebug.moved = true;
        } else {
            mv = {0, 0, 0};
        }
        // the vertical: directly, as the floor allows (a frozen enemy does not move by its push field at all)
        float dy = p.moveY;
        if (dy != 0 && p.haveFloor && p.tookEver && !p.immovable) {
            const Vec3 now = ld_vec(p.actor + kPos);
            dy = std::max(dy, p.floorY - now.y);  // (never below the floor)
            if (std::fabs(dy) > 1e-3f) st_vec(p.actor + kPos, now + Vec3{0, dy, 0});
        } else {
            dy = 0;
        }
        p.asked = {mv.x, dy, mv.z};
        p.checkAsk = moved > 0.01f;
        // turned by an off-centre push: its facing and its way of moving (only one the game has moved by our push)
        const bool moves = p.tookEver && !p.refuses && !p.immovable;
        // (2026-12-05, the owner: "pushing the bat enemy rotates them upside down, for this enemy lets make is to the push
        // doesn't effect their orientation") the bat (kind 00D7) keeps its orientation: no turn, no lean. Its own code sets
        // its body's tilt as it flies, so the lean we drew was not ours to put back at the next step (blade_push_step_start
        // takes it off only where the angle is still ours) and stayed; each stagger's lean (up to staggerLeanDeg, 26
        // degrees; 104 staggers in the owner's log) added to the last until it was upside down. The push still moves it
        // (2026-12-05, the owner: "the Kargaroc, Keese, Peahat, are all flying enemies, and we should make sure they don't
        // rotate when we push them, see what we did for bats") flying enemies keep their orientation: the Keese 00D7 (the
        // "bat", normal and fire), the Peahat 00D1 (and the Seahat, the same class) and the Kargaroc 00B5 (the game's
        // profiles: story_enemy_ownership.cpp descriptors, story_enemies_more.h the Kargaroc's row); the Bubble 00CF too
        // (asked for, the Red Bubble: a flying skull; the Blue Bubble is the same class)
        const uint16_t kindId = uint16_t(p.name);
        // a frozen enemy too (2026-12-06: tipped over and lay half under the floor): its frozen self does not stand it up
        const bool keepsOrientation =
            p.frozen || kindId == 0x00D7 || kindId == 0x00D1 || kindId == 0x00B5 || kindId == 0x00CF;
        if (moves && !keepsOrientation && std::fabs(p.resp.turnDeg) > 0.01f) {
            const int16_t d = int16_t(p.resp.turnDeg * 32768.0f / 180.0f);
            st16(p.actor + kActorAngleY, uint16_t(int16_t(ld16(p.actor + kActorAngleY)) + d));
            st16(p.actor + kActorShapeY, uint16_t(int16_t(ld16(p.actor + kActorShapeY)) + d));
            g_pushStats.turned += std::fabs(p.resp.turnDeg);
        }
        // the lean, drawn this step only (its shape's angle about x and z, put back at the next step's start: its logic
        // never sees it; an actor that draws without its shape's angle simply does not lean)
        const int16_t lx = int16_t(p.state.leanX * 32768.0f / kPi), lz = int16_t(p.state.leanZ * 32768.0f / kPi);
        const int16_t tiltX = int16_t(ld16(p.actor + kActorShapeX)), tiltZ = int16_t(ld16(p.actor + kActorShapeZ));
        const bool tilted = std::abs(int(tiltX)) > kLeanTiltMax || std::abs(int(tiltZ)) > kLeanTiltMax;
        if (moves && !keepsOrientation && !g_ownTilt[kindId] && !tilted && (lx || lz)) {
            p.leanX = lx, p.leanZ = lz;
            p.wroteX = int16_t(int16_t(ld16(p.actor + kActorShapeX)) + lx);
            p.wroteZ = int16_t(int16_t(ld16(p.actor + kActorShapeZ)) + lz);
            st16(p.actor + kActorShapeX, uint16_t(p.wroteX));
            st16(p.actor + kActorShapeZ, uint16_t(p.wroteZ));
            p.leanOn = true;
        }
        // each enemy's first contact: the proof, with everything that decided its response
        if (p.have && !p.logged) {
            p.logged = true;
            const blade_push::Props pr = props_of(p.name, p.weight);
            const float upm = world_scale();
            LOG("[vr push] %s on actor %08X (kind %04X, the game's weight %u: mass %.1f, resistance %.1f%s%s): %.1f "
                "units deep at %.0f%% along it, its %s (height %.2f, %.2f off centre)%s; it moved %.2f m/s there "
                "(pressing in %.2f, sliding %.2f); force %.1f, impulse %.2f; pushed %.1f units towards %.2f %.2f, turned %.1f "
                "degrees, leaning %.1f degrees%s; %s; %s", p.tool == 0 ? "the blade" : p.tool == 1 ? "the left hand" : "the right hand",
                p.actor, unsigned(uint16_t(p.name)), p.weight, double(pr.mass),
                double(pr.resistance), pr.immovable ? ", immovable" : "", p.shield ? ", a shield" : "",
                double(p.contact.depth), double(p.contact.along * 100.0f), region_name(p.resp.region), double(p.height01),
                double(p.resp.side01), p.contact.swept ? " (a swing through)" : p.contact.first ? " (arrived)" : "",
                double(length(p.bladeVel) / upm), double(p.resp.vn), double(p.resp.vt), double(p.resp.force),
                double(p.resp.impulse), double(moved), double(p.resp.dir.x), double(p.resp.dir.z), double(p.resp.turnDeg),
                double(std::sqrt(p.state.leanX * p.state.leanX + p.state.leanZ * p.state.leanZ) * 180.0f / kPi),
                p.resp.staggered ? "; staggered" : "", p.inCo ? "its push body on (the game clears its push)"
                                                              : "its push body off (our push taken back out each step)",
                p.haveFloor ? (p.groundEnemy ? "on the ground" : "a flier: not moved up or down") : "no floor found");
        } else if (p.resp.staggered) {
            LOG("[vr push] actor %08X (kind %04X) staggered by the blade (its %s)", p.actor, unsigned(uint16_t(p.name)),
                region_name(p.resp.region));
        }
    }
    // (2026-12-03, asked for: "i want to feel a small vibration when i push") a light buzz in the sword hand each step the
    // blade pushes an enemy, a little stronger with a harder push (vr.swordPushHaptic: 0 off)
    for (int side = 0; side < 2; ++side) {
        if (!(pushedNow[side] > 0.05f) || pc.swordPushHaptic <= 0) continue;
        const float full = blade_push::Tuning{}.maxSpeed * world_scale() * kStepSeconds;
        const float k = std::clamp(0.4f + 0.6f * pushedNow[side] / std::max(1.0f, full), 0.4f, 1.0f);
        session().haptic(side, std::clamp(pc.swordPushHaptic * k, 0.0f, 1.0f), 0.045f);
    }
    if (std::chrono::steady_clock::now() - g_pushStats.since > std::chrono::seconds(10) && g_pushStats.steps) {
        if (g_pushStats.contacts || g_pushStats.landed || g_pushStats.sunk || g_pushStats.hover)
            LOG("[vr push] (10 s) %llu steps; %llu enemy-steps in contact (%llu bodies touched; legs %llu, chest %llu, "
                "shoulder %llu, head %llu; %llu strikes, %llu swings through, %llu blades past the middle, %llu on shields, "
                "%llu on immovable ones); deepest %.1f units, biggest push %.1f units a step, %.0f units pushed in all, most "
                "force %.1f, most impulse %.2f, %.0f degrees turned, %llu staggers; the game moved them %.0f units of the %.0f "
                "asked; %llu never moved by the game's push (fixed: left where they are), %llu held by their own logic; floor: %llu "
                "lifted, %llu landed, %llu put back from under it, %llu brought down from hovering, %llu held up by their own logic",
                (unsigned long long)g_pushStats.steps, (unsigned long long)g_pushStats.enemies,
                (unsigned long long)g_pushStats.contacts, (unsigned long long)g_pushStats.region[0],
                (unsigned long long)g_pushStats.region[1], (unsigned long long)g_pushStats.region[2],
                (unsigned long long)g_pushStats.region[3], (unsigned long long)g_pushStats.strikes,
                (unsigned long long)g_pushStats.swept, (unsigned long long)g_pushStats.crossed,
                (unsigned long long)g_pushStats.shield, (unsigned long long)g_pushStats.immovable,
                double(g_pushStats.deepest), double(g_pushStats.biggest), double(g_pushStats.moved),
                double(g_pushStats.maxForce), double(g_pushStats.maxImpulse), double(g_pushStats.turned),
                (unsigned long long)g_pushStats.staggers, double(g_pushStats.gameMoved), double(g_pushStats.gameAsked),
                (unsigned long long)g_pushStats.refused, (unsigned long long)g_pushStats.held,
                (unsigned long long)g_pushStats.lifts, (unsigned long long)g_pushStats.landed,
                (unsigned long long)g_pushStats.sunk, (unsigned long long)g_pushStats.hover,
                (unsigned long long)g_pushStats.gaveUp);
        // (the debug check) the sword drawn against the blade the push used: turned is a fault (it must be 0), the tip's
        // offset is the controller's newer sample since the step
        if (g_drawnBladeCheck.draws)
            LOG("[vr push] the sword drawn against the push's blade (%llu draws): turned at most %.2f degrees, its tip at most "
                "%.1f units off (the controller's newer sample)", (unsigned long long)g_drawnBladeCheck.draws,
                double(g_drawnBladeCheck.turnDeg), double(g_drawnBladeCheck.tipOff));
        g_drawnBladeCheck = {};
        g_pushStats = {};
    }
}

// the debug view (vr.swordPushDebug), at the deepest contact: the applied force on the second beam (coming in along the
// force's way to the contact point, longer with more force; bright: the enemy moved), and the contact point's velocity
// against the enemy on the first (the aiming laser's, free while the sword is out), the same way
bool blade_push_debug(LaserView& force, LaserView& velocity) {
    const uint64_t step = interp::logic_steps();
    if (!config().swordPushDebug || !g_pushDebug.on || g_pushDebug.step + 2 < step) return false;
    const float upm = world_scale();
    if (blade_push::nonzero(g_pushDebug.forceDir)) {
        const float len = std::min(8.0f + 0.6f * g_pushDebug.force, 0.8f * upm);  // game units
        force.visible = true;
        force.to = to_xr_point(g_map, g_pushDebug.point);
        force.from = to_xr_point(g_map, g_pushDebug.point - g_pushDebug.forceDir * len);
        force.valid = g_pushDebug.moved;
    }
    const float vl = blade_push::hlen(g_pushDebug.relVel);
    if (vl > 1.0f) {
        const float len = std::min(8.0f + 0.15f * vl, 0.8f * upm);
        velocity.visible = true;
        velocity.to = to_xr_point(g_map, g_pushDebug.point);
        velocity.from = to_xr_point(g_map, g_pushDebug.point - blade_push::hnorm(g_pushDebug.relVel) * len);
        velocity.valid = true;
    }
    return force.visible || velocity.visible;
}

int shield_check(uint32_t atInf, uint32_t tgInf) {
    if (!running() || !atInf || !tgInf || g_thirdPerson.load() || !first_person_play()) return -1;
    const uint32_t link = g_link.link;
    constexpr uint32_t kLinkCyl = 0x765C;  // daPy_lk_c::mCyl (dCcD_Cyl: dCcD_GObjInf first)
    if (!link || tgInf != link + kLinkCyl || !g_held.shieldOnHand || !config().trackedSword) return -1;
    ShieldPanel p;
    {
        std::lock_guard<std::mutex> panelLock(g_panelMutex);
        p = g_shieldPanel;
    }
    if (!p.valid || p.link != link || !finite(p.centre) || !finite(p.face)) return -1;
    static const float kShieldRadius = [] {  // game units (WWHD_VR_SHIELD_RADIUS: tuning)
        const char* e = std::getenv("WWHD_VR_SHIELD_RADIUS");
        const float v = e ? float(std::atof(e)) : 0.0f;
        return v > 1.0f && v < 100.0f ? v : 18.0f;
    }();
    constexpr float kReach = 6.0f;     // units past its rim and in front of its face that still meet it
    constexpr float kBehind = 4.0f;    // units behind its face (its thickness, the handle)
    const Vec3 lo = ld_vec(atInf + 0xF8), hi = ld_vec(atInf + 0x104);
    if (!finite(lo) || !finite(hi) || hi.x < lo.x || hi.y < lo.y || hi.z < lo.z) return -1;
    // the box's point nearest the panel's centre, in the panel's frame: along its face and across it
    const Vec3 q{std::clamp(p.centre.x, lo.x, hi.x), std::clamp(p.centre.y, lo.y, hi.y), std::clamp(p.centre.z, lo.z, hi.z)};
    const Vec3 d = q - p.centre;
    const float along = dot(d, p.face);
    const float across = length(d - p.face * along);
    const bool meets = across <= kShieldRadius + kReach && along >= -kBehind && along <= kShieldRadius + kReach;
    const Vec3 mid = (lo + hi) * 0.5f;
    const float midAlong = dot(mid - p.centre, p.face);
    const Vec3 v = ld_vec(atInf + 0x7C);  // dCcD_GObjAt::mVec: which way the attack moves (zero for many)
    const float speed = finite(v) ? length(v) : 0.0f;
    const bool intoFace = speed > 0.01f && dot(v, p.face) < 0.0f;
    const bool front = midAlong > 0.0f || intoFace;
    // (2026-12-09, the owner: "no light arrows can pass below the shield"; "just for this fight you can extend the light
    // arrow block for the shield all the way to the floor") on the final battle's stage (GTower), a light arrow coming
    // at him (g_incomingArrow: Zelda's; its attack's collider at the arrow's +0x4B8) is blocked by the shield and by
    // everything under it to the floor: from the front, the box's point nearest the shield's centre no higher than the
    // centre and no farther beside it, flat, than the shield's own reach (kShieldRadius + kReach). Past the side it
    // still passes; every other attack, and anywhere else, stays the panel's
    constexpr uint32_t kArrowAtCps = 0x4B8;
    const char* stageNow = stage_name();
    const bool finalBattle = stageNow && std::strncmp(stageNow, kFinalBattleStage, 8) == 0;
    const bool lightArrow = finalBattle && g_incomingArrow.arrow && atInf == g_incomingArrow.arrow + kArrowAtCps;
    bool under = false;
    if (lightArrow && front && !meets) {
        const Vec3 off = q - p.centre;
        const Vec3 flat = off - p.face * dot(off, p.face);  // (across the face)
        const float beside = std::sqrt(flat.x * flat.x + flat.z * flat.z);
        under = off.y <= 0.0f && beside <= kShieldRadius + kReach;
    }
    const bool blocked = (meets && front) || under;
    static int lines = 0;
    if (lines < 4000) {
        ++lines;
        LOG("[vr] shield check: %s (the attack %.1f units across the shield's face from its centre, %.1f in front of it; "
            "its centre %.1f in front, moving %s; box %.0f x %.0f x %.0f; radius %.0f)",
            under ? "a light arrow under the shield: blocked (to the floor, the final battle)" : blocked ? "on the shield's front: blocked"
            : meets ? "on the shield but from behind: not blocked" : "missed the shield: not blocked",
            double(across), double(along), double(midAlong), intoFace ? "into the face" : speed > 0.01f ? "not into it" : "(no vector)",
            double(hi.x - lo.x), double(hi.y - lo.y), double(hi.z - lo.z), double(kShieldRadius));
    }
    return blocked ? 1 : 0;
}

// The new save's name (docs/VR_MENU.md, "The name of a new save"): the game asks the system keyboard for it (swkbd) on
// the title or file select, and the settings overlay's text prompt stands in for the GamePad's keyboard
// (overlay/text_entry.h: the name field, an on-screen keyboard in the game's name font, its OK key). In VR it showed on
// the desktop only and took the desktop's controllers: the headset showed the GamePad picture, and the VR controllers
// reached nothing (the game gets no input while the prompt shows). Now, while it asks there, the prompt shows on the
// headset's panel (vr_vulkan.cpp) and the controllers drive its keyboard: the left stick moves between keys, A types
// the key chosen (the OK key ends it), B deletes the last character, X space, Y shift, the grips change pages.
// (2026-11-07) Every prompt, not only the title's and file select's: in play (the settings page's rename, upstream
// v0.5.1, and the game's own keyboards) it showed on the desktop alone and the headset kept the game, frozen for input
bool name_entry_open() { return running() && text_entry::active(); }
namespace {
bool g_namePad = false;  // the controllers drive the name's keyboard
}
static void menu_pad(const xr::InputState& in, bool leftHanded, float* v);
// (each pass, game thread) the controllers to the name's keyboard while it shows; off again when it closes
static void name_entry_pass() {
    const bool on = name_entry_open() && !g_menuOpen.load();
    if (!on) {
        if (g_namePad) {
            g_namePad = false;
            overlay::set_vr_controller(nullptr);
            text_entry::set_vr(false);
            LOG("[vr] name entry: the keyboard closed; the controllers are the game's again");
        }
        return;
    }
    const Config c = config();
    xr::InputState in;
    if (!session().sync_input(display_time(), c.leftHanded, in)) return;
    float pad[input_map::kPadCount];
    menu_pad(in, c.leftHanded, pad);
    overlay::set_vr_controller(pad);
    if (!g_namePad) {
        g_namePad = true;
        text_entry::set_vr(true);
        LOG("[vr] name entry: the keyboard shows in the headset (left stick: keys, A: type, B: delete, OK: done)");
    }
}

// The headset's controllers as a gamepad for the menu, by their physical places (either handedness): the left stick
// and the right stick move between options; A confirms and B goes back (the right controller's buttons, as the game's
// A and B), X and Y as the game's; the grips change tabs (L / R); the triggers are ZL / ZR
static void menu_pad(const xr::InputState& in, bool leftHanded, float* v) {
    using namespace input_map;
    std::fill(v, v + kPadCount, 0.0f);
    auto bit = [&](Action a) { return (in.held & (1u << int(a))) != 0 ? 1.0f : 0.0f; };
    const Action rA = leftHanded ? Action::OffPrimary : Action::MainPrimary, rB = leftHanded ? Action::OffSecondary : Action::MainSecondary;
    const Action lX = leftHanded ? Action::MainPrimary : Action::OffPrimary, lY = leftHanded ? Action::MainSecondary : Action::OffSecondary;
    const Action lGrip = leftHanded ? Action::MainGrip : Action::OffGrip, rGrip = leftHanded ? Action::OffGrip : Action::MainGrip;
    const Action lTrig = leftHanded ? Action::MainTrigger : Action::OffTrigger, rTrig = leftHanded ? Action::OffTrigger : Action::MainTrigger;
    v[kPadLB] = bit(lGrip);
    v[kPadRB] = bit(rGrip);
    v[kPadLT] = bit(lTrig);
    v[kPadRT] = bit(rTrig);
    const float lx = in.hand[0].stickX, ly = in.hand[0].stickY, rx = in.hand[1].stickX, ry = in.hand[1].stickY;
    v[kPadLSUp] = std::max(0.0f, ly);
    v[kPadLSDown] = std::max(0.0f, -ly);
    v[kPadLSLeft] = std::max(0.0f, -lx);
    v[kPadLSRight] = std::max(0.0f, lx);
    // the right stick as the D-pad (one option a push)
    v[kPadDUp] = ry > 0.6f ? 1.0f : 0.0f;
    v[kPadDDown] = ry < -0.6f ? 1.0f : 0.0f;
    v[kPadDLeft] = rx < -0.6f ? 1.0f : 0.0f;
    v[kPadDRight] = rx > 0.6f ? 1.0f : 0.0f;
    // the menu's confirm / back / X / Y last (upstream's Menu confirm / back bindings, #858): bound to a shoulder, a
    // trigger, a stick direction or the D-pad, they join that input's value instead of being overwritten by it
    for (const auto& [action, from] : {std::pair{kA, rA}, std::pair{kB, rB}, std::pair{kX, lX}, std::pair{kY, lY}})
        v[menu_input(action)] = std::max(v[menu_input(action)], bit(from));
}

// Each pass, before the game's (interp.cpp, game thread): while the VR menu is open the pass only draws (the game
// paused: no logic, timers or input), the controllers drive the menu, and the left stick's click closes it. The
// menu closed another way (B at its top, its close button, Esc) ends the pause too.
bool menu_pause_pass() {
    // the headset taken off (vr.h headset_away): the game held, its picture kept as it was, until it is back
    if (vr::headset_away()) return true;
    name_entry_pass();
    if (g_menuRequest.exchange(false) && running() && !g_menuOpen.load()) {
        g_menuOpen = true;
        overlay::open_vr_settings();
        LOG("[vr] menu: opened by the left stick's click (the game paused)");
    }
    if (!g_menuOpen.load()) return false;
    if (!running() || !overlay::is_open()) {
        g_menuOpen = false;
        overlay::set_vr_controller(nullptr);
        LOG("[vr] menu: closed (the game runs again)");
        return false;
    }
    const Config c = config();
    xr::InputState in;
    if (!session().sync_input(display_time(), c.leftHanded, in)) return true;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        // the hands keep following the controllers (their poses); nothing of the game's input is used
        for (int h = 0; h < 2; ++h) g_input.hand[h] = in.hand[h];
        g_input.valid = in.valid;
    }
    float pad[input_map::kPadCount];
    menu_pad(in, c.leftHanded, pad);
    overlay::set_vr_controller(pad);
    const bool down = (in.held & (1u << int(c.leftHanded ? Action::MainStickClick : Action::OffStickClick))) != 0;
    const bool close = down && !g_menuClickHeld;
    g_menuClickHeld = down;
    if (close) {
        overlay::set_vr_controller(nullptr);
        overlay::set_open(false);
        g_menuOpen = false;
        LOG("[vr] menu: closed by the left stick's click (the game runs again)");
        return false;
    }
    return true;
}

bool bomb_in_hand() {
    const uint32_t link = g_link.link;
    return running() && link && g_link.valid && !g_thirdPerson.load() && first_person_play() && carried_bomb(link) != 0;
}
void arrow_kept(uint32_t arrow) {
    // the arrow drawn along the line (g_bowLine.arrow), also after the shot: Link's bow code marks it shot and lets go
    // of it (checkNextActionBowReady: mActorKeepEquip cleared) before its own step shoots it here (procWait); checked
    // as still kept, this never reached the shot, and it flew along the game's angles (reported in the headset)
    const uint32_t link = g_link.link;
    if (!arrow || !link || !g_link.valid || !running() || g_thirdPerson.load()) return;
    BowLine line;
    {
        std::lock_guard<std::mutex> lock(g_bowLineMutex);
        line = g_bowLine;
    }
    if (!line.valid || line.arrow != arrow || !finite(line.dir) || !finite(line.head)) return;
    // its angles as the game's own sets them from its matrix: shape_angle from the direction (x down positive, y the
    // heading), current.angle x = -shape_angle.x, y = shape_angle.y (arrowShooting flies along current.angle). Its place
    // stays the game's: moved to the nock, the shot's first collision line (from where it was) ran into the ground and
    // the arrows stuck there (reported in the headset)
    // let go before drawn back: it falls out of the hand (asked for in the headset: not shot to the ground). The game
    // shoots it along the bow as any arrow; from the next step arrow_fall_step sets its speed: a little forward, and
    // falling from rest
    bool drop = false;
    {
        std::lock_guard<std::mutex> lock(g_bowLineMutex);
        drop = g_bowDropArrow == arrow && ld32(link + kKeptEquipActor) != arrow;
        if (drop) g_bowDropArrow = 0;
    }
    if (drop) g_arrowFall = {arrow, 0, 0.0f, Vec3{line.dir.x, 0, line.dir.z}};
    const Vec3 dir = line.dir;
    const int16_t sx = radians_to_s16(-std::asin(std::clamp(dir.y, -1.0f, 1.0f)));
    const int16_t sy = radians_to_s16(std::atan2(line.dir.x, line.dir.z));
    // ... only slid sideways onto the laser's line (the laser comes out of this arrow, on the left hand): a few units at
    // most, so the shot flies along the laser itself
    const Vec3 at = ld_vec(arrow + kPos), nock = line.head - line.dir * kArrowLength;
    const Vec3 onLine = nock + line.dir * dot(at - nock, line.dir);
    if (finite(onLine) && length(onLine - at) < 15.0f) {
        stf32(arrow + kPos, onLine.x);
        stf32(arrow + kPos + 4, onLine.y);
        stf32(arrow + kPos + 8, onLine.z);
    }
    st16(arrow + kShapeAngleY - 2, uint16_t(sx));
    st16(arrow + kShapeAngleY, uint16_t(sy));
    st16(arrow + kHeading - 2, uint16_t(int16_t(-sx)));  // current.angle.x
    st16(arrow + kHeading, uint16_t(sy));                 // current.angle.y
    if (ld32(link + kKeptEquipActor) != arrow)  // (let go of: this is its shot)
        LOG("[vr] bow: arrow %08X %s (direction %.2f %.2f %.2f)", arrow,
            drop ? "dropped: let go before drawn back, it falls from the hand" : "shot along its laser", double(dir.x),
            double(dir.y), double(dir.z));
}
// The matrix the arrow keeps for its effect (+0x7CC), right after the game's own copy of its base (procWait 02053D60):
// the arrow as VR has it, from his hands as the arms were posed this step (link_arms), so it is right while he moves,
// on land and on a moving boat. Not the line last drawn: that is a step behind. The shot's step too: Link has let go of
// the arrow by then, so it is known by the line it was drawn along
void arrow_glow_base(uint32_t arrow) {
    g_arrowShot.arrow = 0;
    const uint32_t link = g_link.link;
    if (!arrow || !link || !g_link.valid || !running() || g_thirdPerson.load()) return;
    if (!keep_bow_hand(link) || !bow_in_hand(ld16(link + 0x69B0)) || !config().armIK) return;
    bool drawn;
    {
        std::lock_guard<std::mutex> lock(g_bowLineMutex);
        drawn = g_bowLine.valid && g_bowLine.arrow == arrow;
    }
    if (!drawn && ld32(link + kKeptEquipActor) != arrow) return;
    uint16_t n = 0;
    const uint32_t body = matrices_of(ld32(link + kBodyModel), n);
    if (!body || n <= 12) return;
    ArrowOnBow a;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_head.calibrated() || !g_bowRest.valid) return;
        const Joint hs = read_joint(body, kArmJoints[g_jointSet[0]][2]), hb = read_joint(body, kArmJoints[g_jointSet[1]][2]);
        if (!finite(hs.pos) || !finite(hb.pos)) return;
        // (before the first arrow is drawn its side is not chosen yet: the rest in the bow's middle, for that step)
        if (!arrow_on_bow(hs.pos, hb.pos, hb.rot, g_arrowRest.valid ? g_arrowRest.inHand : g_bowRest.inHand,
                          g_bowRest.axisInHand, kArrowLength - kHeadPastBow, a))
            return;
    }
    Joint j;
    j.rot = a.rot;
    j.pos = a.nock;
    matrix_from_joint(j, g_arrowShot.m);
    for (int i = 0; i < 12; ++i) stf32(arrow + kArrowKeptMtx + i * 4, g_arrowShot.m[i]);
    if (ld32(arrow + kArrowState) == 1) g_arrowShot.arrow = arrow;
}
// its first step of flight (procMove 02054118) copies the base once more, still at Link's game hand: the same again
void arrow_glow_shot(uint32_t arrow) {
    if (!arrow || g_arrowShot.arrow != arrow) return;
    g_arrowShot.arrow = 0;
    for (int i = 0; i < 12; ++i) stf32(arrow + kArrowKeptMtx + i * 4, g_arrowShot.m[i]);
}
// the effect placing itself (daArrow_Lighteff_c::set_mtx 02056F48): which model it is, for the passes
void arrow_glow_placed(uint32_t glow, uint32_t arrow) {
    g_arrowGlow = {};
    if (glow && arrow) g_arrowGlow = {glow, arrow, ld32(glow + kGlowModel)};
    // (a light arrow coming at Link: g_incomingArrow)
    const uint32_t link = g_link.link;
    if (!glow || !arrow || !link || arrow == ld32(link + kKeptEquipActor)) return;
    const Vec3 a = ld_vec(arrow + kPos), chest = ld_vec(link + kPos) + Vec3{0, 60.0f, 0};
    if (!finite(a) || !finite(chest)) return;
    const float d = length(a - chest);
    const uint64_t step = interp::logic_steps();
    IncomingArrow& in = g_incomingArrow;
    // (2026-12-09, the owner: the crouch from the arrow's first sight, not after two) shot (its state 1; 0 while on a
    // bow, Zelda's while she aims) and flying at him (its heading, from its angles as bow_aim reads them, within
    // kShotAtLinkCos of the way to his chest): the guard begins at once. The closing speed below still counts from the
    // next sight, should the state or the heading read otherwise
    constexpr float kShotAtLinkCos = 0.82f;  // (about 35 degrees)
    bool shotAtHim = false;
    if (ld32(arrow + kArrowState) == 1 && d > 1.0f) {
        const float ax = s16_to_radians(int16_t(ld16(arrow + kShapeAngleY - 2))),
                    ay = s16_to_radians(int16_t(ld16(arrow + kShapeAngleY)));
        const Vec3 heading{std::sin(ay) * std::cos(ax), -std::sin(ax), std::cos(ay) * std::cos(ax)};
        shotAtHim = finite(heading) && dot(heading, (chest - a) * (1.0f / d)) >= kShotAtLinkCos;
    }
    auto coming = [&](const char* why) {
        if (!in.closing || step > in.closing + kIncomingArrowHold)
            LOG("[vr] shield: a light arrow %08X coming at Link, %.0f units away (%s; not his own): a raised shield guards",
                arrow, double(d), why);
        in.closing = step;
    };
    if (in.arrow != arrow) {
        in = {arrow, step, d, 0, 0};
        if (shotAtHim && d < kIncomingArrowRange) coming("first seen: shot and flying at him");
        return;
    }
    if (step <= in.step) return;  // (another pass of the same step)
    const float perStep = (in.dist - d) / float(step - in.step);  // nearer by, a step
    if (perStep > 1.0f && perStep < kIncomingArrowSpeed && d < kIncomingArrowRange && in.slowLogged != arrow) {
        in.slowLogged = arrow;
        LOG("[vr] shield: a light arrow %08X nearing Link only %.1f units a step, %.0f units away (on a bow, not shot: "
            "a shot one moves about 250): no guard", arrow, double(perStep), double(d));
    }
    if ((perStep >= kIncomingArrowSpeed || (shotAtHim && perStep > 0.0f)) && d < kIncomingArrowRange) {
        in.slowLogged = 0;  // (the same actor is used again for her next arrow: its aim logged again)
        coming(perStep >= kIncomingArrowSpeed ? "closing fast" : "shot and flying at him");
    }
    in.step = step;
    in.dist = d;
}
// (2026-12-09, the owner: every deflected light arrow flies at Ganondorf) ShieldReflect sends the arrow at him only
// when the attention system is locked onto him (02053B90 LockonTruth, 02053BA4 the lock-on actor is the one found);
// otherwise along Link's facing plus his body's angle (+0x32A + 0x3D2, pitch +0x3D0), where in VR his facing follows
// the head: a good deflection missed unless the player looked straight at him. The locked-on way also aims its pitch at
// him, tells him of it (his +0xB0 set to 35), sets the arrow's timer (+0x724) and starts the effect (+0x728)
bool reflect_to_ganon(uint32_t arrow, uint32_t ganon) {
    if (!arrow || !ganon || !first_person_play()) return false;
    LOG("[vr] light arrow %08X reflected off the shield: sent at Ganondorf %08X (the game's locked-on way)", arrow, ganon);
    return true;
}
uint16_t reflect_yaw(uint32_t arrow, uint32_t link, uint32_t ganon, uint16_t gameYaw) {
    if (!link || !ganon) return gameYaw;
    const Vec3 from = ld_vec(link + kPos), to = ld_vec(ganon + kPos);
    const float dx = to.x - from.x, dz = to.z - from.z;
    if (!finite(from) || !finite(to) || dx * dx + dz * dz < 1.0f) return gameYaw;
    const uint16_t yaw = uint16_t(int16_t(std::lround(std::atan2(dx, dz) * (32768.0f / kPi))));
    LOG("[vr] light arrow %08X: heading %.0f degrees (Link's facing gave %.0f)", arrow,
        double(int16_t(yaw)) * 180.0 / 32768.0, double(int16_t(gameYaw)) * 180.0 / 32768.0);
    return yaw;
}
uint32_t parry_widen(uint32_t link, uint32_t saved[3]) {
    if (!link || !first_person_play()) return 0;
    const uint32_t e = ld32(link + kLockOnActor);
    if (!e) return 0;
    const float dis = float(ldf32(e + kBtMaxDis)), start = float(ldf32(e + kBtStartFrame)), end = float(ldf32(e + kBtEndFrame));
    if (!std::isfinite(dis) || !std::isfinite(start) || !std::isfinite(end) || !(end > start)) return 0;
    saved[0] = ld32(e + kBtMaxDis);
    saved[1] = ld32(e + kBtStartFrame);
    saved[2] = ld32(e + kBtEndFrame);
    stf32(e + kBtMaxDis, dis * kParryReach);
    stf32(e + kBtStartFrame, start - kParryEarly);
    stf32(e + kBtEndFrame, end + kParryLate);
    return e;
}
void parry_unwiden(uint32_t enemy, const uint32_t saved[3]) {
    st32(enemy + kBtMaxDis, saved[0]);
    st32(enemy + kBtStartFrame, saved[1]);
    st32(enemy + kBtEndFrame, saved[2]);
}
// (2026-11-09, asked for: the game completes the attack on its own) the finishing cut no longer waits for a swing
constexpr bool kParryAutoCut = false;  // (false again since 2026-11-10, asked for: "after A is pressed then allow the player follow and execute the attack")
bool hands_layer_view(bool force) { return (force || vr::hands_layer_on()) && first_person_play(); }
// (asked for, 2026-11-14: "when we do vertical slice in VR 1st person, turn off the sword trail ... keep the sounds on";
// then "vertical slash / vertical swing (up to down)": any downward swing, locked on or not) its trail not drawn for
// about 1.3 s after the swing
// (the slash and the trail's fade); only its drawing is left out, its sounds and the attack are the game's
bool sword_trail_hidden() {
    if (!g_trailHiddenFrom || !first_person_play()) return false;
    const uint64_t s = interp::logic_steps(), from = g_trailHiddenFrom - 1;
    return s >= from && s - from < 40;
}
// (diagnostics, docs/VR_HANDS_LAYER_PLAN.md: the body shown with the hands layer on) Link's body model, for the UBO
// update's log in interp.cpp; 0: none
uint32_t link_body_model() {
    const uint32_t link = g_link.link;
    return link && g_link.valid ? ld32(link + kBodyModel) : 0u;
}
bool parry_cut_wait() {
    if (kParryAutoCut) return false;  // (the game's own cut, at once)
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!first_person_play() || !g_parry.inMove) return false;
    const uint64_t step = interp::logic_steps();
    // a full swing made in the move (not the one that began it, two steps before at the latest)
    const bool swung = g_parry.lastSwing > g_parry.moveStep + 2;
    const bool timedOut = step > g_parry.moveStep + kParryCutWait;
    if (swung || timedOut) {
        if (g_parry.waitLogged)
            LOG("[vr] parry: the finishing cut (%s)", swung ? "your swing" : "no swing in time: the game's own");
        g_parry.waitLogged = false;
        return false;
    }
    if (!g_parry.waitLogged) LOG("[vr] parry: the finishing cut waits for your swing");
    g_parry.waitLogged = true;
    return true;
}
bool keep_bow_hand(uint32_t link) {
    return running() && link && !g_thirdPerson.load() && aspect::gameplay_camera() &&
           bow_aim_proc(ld32(link + kCurProc));  // (the land's 0x94 and the boat's 0x8D: the game hides it in both)
}
bool aim_body_straight(uint32_t link) {
    return running() && link && !g_thirdPerson.load() && aspect::gameplay_camera() &&
           mods::camera_mouse::aiming_item(ld32(link + kCurProc));
}
// dCamera_c::CalcSubjectAngle (02506964) gives the first-person camera's pitch and yaw from the sticks: the yaw is
// Link's (work m3BA) plus yawMax x the yaw input (m384), the pitch pitchMax x the pitch input (m388), both inputs held
// in -1..1. Aiming items (bow, hookshot, boomerang, grappling hook: mods::camera_mouse::aiming_item) shoot along that
// camera's view, so the game's own sight (its target point and lock), projectiles and checks follow from it.
constexpr uint32_t kCamWork = 0x37C, kCamYawInput = kCamWork + 0x0C, kCamPitchInput = kCamWork + 0x10,
                   kCamLinkYaw = kCamWork + 0x42, kCamViewCenter = 0x3C + 0x08, kCamViewEye = 0x3C + 0x14;
void subject_angle(uint32_t cam, uint32_t pitchAddr, uint32_t yawAddr) {
    static const bool trace = [] { const char* e = std::getenv("WWHD_VR_TRACE_AIM"); return e && *e == '1'; }();
    if (!cam || !pitchAddr || !yawAddr) return;
    const uint32_t link = g_link.link;
    const uint32_t proc = link ? ld32(link + kCurProc) : 0;
    if (trace) {
        static uint64_t last = ~0ull;
        const uint64_t step = interp::logic_steps();
        if (step != last && step % 10 == 0) {
            last = step;
            const Vec3 center = ld_vec(cam + kCamViewCenter), eye = ld_vec(cam + kCamViewEye);
            const Vec3 d = eye - center;
            LOG("[vr] aim trace: proc %X pitch %d yaw %d (Link %d), inputs %.3f %.3f; center->eye yaw %d pitch %d",
                proc, int(int16_t(ld16(pitchAddr))), int(int16_t(ld16(yawAddr))), int(int16_t(ld16(cam + kCamLinkYaw))),
                double(ldf32(cam + kCamYawInput)), double(ldf32(cam + kCamPitchInput)),
                int(radians_to_s16(std::atan2(d.x, d.z))), int(radians_to_s16(std::atan2(d.y, std::sqrt(d.x * d.x + d.z * d.z)))));
        }
    }
    if (!running() || !link || !mods::camera_mouse::aiming_item(proc) || g_thirdPerson.load()) return;  // third person:
                                                                                                         // the sticks aim
    // the game's own pitch limit for this item: its result over its pitch input (measured 12743 for the hookshot)
    static int pitchLimit = 12743;
    const float pitchInput = float(ldf32(cam + kCamPitchInput));
    const int gamePitch = int16_t(ld16(pitchAddr));
    if (std::fabs(pitchInput) > 0.2f && std::isfinite(pitchInput))
        pitchLimit = std::clamp(int(std::lround(std::fabs(gamePitch / pitchInput))), 0x800, 0x3F00);
    std::lock_guard<std::mutex> lock(g_mutex);
    const Config c = config();
    // the hand aiming the item (vr_sword.h off_hand_item, fixed_item_side; the bow: the arrow's, the left)
    const uint16_t aimItem = aimed_item(proc, ld16(link + 0x69B0));  // (vr_sword.h: the boat's boomerang in flight too)
    const int d = bow_in_hand(aimItem) ? 0 : aim_side(c, aimItem);
    if (!g_input.valid || !g_input.hand[d].active) return;  // not tracked: the game's (stick) aim
    Vec3 bowFrom, bowDir;
    const bool bow = bow_in_hand(ld16(link + 0x69B0)) && bow_aim(bowFrom, bowDir);  // the bow: from its arrow
    Vec3 point = to_game_dir(g_map, bow ? bowDir : rotate(g_input.hand[d].aim.orientation, {0, 0, -1}));
    // the hookshot: along its barrel as drawn (hook_laser_drawn: the laser's line), so it fires the laser's way
    if (aimItem == kItemHookshot && g_hookBarrel.valid && finite(g_hookBarrel.dir) &&
        std::chrono::steady_clock::now() - g_hookBarrel.at < std::chrono::milliseconds(100))
        point = g_hookBarrel.dir;
    int16_t pitch = 0, yaw = 0;
    if (aimItem == 0x25 && proc == 0x76) {  // the grappling hook on land: up to 85 degrees, the yaw steady near vertical (vr_camera.h)
        static GrappleAim grapple;
        static uint64_t last = 0;
        const uint64_t now = interp::logic_steps();
        if (now > last + 2) grapple = {};  // (taken out again: no yaw kept from the last time)
        last = now;
        if (!grapple_aim(point, grapple, pitch, yaw)) return;
    } else if (!pointing_aim(point, pitchLimit, pitch, yaw)) return;
    st16(pitchAddr, uint16_t(pitch));
    st16(yawAddr, uint16_t(yaw));
    // the game's own aim state follows (its inputs as the stick would have left them), so leaving the item or losing
    // tracking carries on from here instead of snapping back
    stf32(cam + kCamPitchInput, std::clamp(float(pitch) / float(pitchLimit), -1.0f, 1.0f));
    stf32(cam + kCamYawInput, 0.0f);
    // (once for each aiming procedure in a row: the boat's 0x8B to 0x8D show apart from the land's; it had logged only
    // the first of the session, the telescope's, so a player's log could not tell whether the boat's items were
    // pointed, 2026-11-06)
    static uint32_t loggedProc = 0;
    if (proc != loggedProc) {
        loggedProc = proc;
        LOG("[vr] aiming by pointing: proc %X, the %s hand (pitch limit %d)%s", proc, d ? "right" : "left", pitchLimit,
            (ld32(play() + kPlayPlayerStatus0) & kShipRide) ? " (on the boat)" : "");
    }
}

// ---- the aiming laser (docs/VR_AIMING.md, vr_laser.h)
// Link's sight (daPy_sightPacket_c at +0x58E8): shown (+4), locked (+5: the game takes what it aims at: a hookshot
// target, a grappling point, the boomerang's or the bow's target), and its point (+8) where the aim lands
constexpr uint32_t kSight = 0x58E8, kSightDraw = kSight + 4, kSightLock = kSight + 5, kSightPos = kSight + 8;
// how far ahead of the controller's aim pose each item's line starts (metres): the hookshot's nozzle, the bow's grip,
// the boomerang's and the grappling hook's front, as the game draws them in the sword hand
float laser_muzzle(uint16_t item) {
    switch (item) {
    case 0x2F: return 0.14f;                         // hookshot
    case 0x27: case 0x35: case 0x36: return 0.04f;  // the Hero's Bow (with fire and ice arrows, with light arrows)
    case 0x2D: return 0.08f;                         // boomerang
    case 0x25: return 0.06f;                         // grappling hook
    default: return 0.06f;
    }
}
constexpr float kLaserMissMetres = 15.0f;
constexpr float kLaserMinMetres = 1.0f;
constexpr float kSightHoldSeconds = 0.5f;  // the game's sight kept for the laser this long after it stops being drawn  // a sight point nearer ahead than this: drawn as a miss (a laser that short is not seen)  // the line's length when the game's sight is not shown (nothing aimed at)
void update_laser(const Config& c, const xr::Views* head) {
    // the God Hands' palm ray in the Free Roam Camera (god_hands_boat: set each frame while they are on)
    {
        const int idx = g_ghRayIdx.load(std::memory_order_acquire);
        const LaserView rv = g_ghRayBuf[idx], rv2 = g_ghRay2Buf[idx];
        const bool fresh = g_ghOn.load() && (g_freeRoamView.load() || g_thirdPerson.load()) && rv.visible &&
                           gh_now_ns() - g_ghRayAtNs.load(std::memory_order_acquire) < 200000000LL;
        static bool second = false;  // (the second ray shown: cleared once it isn't)
        if (fresh && running() && !gfx::display_gamepad_menu_open()) {
            g_laserLast = rv;
            set_laser(rv);
            set_laser2(rv2);
            second = rv2.visible;
            return;
        }
        if (second) {
            set_laser2({});
            second = false;
        }
    }
    // (vr.swordPushDebug) the blade's deepest contact: its applied force on the second beam, the contact point's velocity
    // against the enemy on the first while it is not aiming (below)
    LaserView pushVel;
    {
        static bool debugOn = false;
        LaserView dv;
        if (blade_push_debug(dv, pushVel)) {
            if (head) dv.eye = head->head.position, pushVel.eye = head->head.position;
            set_laser2(dv);
            debugOn = true;
        } else if (debugOn) {
            set_laser2({});
            debugOn = false;
        }
    }
    LaserView v;
    const uint32_t l = g_link.link;
    // from the hand that aims the item (the bow: the arrow's, the left)
    // (the item its procedure aims, vr_sword.h aimed_item: the boat's boomerang keeps its hand while it flies)
    const uint16_t laserItem = l ? aimed_item(ld32(l + kCurProc), ld16(l + 0x69B0)) : 0;
    const int d = l ? (bow_in_hand(laserItem) ? 0 : aim_side(c, laserItem)) : dominant_side(c);
    // (the boat's boomerang: shown while it is held, hidden from its release until it is caught, vr_sail_view.h
    // boat_boomerang_flying; asked for, 2026-11-06: "it needs to be there already and disappear when it's released")
    const bool on = c.aimLaser && running() && head && head->valid && l && g_link.valid && g_input.valid &&
                    !g_thirdPerson.load() && mods::camera_mouse::aiming_item(ld32(l + kCurProc)) &&
                    !boat_boomerang_flying(ld32(l + kCurProc), ld16(l + 0x69B0)) &&
                    !gfx::display_gamepad_menu_open() && g_input.hand[d].active;
    // the boat's boomerang held: the hand's own line, never drawn to the game's sight. Its sight is far (48 m in the
    // headset's logs) and the laser drawn to it was not seen while held, where the hand's 15 m line was (2026-11-06)
    const bool handLineOnly = l && ld32(l + kCurProc) == kProcShipBoomerang;
    // the bow's: only with its arrow (spawned with it), from the arrow's middle along it
    Vec3 bowFrom, bowDir;
    bool onArrow = false;
    const bool isBow = on && bow_in_hand(ld16(l + 0x69B0));
    const bool bow = isBow && bow_aim(bowFrom, bowDir, &onArrow) && onArrow;
    if (on && (!isBow || bow)) {
        const xr::HandState& hand = g_input.hand[d];
        const Vec3 fwd = bow ? bowDir : rotate(hand.aim.orientation, {0, 0, -1});
        v.from = bow ? bowFrom : hand.aim.position + fwd * laser_muzzle(ld16(l + 0x69B0 /* mEquipItem */));
        // (2026-11-15) the hookshot: its start where the hookshot is drawn. Link's hand is drawn at the controller's offset
        // from the head times k, his arm over yours (link_arms: eye_wrist_target, lag.k), so the hookshot in it is nearer
        // the head than the controller; the laser started at the controller itself, ahead of the hookshot and off it
        // (the player: "it didnt look like the laser was coming out of the hookshot"). The same scale about the head
        // puts its start on the drawn hookshot; its direction stays the controller's aim (the game's aim: unchanged)
        if (!bow && ld16(l + 0x69B0) == kItemHookshot && g_lag[d].valid && std::isfinite(g_lag[d].k) &&
            g_lag[d].k > 0.2f && g_lag[d].k < 1.5f) {
            const Vec3 scaled = head->head.position + (v.from - head->head.position) * g_lag[d].k;
            static int n = 0;
            static double gap = 0;
            static auto since = std::chrono::steady_clock::now();
            ++n;
            gap += double(length(v.from - scaled));
            if (std::chrono::steady_clock::now() - since > std::chrono::seconds(10)) {
                LOG("[vr] hookshot laser (10 s): started where the hookshot is drawn (Link's arm over yours k %.2f), %.0f mm "
                    "nearer the head than the controller on average, %d settings", double(g_lag[d].k), 1000.0 * gap / n, n);
                n = 0;
                gap = 0;
                since = std::chrono::steady_clock::now();
            }
            v.from = scaled;
        }
        v.eye = (head->eye[0].pose.position + head->eye[1].pose.position) * 0.5f;
        bool hit = false;
        // the game's sight, held for kSightHoldSeconds while it blinks off: the boat's boomerang draws it only on the
        // steps Link's body has caught up with the aim (procShipBoomerang: setBodyAngleToCamera), so it went on and off
        // several times a second while the hand moved, and the laser jumped between the sight and the miss line with its
        // dot: "the laser keeps disappearing", where the hookshot's sight, drawn every step, held still (2026-11-06)
        static Vec3 heldSight{};
        static uint16_t heldSightItem = 0;
        static auto heldSightAt = std::chrono::steady_clock::time_point{};
        static bool heldSightLock = false;
        const auto nowSight = std::chrono::steady_clock::now();
        const bool sightDrawn = ld8(l + kSightDraw) != 0;
        if (sightDrawn) {
            heldSight = ld_vec(l + kSightPos);
            heldSightItem = laserItem;
            heldSightAt = nowSight;
            heldSightLock = ld8(l + kSightLock) != 0;
        }
        const bool sightHeld = !sightDrawn && heldSightItem == laserItem &&
                               std::chrono::duration<float>(nowSight - heldSightAt).count() < kSightHoldSeconds;
        if ((sightDrawn || sightHeld) && !handLineOnly) {
            const Vec3 at = to_xr_point(g_map, heldSight);
            const Vec3 to = at - v.from;
            // (a sight point at the hand or behind it is no aim: the miss line instead. With the boomerang held on the
            // boat the laser was not seen, though shown: 2026-11-06. kLaserMinMetres)
            if (finite(at) && dot(to, fwd) > kLaserMinMetres && length(to) < 300.0f) {
                v.to = at;
                v.valid = sightDrawn ? ld8(l + kSightLock) != 0 : heldSightLock;
                hit = true;
            }
        }
        if (!hit) v.to = v.from + fwd * kLaserMissMetres;
        g_laserAim = {hit, v.valid, heldSight};
        v.visible = finite(v.from) && finite(v.to) && finite(v.eye);
        // (diagnostics) every 2 s while shown: what the line is drawn to, and the game's sight
        {
            static auto lastLaserLog = std::chrono::steady_clock::time_point{};
            const auto now = std::chrono::steady_clock::now();
            if (v.visible && now - lastLaserLog > std::chrono::seconds(2)) {
                lastLaserLog = now;
                const Vec3 sightAt = to_xr_point(g_map, ld_vec(l + kSightPos));
                LOG("[vr] aiming laser: item 0x%X, action 0x%X, the %s hand, %.2f m long (%s); the game's sight %s, %.2f m "
                    "from the hand, %.2f m ahead of it", unsigned(laserItem), unsigned(ld32(l + kCurProc)),
                    d ? "right" : "left", double(length(v.to - v.from)), hit ? "to the sight" : "the miss line",
                    ld8(l + kSightDraw) ? "drawn" : "not drawn", double(length(sightAt - v.from)),
                    double(dot(sightAt - v.from, fwd)));
            }
        }
    }
    // (diagnostics) how often the game's sight went off and on while the laser was shown: once each 10 s
    {
        static bool sightWas = false;
        static int blinks = 0;
        static auto since = std::chrono::steady_clock::now();
        const bool sightNow = v.visible && l && ld8(l + kSightDraw) != 0;
        if (v.visible && sightNow != sightWas) ++blinks;
        sightWas = sightNow;
        if (std::chrono::steady_clock::now() - since > std::chrono::seconds(10)) {
            if (blinks) LOG("[vr] aiming laser: the game's sight went on or off %d times in 10 s (held %.1f s for the laser)",
                            blinks, double(kSightHoldSeconds));
            blinks = 0;
            since = std::chrono::steady_clock::now();
        }
    }
    // (proof the laser moves every frame, every 10 s while shown: how often it was set and by which caller, and how far
    // its start moved between settings, on average and at most: at 30 Hz the start jumped 3 frames' movement at a time)
    {
        static int setTimes = 0, fromPass = 0;
        static double moved = 0, movedMax = 0;
        static Vec3 lastFrom{};
        static bool haveLast = false;
        static auto since = std::chrono::steady_clock::now();
        if (v.visible) {
            ++setTimes;
            if (std::chrono::steady_clock::now() - g_laserPassAt < std::chrono::milliseconds(2)) ++fromPass;
            if (haveLast) {
                const double m = double(length(v.from - lastFrom));
                moved += m;
                movedMax = std::max(movedMax, m);
            }
            lastFrom = v.from;
            haveLast = true;
        } else {
            haveLast = false;
        }
        if (std::chrono::steady_clock::now() - since > std::chrono::seconds(10)) {
            if (setTimes)
                LOG("[vr] aiming laser (10 s): set %d times (%d by the frame passes), its start moved %.1f mm between "
                    "settings on average, %.1f mm at most", setTimes, fromPass,
                    1000.0 * moved / std::max(1, setTimes - 1), 1000.0 * movedMax);
            setTimes = fromPass = 0;
            moved = movedMax = 0;
            since = std::chrono::steady_clock::now();
        }
    }
    static bool shown = false;
    if (v.visible != shown) {
        shown = v.visible;
        LOG("[vr] aiming laser %s", shown ? "shown" : "hidden");
    }
    g_laserLast = v;
    // (the hookshot drawn in the last 100 ms: published by hook_laser_drawn, once a pass from its muzzle. Published here
    // too, the render thread could take this line between the two in a pass, and the start would flicker between them)
    const bool hookDrawn = v.visible && l && ld16(l + 0x69B0) == kItemHookshot && g_hookBarrel.valid &&
                           std::chrono::steady_clock::now() - g_hookBarrel.at < std::chrono::milliseconds(100);
    if (!v.visible && pushVel.visible) {
        set_laser(pushVel);  // (the blade's push debug: the aiming laser is not in use)
        return;
    }
    if (!hookDrawn) set_laser(v);
}
// each pass, the hookshot drawn: the laser from its muzzle along its barrel, both as drawn (kHookMuzzleX), to the depth
// of the game's sight (its dot there; 15 m when nothing is aimed at). The game's aim follows the same barrel
// (g_hookBarrel, aim_by_pointing), so the hook flies the laser's way. Before: from the controller (then the controller
// scaled by Link's arm), along the controller's aim, to the sight: ahead of the hookshot and off it (the player: "the
// laser must come out of the point of the hookshot and be parallel to it coming out and point to the direction its
// firing"). The drawn model is the game's, moved rigidly with the hand (frame_correct_pose), and the hand is held rigidly
// to its controller: nothing in it follows the game's aim, so the aim following it cannot feed back. A muzzle more than
// kHookPointMax from the arm-scaled start is not taken (logged)
constexpr float kHookPointMax = 0.30f;  // metres
void hook_laser_drawn(Vec3 muzzleGame, Vec3 barrelGame) {
    const Vec3 barrel = normalize(barrelGame);
    // (anything that stops it below: the line update_laser left unpublished goes out as it is)
    auto keep = [] { if (g_laserLast.visible) set_laser(g_laserLast); };
    if (!finite(muzzleGame) || !finite(barrel)) return keep();
    g_hookBarrel = {true, barrel, std::chrono::steady_clock::now()};
    LaserView v = g_laserLast;
    if (!v.visible || !g_link.link || ld16(g_link.link + 0x69B0) != kItemHookshot) return;
    const Vec3 from = to_xr_point(g_map, muzzleGame);
    const Vec3 dir = normalize(rotate(conjugate(game_rotation(g_map)), barrel));
    if (!finite(from) || !finite(dir)) return keep();
    const double gap = double(length(from - v.from));
    const Vec3 oldDir = normalize(v.to - v.from);
    const double angle = std::acos(std::clamp(double(dot(oldDir, dir)), -1.0, 1.0)) * 180.0 / kPi;
    const bool ok = gap < kHookPointMax;
    // (proof, every 10 s while shown: passes drawn from the muzzle, how far it was from the arm-scaled start, and the
    // barrel's angle to the controller's aim, the line the laser had)
    static int used = 0, refused = 0;
    static double gapSum = 0, gapMax = 0, angSum = 0, angMax = 0;
    static auto since = std::chrono::steady_clock::now();
    if (ok) {
        ++used;
        gapSum += gap, gapMax = std::max(gapMax, gap);
        if (std::isfinite(angle)) angSum += angle, angMax = std::max(angMax, angle);
    } else {
        ++refused;
        set_laser(v);  // (the arm-scaled line update_laser left unpublished)
    }
    if (std::chrono::steady_clock::now() - since > std::chrono::seconds(10)) {
        if (used || refused)
            LOG("[vr] hookshot laser (10 s): from the muzzle along the barrel %d passes (%d refused, over %.0f mm); the muzzle "
                "%.0f mm from the arm-scaled start on average (%.0f at most); the barrel %.1f degrees from the controller's "
                "aim on average (%.1f at most)", used, refused, 1000.0 * kHookPointMax, used ? 1000.0 * gapSum / used : 0.0,
                1000.0 * gapMax, used ? angSum / used : 0.0, angMax);
        used = refused = 0;
        gapSum = gapMax = angSum = angMax = 0;
        since = std::chrono::steady_clock::now();
    }
    if (!ok) return;
    float len = kLaserMissMetres;
    bool valid = false;
    if (g_laserAim.hit) {
        const float along = dot(to_xr_point(g_map, g_laserAim.sightGame) - from, dir);
        if (std::isfinite(along) && along > kLaserMinMetres && along < 300.0f) {
            len = along;
            valid = g_laserAim.valid;
        }
    }
    v.from = from;
    v.to = from + dir * len;
    v.valid = valid;
    set_laser(v);
}

// ---- the game's HUD in third-person play (docs/VR_HUD.md)
// The HUD keeps its place at the picture's edges (aspect.cpp); in VR the picture spans the headset's whole field, so
// those edges are outside what the lenses show (reported in the headset: the HUD was not in view). In normal play,
// first and third person, the edge HUD is drawn vr.hudInset of the way out instead (in first person the hearts are on
// the arm), at vr.hudSize of its size (in the headset it looked too large at the game's size). Events, menus and the
// telescope: unchanged.
bool third_person_view() { return g_thirdPerson.load(); }
bool boat_view() { return g_boatView.load(); }
bool link_hidden() {
    return running() && (g_ghLinkHidden.load() ||
                         free_roam_hides_link(g_freeRoamView.load() ? ViewMode::FreeRoam : ViewMode::FirstPerson, aspect::gameplay_camera()));
}
bool conducting_view() { return running() && conducting(); }
// (the VR UI's overlay rule, vr_ui.h: the Picto Boxes' viewfinder overlay, with N_Mode_00 in its N_All_00 as the
// telescope's has, is shown while one is aimed, as the telescope's while looking through it)
bool telescope_looking() { return subject_zoom_view(); }

void hud_inset_size(float& inset, float& size) {
    const Config c = config();
    inset = c.hudInset;
    size = c.hudSize;
}
bool hud_layout(float& inset, float& size) {
    inset = size = 1;
    if (!running() || !aspect::gameplay_camera() || subject_zoom_view() || gfx::display_gamepad_menu_open()) return false;
    const Config c = config();
    inset = c.hudInset;
    size = c.hudSize;
    static float loggedInset = -1, loggedSize = -1;
    if (inset != loggedInset || size != loggedSize) {
        loggedInset = inset;
        loggedSize = size;
        LOG("[vr] HUD: drawn %.0f%% of the way to the view's edges at %.0f%% of its size", double(inset * 100.0f),
            double(size * 100.0f));
    }
    return true;
}

// test aid (no headset needed): WWHD_VR_TEST_BODY=step:degrees[:step2:degrees2...] turns a simulated head that many
// degrees from Link's facing at each logic step given; the same BodyFollow and the same write as in VR turn Link while
// he stands, logging his heading and action every 10 steps for 3 s after each turn (docs/VR_BODY_FOLLOW.md, "Tests")
void test_body_follow(uint32_t link) {
    static const char* spec = std::getenv("WWHD_VR_TEST_BODY");
    if (!spec || !link) return;
    struct Turn { unsigned long long step; float degrees; };
    static std::vector<Turn> turns = [] {
        std::vector<Turn> v;
        const char* e = spec;
        unsigned long long st;
        float d;
        int n = 0;
        while (std::sscanf(e, "%llu:%f%n", &st, &d, &n) == 2) {
            v.push_back({st, d});
            e += n;
            if (*e != ':') break;
            ++e;
        }
        return v;
    }();
    static BodyFollow body;
    static float head = 0;
    static bool seeded = false;
    static size_t next = 0;
    static uint64_t logUntil = 0;
    const uint64_t step = interp::logic_steps();
    const float heading = s16_to_radians(int16_t(ld16(link + kHeading)));
    const uint32_t proc = ld32(link + kCurProc);
    if (!seeded) {
        body.set(heading);
        head = heading;
        seeded = true;
    }
    if (next < turns.size() && step >= turns[next].step) {
        head = wrap_radians(head + turns[next].degrees * kPi / 180.0f);
        LOG("[vr] body test: step %llu: the head turns %+.0f degrees (Link's action %u)", (unsigned long long)step,
            double(turns[next].degrees), proc);
        ++next;
        logUntil = step + 90;
    }
    if (next == 0) {  // before the first turn the simulated head looks his way (a save loads, he settles)
        body.set(heading);
        head = heading;
    } else if (!body_follow_proc(proc)) {
        body.set(heading);  // the game turns him
    } else {
        body.update(head, kStepSeconds, config().bodyFollowDegrees * kPi / 180.0f);
        set_link_facing(link, radians_to_s16(body.yaw));
    }
    if (step <= logUntil && step % 10 == 0)
        LOG("[vr] body test: step %llu: Link faces %.1f degrees (the head %.1f, %s), action %u", (unsigned long long)step,
            double(heading * 180.0f / kPi), double(head * 180.0f / kPi), body.following ? "following" : "settled", proc);
}

// The body under the head (g_room): before Link's logic, your head's horizontal movement since the last step moves him
// by the same amount, so his body stays under the view. Only where that is sensible: first-person normal play
// (first_person_play: not third person, events, cutscenes, menus or the first-person item view), the view calibrated,
// the head tracked, and Link standing or walking on the ground (daPyProc_WAIT_e 4, FREE_WAIT_e 5, MOVE_e 6). Not while
// he crawls or crouches, climbs, hangs, swims, is on a ladder or the boat, is locked on, attacks, uses an item or is
// in the air: there the game places him, and the view is held within vr.maxHeadOffset of him as before. Written to his
// position before his logic, so his own collision (walls, ground) takes it as any move of his: he does not pass
// through walls; against one the origin still takes the whole move, and the view stays at his body. At most
// kRoomStepMetres a step: faster than walking, so it only shows as a glide when he catches up after one of those
// (crawling, climbing) or after a stall
constexpr float kRoomStepMetres = 0.08f;  // (2.4 m/s at 30 steps a second)

// ---- walls (VR fork, docs/VR_CONTROLS.md, "Leaning into walls"): the game's own line check (cBgS::LineCross, as its
// actors check sight lines) from Link's eyes towards where the head's lean puts the view, once a step before his
// logic. The room-scale move goes only as far as is free, so the tracking origin moves by what he takes (it took the
// whole move before: against a wall the view stayed at his body while the head went on, and the world slid with the
// head); and the view's lean is held that far short of the wall (HeadController::wall_lean), so leaning into one does not put the
// eyes through it. Without the game's functions in this build nothing is checked, as before.
const uint32_t kLineCross = GC_OPTIONAL(0x02008860);  // cBgS::LineCross(bgs, linChk): true on a hit
const uint32_t kLinChkCt = GC_OPTIONAL(0x02008FEC);   // cBgS_LinChk::ct (the base of dBgS_LinChk)
const uint32_t kLinChkSet = GC_OPTIONAL(0x024F1AFC);  // dBgS_LinChk::Set(chk, start, end, actor)
const uint32_t kLinChkDt = GC_OPTIONAL(0x02008B4C);   // cBgS_LinChk::~cBgS_LinChk(chk, 0)
constexpr uint32_t kPlayBgS = 0x12A0;                 // dComIfG_play_c::mBgS (from dComIfG_getGameInfo)
constexpr uint32_t kLinChkBytes = 0x6C, kLinChkEnd = 0x24 + 0xC;  // mLin.mEnd: the hit point after a hit
constexpr float kWallMargin = 6.0f;   // game units the eyes stay from a wall: the near plane (3) and the eyes' spacing (3)
// the free distance (game units) from `from` along `to - from`, or -1: nothing in the way, or no check in this build.
// dBgS_LinChk built as the game's actors build theirs on the stack (d_a_bb.h dBgS_LinChk_ct/_dt, that unit's
// vtables), in memory of its own; the guest's registers are put back after
bool line_hit(Cpu* cpu, uint32_t link, Vec3 from, Vec3 to, Vec3& at);
float free_distance(Cpu* cpu, uint32_t link, Vec3 from, Vec3 to) {
    Vec3 at;
    if (!line_hit(cpu, link, from, to, at)) return -1;
    return length(Vec3{at.x - from.x, 0, at.z - from.z});
}
// (2026-12-06, a player's video: in the Wind Temple's tower, first person, a hookshot to a wall target put Link outside
// the wall, where he fell and voided out, twice; the log had no place of his during a pull) each step of a pull
// (HOOKSHOT_MOVE 0x84, HOOKSHOT_FLY 0x85) and 1.5 s after: where Link was before and after his logic, what moved him
// between steps (outside his logic), where the hook is, and the game's own line check across his move at his waist:
// the step he crosses a wall and what moved him then. At most 3000 lines a run
// Spring diagnostic (2026-12-06, a player's video, "Look Up no Spring": on a Wind Temple spring in first person, the
// Iron Boots taken off while looking straight up, Link was not launched until the view came back level). The spring
// (daObjJump mode_l_u, HD 02366B04) sets Link's daPyFlg1_FORCE_VOMIT_JUMP (mNoResetFlg1 +0x3BC, bit 0x10) only if he
// rides it as it springs up, and his step acts on it only in an action that calls checkNextMode (023F1524); it is
// cleared at his step's end. Neither the spring nor that check reads the camera, so what looking up changes is on
// his side: this logs, per step, for 10 s after each change of mNoResetFlg0 (+0x3B8: the Iron Boots' flag is one of
// its bits) and around the force flag: his action before and after his step, the flags, his height, the head's pitch,
// and how far VR moved him that step (the room-scale walk and the turn about his eyes, set_link_xz)
constexpr uint32_t kNoResetFlg0 = 0x3B8, kNoResetFlg1 = 0x3BC, kForceVomitJump = 0x10;
struct SpringDiag {
    uint32_t flg0 = 0, procBefore = 0, flg1Before = 0;
    bool seeded = false, logBefore = false;
    uint64_t tailUntil = 0;
    int lines = 0;
    float yBefore = 0;
} g_springDiag;
float head_pitch_degrees() {  // g_mutex held
    xr::Views v;
    if (!game_views(display_time(), v)) return NAN;
    const Vec3 f = rotate(v.head.orientation, Vec3{0, 0, -1});
    return std::asin(std::clamp(f.y, -1.0f, 1.0f)) * 180.0f / kPi;
}
void spring_diag_before(uint32_t link) {  // g_mutex held, after VR's moves of him, before his logic
    SpringDiag& d = g_springDiag;
    // (the Wind Temple only, stage "kaze", where the springs are: elsewhere the flags change in ordinary play and the
    // first test run spent all its lines on Windfall and the sea before reaching a spring)
    const char* st = stage_name();
    if (!st || std::strncmp(st, "kaze", 4) != 0) {
        d.logBefore = false;
        return;
    }
    const uint32_t flg0 = ld32(link + kNoResetFlg0), flg1 = ld32(link + kNoResetFlg1), proc = ld32(link + kCurProc);
    const uint64_t step = interp::logic_steps();
    if (!d.seeded) d.seeded = true, d.flg0 = flg0;
    const uint32_t changed = flg0 ^ d.flg0;
    d.flg0 = flg0;
    if (changed) d.tailUntil = step + 300;
    d.procBefore = proc, d.flg1Before = flg1, d.yBefore = float(ldf32(link + kPos + 4));
    d.logBefore = (step < d.tailUntil || (flg1 & kForceVomitJump)) && d.lines < 4000;
    if (!d.logBefore) return;
    ++d.lines;
    LOG("[vr spring] step %llu before his step: action 0x%X, flags0 %08X (changed %08X), force jump %s, height %.1f, "
        "head pitch %.0f degrees, VR moved him %.1f units this step, first person %s",
        (unsigned long long)step, proc, flg0, changed, (flg1 & kForceVomitJump) ? "SET" : "no", double(d.yBefore),
        double(head_pitch_degrees()), double(g_vrXZMoved), first_person_play() ? "yes" : "no");
}
void spring_diag_after(uint32_t link) {  // after his logic
    SpringDiag& d = g_springDiag;
    if (!d.logBefore) return;
    d.logBefore = false;
    const uint32_t proc = ld32(link + kCurProc), flg1 = ld32(link + kNoResetFlg1);
    LOG("[vr spring]   after his step: action 0x%X->0x%X, force jump %s, height %.1f (%+.1f)%s", d.procBefore, proc,
        (flg1 & kForceVomitJump) ? "still set" : "clear", double(ldf32(link + kPos + 4)),
        double(float(ldf32(link + kPos + 4)) - d.yBefore),
        (d.flg1Before & kForceVomitJump) && proc != 0x98 ? ": the force jump was NOT taken" : "");
}

void hook_pull_diag_before(uint32_t link) {
    if (!running() || link != g_link.link) return;
    g_hookDiag.before = ld_vec(link + kPos);
    g_hookDiag.procBefore = ld32(link + kCurProc);
}
void hook_pull_diag_after(uint32_t link, Cpu* cpu) {
    if (!running() || link != g_link.link) return;
    const uint32_t proc = ld32(link + kCurProc);
    const uint64_t step = interp::logic_steps();
    const bool pull = proc == 0x84 || proc == 0x85 || g_hookDiag.procBefore == 0x84 || g_hookDiag.procBefore == 0x85;
    if (pull) g_hookDiag.tailUntil = step + 45;
    if (!pull && step > g_hookDiag.tailUntil) {
        g_hookDiag.haveLast = false;
        return;
    }
    const Vec3 before = g_hookDiag.before, after = ld_vec(link + kPos);
    const float between = g_hookDiag.haveLast ? length(before - g_hookDiag.lastAfter) : 0.0f;
    g_hookDiag.lastAfter = after;
    g_hookDiag.haveLast = true;
    if (g_hookDiag.lines >= 3000 || !finite(before) || !finite(after)) return;
    ++g_hookDiag.lines;
    Vec3 hook{NAN, NAN, NAN};
    const uint32_t actor = ld32(link + kKeptEquipActor);
    if (actor && guest_ok(actor, kHookshotTopMtx + 48)) {
        float m[12];
        for (int i = 0; i < 12; ++i) m[i] = float(ldf32(actor + kHookshotTopMtx + i * 4));
        hook = joint_from_matrix(m).pos;
    }
    const Vec3 waist{0, 50.0f, 0};
    Vec3 at{};
    const bool wall = length(after - before) > 0.5f && line_hit(cpu, link, before + waist, after + waist, at);
    char wallText[96];
    if (wall)
        std::snprintf(wallText, sizeof wallText, "YES, hit at %.1f %.1f %.1f", double(at.x), double(at.y), double(at.z));
    else
        std::snprintf(wallText, sizeof wallText, "no");
    LOG("[vr hook pull] step %llu action 0x%X->0x%X: Link %.1f %.1f %.1f, moved %.1f by his logic, %.1f between steps "
        "(outside it); the hook %.1f %.1f %.1f, %.1f away; a wall across his move: %s; tip writes %d, misread %d; first "
        "person %d",
        (unsigned long long)step, g_hookDiag.procBefore, proc, double(after.x), double(after.y), double(after.z),
        double(length(after - before)), double(between), double(hook.x), double(hook.y), double(hook.z),
        double(finite(hook) ? length(hook - after) : -1.0f), wallText, g_hookDiag.tipWrites, g_hookDiag.tipMisread,
        int(first_person_play()));
    g_hookDiag.tipWrites = 0;
    g_hookDiag.tipMisread = 0;
}
// the game's line check from `from` to `to` (game units): true on a hit, `at` the hit point
bool line_hit(Cpu* cpu, uint32_t link, Vec3 from, Vec3 to, Vec3& at) {
    static const uint32_t vt[6] = {GD_OPTIONAL(0x10007C3C), GD_OPTIONAL(0x10007C5C), GD_OPTIONAL(0x10007C6C),
                                   GD_OPTIONAL(0x10007C4C), GD_OPTIONAL(0x10007BFC), GD_OPTIONAL(0x10007BEC)};
    if (!cpu || !kLineCross || !kLinChkCt || !kLinChkSet || !kLinChkDt || !finite(from) || !finite(to)) return false;
    for (uint32_t v : vt) if (!v) return false;
    static const uint32_t chk = mem::host_alloc(kLinChkBytes, 16), points = mem::host_alloc(24, 16);
    const Cpu saved = *cpu;
    guest_call(cpu, kLinChkCt, {chk});
    for (uint32_t i = 0; i < 7; ++i) st8(chk + 0x5C + i, 0);
    st32(chk + 0x68, 1);
    st32(chk + 0x04, chk + 0x64);
    st32(chk + 0x00, chk + 0x58);
    st32(chk + 0x10, vt[0]);
    st32(chk + 0x64, vt[1]);
    st32(chk + 0x58, vt[2]);
    st32(chk + 0x20, vt[3]);
    st_vec(points, from);
    st_vec(points + 12, to);
    guest_call(cpu, kLinChkSet, {chk, points, points + 12, link});
    const bool hit = guest_call(cpu, kLineCross, {guest_call(cpu, kGameInfo) + kPlayBgS, chk}) & 0xFF;
    at = ld_vec(chk + kLinChkEnd);
    st32(chk + 0x58, vt[2]);
    st32(chk + 0x64, vt[4]);
    st32(chk + 0x20, vt[5]);
    guest_call(cpu, kLinChkDt, {chk, 0});
    *cpu = saved;
    return hit && finite(at);
}
// (2026-12-04, the owner: "pushable objects like blocks that are meant to be pushed should also be able to be pushed by
// the sword, but only in the direction the game allows for them to move in") the game's line check from `from` to `to`;
// on a hit, the polygon's own push callback (dBgS::PushPullCallBack 024EFC54, as Link's push calls it in 0243CEE0 with
// his wall's polygon: the object the polygon belongs to decides, e.g. a push block's daObjMovebox::Act_c::PPCallBack
// 023775DC counts the pushes along its face's axis, refuses a heavy one without the bracelets' bit, and its wait mode
// then checks walls, its path and its allowed directions before it slides), only for a hit within maxDist of `from`. The
// object pushed (0: none, or the polygon's owner takes no push). `at`: the hit point
const uint32_t kPushPullCallBack = GC_OPTIONAL(0x024EFC54);
uint32_t line_push_pull(Cpu* cpu, uint32_t link, Vec3 from, Vec3 to, int16_t angle, uint32_t label, float maxDist, Vec3& at,
                        bool& hit) {
    static const uint32_t vt[6] = {GD_OPTIONAL(0x10007C3C), GD_OPTIONAL(0x10007C5C), GD_OPTIONAL(0x10007C6C),
                                   GD_OPTIONAL(0x10007C4C), GD_OPTIONAL(0x10007BFC), GD_OPTIONAL(0x10007BEC)};
    hit = false;
    if (!cpu || !kLineCross || !kLinChkCt || !kLinChkSet || !kLinChkDt || !kPushPullCallBack || !finite(from) || !finite(to))
        return 0;
    for (uint32_t v : vt) if (!v) return 0;
    static const uint32_t chk = mem::host_alloc(kLinChkBytes, 16), points = mem::host_alloc(24, 16);
    const Cpu saved = *cpu;
    guest_call(cpu, kLinChkCt, {chk});
    for (uint32_t i = 0; i < 7; ++i) st8(chk + 0x5C + i, 0);
    st32(chk + 0x68, 1);
    st32(chk + 0x04, chk + 0x64);
    st32(chk + 0x00, chk + 0x58);
    st32(chk + 0x10, vt[0]);
    st32(chk + 0x64, vt[1]);
    st32(chk + 0x58, vt[2]);
    st32(chk + 0x20, vt[3]);
    st_vec(points, from);
    st_vec(points + 12, to);
    guest_call(cpu, kLinChkSet, {chk, points, points + 12, link});
    const uint32_t bgs = guest_call(cpu, kGameInfo) + kPlayBgS;
    hit = guest_call(cpu, kLineCross, {bgs, chk}) & 0xFF;
    at = ld_vec(chk + kLinChkEnd);
    uint32_t pushed = 0;
    // (the line check's polygon: its cBgS_PolyInfo at +0x14, after cBgS_Chk; its line at +0x24)
    if (hit && finite(at) && length(at - from) <= maxDist) pushed = guest_call(cpu, kPushPullCallBack, {bgs, chk + 0x14, link, uint32_t(int32_t(angle)), label});
    st32(chk + 0x58, vt[2]);
    st32(chk + 0x64, vt[4]);
    st32(chk + 0x20, vt[5]);
    guest_call(cpu, kLinChkDt, {chk, 0});
    *cpu = saved;
    hit = hit && finite(at);
    return pushed;
}
// the God Hands' palm rays: the world between each palm and its target, once a step (from Link's
// logic, before it), only for a palm whose ray is on a target (god_hands_boat asks and reads). Timed, and
// summed in the log every 10 s while used
void god_hands_line_checks(Cpu* cpu, uint32_t link) {
    if (gh_now_ns() - g_ghLineReq.at() > 200000000LL) return;  // (nothing asked lately: the hands off or idle)
    const GhLineRequest req = g_ghLineReq.get();
    if (!req.active[0] && !req.active[1]) return;
    GhLineResult res;
    static int checks = 0, hits = 0;
    static double us = 0;
    static auto since = std::chrono::steady_clock::now();
    for (int h = 0; h < 2; ++h) {
        if (!req.active[h]) continue;
        const auto t0 = std::chrono::steady_clock::now();
        Vec3 at;
        res.blocked[h] = line_hit(cpu, link, req.from[h], req.to[h], at);
        res.to[h] = req.to[h];
        if (res.blocked[h]) res.hit[h] = at, ++hits;
        us += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
        ++checks;
    }
    g_ghLineRes.put(res);
    if (std::chrono::steady_clock::now() - since > std::chrono::seconds(10)) {
        if (checks)
            LOG("[vr god hands] reach line checks (10 s): %d, %d blocked, %.1f us each on average", checks, hits, us / checks);
        checks = hits = 0;
        us = 0;
        since = std::chrono::steady_clock::now();
    }
}
// Link's eye point now (before his logic: his position, the eye point of the last step)
Vec3 eyes_now(uint32_t link) {
    return ld_vec(link + kPos) + g_link.eyeOffset + Vec3{0, g_link.eyeHeight, 0};
}
// How far the view may lean from the tracking origin (metres) until the next step: the head's lean now from the origin,
// checked from his eyes, plus the margin; no wall in the way: no limit but vr.maxHeadOffset (g_mutex held)
void wall_lean_update(uint32_t link, Cpu* cpu, const xr::Views& v, float scale) {
    g_head.set_wall_lean(1e9f);
    Vec3 lean = v.head.position - g_head.origin_now();
    lean.y = 0;
    const float metres = length(lean);
    if (!(metres > 0.01f) || !(scale > 0)) return;
    const Vec3 dir = to_game_dir(g_map, lean * (1.0f / metres));
    const Vec3 from = eyes_now(link);
    const float free = free_distance(cpu, link, from, from + dir * (metres * scale + kWallMargin));
    if (free >= 0) g_head.set_wall_lean(std::max(0.0f, free - kWallMargin) / scale);
}

void room_scale_move(uint32_t link, Cpu* cpu) {  // g_mutex held
    const Config c = config();
    g_head.begin_move();  // (nothing turned about his eyes yet, no wall known)
    if (!g_head.calibrated_for(link) || !g_link.valid || link != g_link.link) return;
    if (!first_person_play()) return;
    xr::Views v;
    if (!game_views(display_time(), v) || !finite(v.head.position)) return;
    const float scale = g_map.unitsPerMetre > 0 ? g_map.unitsPerMetre : world_scale();
    // (the view's limit at walls in every first-person state, also where the game places him: crawling, climbing...)
    struct WallLean {
        uint32_t link; Cpu* cpu; const xr::Views& v; float scale;
        ~WallLean() { if (g_link.offsetSeeded) wall_lean_update(link, cpu, v, scale); }
    } wallLean{link, cpu, v, scale};
    const uint32_t proc = ld32(link + kCurProc);
    if (proc != 4 && proc != 5 && proc != 6) return;
    // Standing, the body faces the head every step (the frame update keeps g_body.yaw on the head's yaw) and link_executing
    // has just turned him to it. Turned about his feet, his eyes (about 18 units in front of them) swung round with
    // every turn, and the view's eye point was held through the turn and glided after it: in a full turn of the head
    // the body only lined up with the view once the head stopped (reported in the headset). He is turned about his
    // eyes instead: his position moves by what the turn swings his eye point, so his eyes stay under the view. The
    // view is not moved by it (his eye point stays where it was), and the tracking origin is not either. This turn is
    // made in every first-person mode (seated too); only the walk below needs vr.roomScale
    if (body_follows_head(link) && g_link.offsetSeeded && finite(g_link.eyeOffset)) {
        const float before = g_link.heading, after = link_facing(g_map.heading, g_body.yaw);
        const Vec3 e = g_link.eyeOffset;
        const Vec3 turned = heading_right(after) * dot(e, heading_right(before)) + heading_dir(after) * dot(e, heading_dir(before));
        const Vec3 about = Vec3{e.x - turned.x, 0, e.z - turned.z};
        const Vec3 pos = ld_vec(link + kPos);
        if (finite(about) && finite(pos) && length(about) < 40.0f) {
            set_link_xz(link, pos.x + about.x, pos.z + about.z);
            g_head.turned_about_eyes(about, after);
        }
    }
    if (!c.roomScale) return;
    Vec3 move = v.head.position - g_head.origin_now();
    move.y = 0;  // (crouching and standing up move the view, not Link: his height is the game's)
    const float metres = length(move);
    if (!(metres > 1e-4f)) return;
    const bool catchUp = metres > kRoomStepMetres;
    if (catchUp) move = move * (kRoomStepMetres / metres);
    if (g_head.set_catching_up(catchUp)) {
        if (catchUp) LOG("[vr] body under the head: Link catches up %.2f m (action 0x%X)", double(metres), proc);
    }
    Vec3 game = to_game_dir(g_map, move) * scale;
    const Vec3 pos = ld_vec(link + kPos);
    if (!finite(pos) || !finite(game)) return;
    // (walls: only as far as is free from his eyes; the origin takes the same, so the view keeps the rest of the lean)
    if (g_link.offsetSeeded) {
        const Vec3 from = eyes_now(link);
        const float want = length(game);
        const float free = want > 0 ? free_distance(cpu, link, from, from + game * ((want + kWallMargin) / want)) : -1;
        if (free >= 0 && free - kWallMargin < want) {
            const float k = std::max(0.0f, free - kWallMargin) / want;
            game = game * k;
            move = move * k;
            if (k <= 0) return;
        }
    }
    set_link_xz(link, pos.x + game.x, pos.z + game.z);
    g_head.walk(move, game, Vec3{pos.x + game.x, pos.y, pos.z + game.z}, proc == 4 || proc == 5);
    if (g_link.eyeHold) g_link.eyeHoldPoint = g_link.eyeHoldPoint + game;  // (held in the world: moved with him)
}
// walking backwards (filter_pad_controllers, g_backStep): Link stands, facing where your body faces (set just before),
// and is moved the stick's way from where the head looks, at a full push as fast as he runs forward (his
// mMaxNormalSpeed, back_slide_speed; the game gets no stick meanwhile). Walls as for the room-scale walk: only as far as is free from his eyes. His height and
// what is under him stay the game's (ledges: he falls as from a walk). The view comes with him: the tracking space is
// anchored at his eyes. No walking animation (not seen in first person: asked for in the headset)
// (until 2026-11-04 a fixed 6 units a step, 1.8 m/s, about a third of his run: walking backwards was slow, reported in
// the headset) Link's top speed running forward, in game units a logic step: daPy_py_c::mMaxNormalSpeed (HD 0x3C4,
// mods/traversal.cpp), the speed a full push of the stick runs him at. The run/swim boost is not applied (it speeds
// only his running procedures, which he is not in here)
constexpr uint32_t kMaxNormalSpeed = 0x3C4;
constexpr float kBackSlideFallback = 17.0f;  // (the stock mMaxNormalSpeed, should the field read wrong)
float back_slide_speed(uint32_t link) {
    const float v = float(ldf32(link + kMaxNormalSpeed));
    return std::isfinite(v) && v >= 3.0f && v <= 60.0f ? v : kBackSlideFallback;
}
void back_slide(uint32_t link, Cpu* cpu) {  // g_mutex held
    // (the controllers' input lost or play changed since the pad read: that read's slide is not kept)
    if ((!g_backStep && !g_aimStep && !g_guardStep) || !g_input.valid || !first_person_play() || !g_link.valid ||
        link != g_link.link || !g_link.offsetSeeded)
        return;
    const uint32_t proc = ld32(link + kCurProc);
    // (walking backwards: standing only, walking he stops first, the game having no stick; aiming: its aims; the light
    // arrow's guard on the final battle's stage: standing (4, 5), the crouch and its slide (0xC, 0xD); not walking (6),
    // where the game still moves him as he slows: both would move him twice as fast)
    if (g_guardStep) {
        if (proc != 0x0C && proc != 0x0D && proc != 4 && proc != 5) return;
    } else if (g_aimStep ? !mods::camera_mouse::aiming_item(proc)
                         : (proc != 4 && proc != 5 && proc != kProcGrabWait && proc != kProcGrabHeavyWait)) {
        return;
    }
    Vec3 game = to_game_dir(g_map, g_backSlide) * back_slide_speed(link);
    game.y = 0;
    const float want = length(game);
    const Vec3 pos = ld_vec(link + kPos);
    if (!(want > 1e-3f) || !finite(game) || !finite(pos)) return;
    const Vec3 from = eyes_now(link);
    const float free = free_distance(cpu, link, from, from + game * ((want + kWallMargin) / want));
    if (free >= 0 && free - kWallMargin < want) {
        const float k = std::max(0.0f, free - kWallMargin) / want;
        if (k <= 0) return;
        game = game * k;
    }
    set_link_xz(link, pos.x + game.x, pos.z + game.z);
    if (g_link.eyeHold) g_link.eyeHoldPoint = g_link.eyeHoldPoint + game;  // (held in the world: moved with him)
    // (proof, per 10 s: the steps walked backwards standing and carrying, and how far, in game units a step)
    {
        static uint64_t standing = 0, carrying = 0;
        static double carriedUnits = 0, standingUnits = 0;
        static auto since = std::chrono::steady_clock::now();
        const bool carry = proc == kProcGrabWait || proc == kProcGrabHeavyWait;
        ++(carry ? carrying : standing);
        (carry ? carriedUnits : standingUnits) += double(length(game));
        const auto now = std::chrono::steady_clock::now();
        if (now - since >= std::chrono::seconds(10)) {
            since = now;
            if (standing || carrying)
                LOG("[vr] walking backwards (10 s): %llu steps standing (%.1f units a step), %llu carrying (%.1f units a step)",
                    (unsigned long long)standing, standing ? standingUnits / double(standing) : 0.0,
                    (unsigned long long)carrying, carrying ? carriedUnits / double(carrying) : 0.0);
            standing = carrying = 0;
            standingUnits = carriedUnits = 0;
        }
    }
}

// conducting on the boat in first person: Link faces where your body does, as on land, against the game's own facing of
// him there (hooks_tact.cpp). By his action, not the metronome: it goes on a step after the action begins and off before
// it ends, and he would turn to the boat's side for those steps (his body then keeps the facing he has, gameTurns)
bool boat_tact_facing(uint32_t link, int16_t& facing) {
    if (!link || !running() || g_thirdPerson.load() || !play_view()) return false;
    const uint32_t proc = ld32(link + kCurProc);
    if ((proc != 0x9A && proc != 0x9B) || !(ld32(play() + kPlayPlayerStatus0) & kShipRide)) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_head.calibrated() || !g_link.valid || link != g_link.link) return false;
    const float to = link_facing(g_map.heading, g_body.yaw);
    if (!std::isfinite(to)) return false;
    facing = radians_to_s16(to);
    static bool logged = false;
    if (!logged) logged = true, LOG("[vr] Wind Waker: on the boat in first person Link faces your way (action 0x%X)", proc);
    return true;
}

// the Mirror Shield's light (hooks_mirror.cpp): the base matrix it is made from, where the player holds the shield this
// step (by the rule that draws it: link_draw_begin). Kept for the passes (shield_light_pass)
static struct ShieldLight { bool valid = false; uint32_t link = 0; Quat rot; Vec3 pos; } g_shieldLight;
void shield_light_base(uint32_t link) {
    const Config c = config();
    std::lock_guard<std::mutex> lock(g_mutex);
    g_shieldLight.valid = false;
    if (!link || !running() || g_thirdPerson.load() || !play_view() || !c.trackedSword) return;
    if (!g_head.calibrated() || !g_link.valid || link != g_link.link || !g_held.shieldOnHand) return;
    const int d = dominant_side(c), offHand = kArmJoints[g_jointSet[1 - d]][2];
    if (offHand == kArmJoints[1][2]) return;  // (the game's own shield hand)
    uint16_t bodyCount = 0;
    const uint32_t body = matrices_of(ld32(link + kBodyModel), bodyCount), model = ld32(link + kShieldModel);
    if (!body || bodyCount <= 12 || !model) return;
    const Joint to = read_joint(body, offHand);
    Quat rot;
    Vec3 pos;
    if (!shield_by_controller(to, c, d, rot, pos)) {
        Quat r = g_held.shieldRot;
        Vec3 p = g_held.shieldPos;
        const int flip = g_shield.axes.valid() ? g_shield.axes.side() : g_held.shieldFlip;
        if (g_mirrorKnown) mirror_held(g_held.shieldRot, g_held.shieldPos, g_mirrorSign, flip, r, p);
        rot = normalize(to.rot * r);
        pos = to.pos + rotate(to.rot, p);
    }
    float m[12];
    for (int i = 0; i < 12; ++i) m[i] = float(ldf32(model + kModelBaseMtx + i * 4));
    Joint base = joint_from_matrix(m);  // (its own scale kept)
    if (!finite(base.pos) || !finite(pos)) return;
    base.rot = rot;
    base.pos = pos;
    matrix_from_joint(base, m);
    for (int i = 0; i < 12; ++i) stf32(model + kModelBaseMtx + i * 4, m[i]);
    g_shieldLight = {true, link, rot, pos};
}
bool shield_light_pass(uint32_t packet, float m[12]) {
    const uint32_t link = g_link.link;
    if (!link || packet != link + kMirrorPacket || !running()) return false;
    const Config c = config();
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_shieldLight.valid || g_shieldLight.link != link) return false;
    // the shield as drawn this pass: its hand as drawn (drawn after this in a pass: the last pass's, carried on), or where
    // the step placed it
    Quat rot = g_shieldLight.rot;
    Vec3 pos = g_shieldLight.pos;
    const HandLock& l = g_locks[kLockShield];
    if (l.valid && l.model == ld32(link + kShieldModel)) {
        const DrawnHand& hd = g_drawnHand[l.set];
        const DrawnHand& before = g_drawnHandPrev[l.set];
        if (finite(hd.pos) && (hd.serial == g_passSerial || hd.serial + 1 == g_passSerial)) {
            Joint hand;
            hand.rot = hd.rot;
            hand.pos = hd.pos;
            if (hd.serial != g_passSerial && before.serial + 1 == hd.serial && finite(before.pos) &&
                length(hd.pos - before.pos) < 30.0f)
                hand.pos = hd.pos + (hd.pos - before.pos);
            if (!shield_by_controller(hand, c, dominant_side(c), rot, pos)) {
                rot = normalize(hand.rot * l.rot);
                pos = hand.pos + rotate(hand.rot, l.pos);
            }
        }
    }
    if (!finite(pos)) return false;
    const Quat turn = normalize(rot * conjugate(g_shieldLight.rot));
    for (int col = 0; col < 4; ++col) {
        Vec3 v{m[col], m[4 + col], m[8 + col]};
        v = col < 3 ? rotate(turn, v) : pos + rotate(turn, v - g_shieldLight.pos);
        m[col] = v.x, m[4 + col] = v.y, m[8 + col] = v.z;
    }
    return true;
}

// The hookshot never catches what Link's body cannot reach (2026-12-06: the owner, "the fix needs to be link cant fall
// through the wall"; a player's video in the Wind Temple, Link pulled out of the level; the owner's log at sea: pulled
// through a platform's side, "a wall across his move: YES", and voided out at once on landing). The game's hook
// (daHookshot_c) flies from the hookshot's muzzle, his left hand plus 22 units (mHookshotRootPos), and catches the first
// surface on that line; the pull (procHookshotFly) then moves his body by the step along muzzle-to-hook with his own
// wall correction thrown away, and any end of the pull puts him 35 units from the hook (its release branch). In the
// game the hand is beside his body, so what the hook reaches his body reaches too. In VR the hand is the controller's,
// past a wall's edge or round a corner while his body is behind it: the hook caught a surface his body could not get to,
// and the pull and its release took his body through the wall. So when the hook catches (its mode Mode_Pull 3, the
// actor's parameter +0xB0, set by its own step) and before his step starts the pull, the game's line check runs from his
// body (kHookBodyHeight over his feet) to kHookReachShort short of the hook; a wall on it sends the hook back as the game
// does for a surface it cannot hold (Mode_Return 2: procPlayerPull returns it), so he stays where he is
constexpr uint32_t kActorParam = 0xB0, kHookModeReturn = 2, kHookModePull = 3;
constexpr float kHookBodyHeight = 50.0f, kHookReachShort = 45.0f;
void hook_catch_guard(uint32_t link, Cpu* cpu) {
    const uint32_t proc = ld32(link + kCurProc);
    if (proc == 0x85 || game_item(link) != kItemHookshot) return;  // (already pulling: the catch was checked before it)
    const uint32_t hook = ld32(link + kKeptEquipActor);
    if (!hook || ld32(hook + kActorParam) != kHookModePull) return;
    const Vec3 hookAt = ld_vec(hook + kPos), feet = ld_vec(link + kPos);
    const Vec3 body = feet + Vec3{0, kHookBodyHeight, 0};
    const Vec3 d = hookAt - body;
    const float len = length(d);
    if (!finite(hookAt) || !finite(body) || !(len > kHookReachShort + 1.0f)) return;
    const Vec3 to = body + d * ((len - kHookReachShort) / len);
    Vec3 at;
    if (!line_hit(cpu, link, body, to, at)) return;
    st32(hook + kActorParam, kHookModeReturn);
    static int logged = 0;
    if (++logged <= 20)
        LOG("[vr] hookshot: its catch at %.1f %.1f %.1f refused: a wall at %.1f %.1f %.1f between Link's body and it "
            "(%.0f units from him, the hook %.0f; the hand reached past it): the hook comes back, Link stays (action 0x%X)",
            double(hookAt.x), double(hookAt.y), double(hookAt.z), double(at.x), double(at.y), double(at.z),
            double(length(at - body)), double(len), proc);
}

// Fire, ice and light arrows as fast as normal ones (asked for, 2026-12-06, a player's video: 3 s between magic shots,
// 1 s between normal ones). The game's own wait: a magic arrow's effect (daArrow_Lighteff_c) sets Link's
// daPyFlg1_USE_ARROW_EFFECT (mNoResetFlg1 +0x3BC, bit 0x2000; HD 02057AF4) once the arrow is shot and clears it only
// when it is deleted (02057610): 60 steps after the arrow hits, about 100 if it hits nothing. The bow's reload
// (checkNextActionBowReady, 023EB45C) makes no next arrow while it is set, and that is the flag's only reader in the
// game's code (every load of +0x3BC tested for 0x2000 searched). Cleared here, before Link's step reads it; the magic
// each arrow costs is the game's, as before (daArrow_c::arrowUseMp)
constexpr uint32_t kUseArrowEffect = 0x2000;  // (kNoResetFlg1: the spring diagnostic, above)
void magic_arrow_no_wait(uint32_t link) {
    static uint32_t lifted = 0;
    const uint32_t f = ld32(link + kNoResetFlg1);
    if (!(f & kUseArrowEffect) || !bow_in_hand(ld16(link + 0x69B0))) return;
    st32(link + kNoResetFlg1, f & ~kUseArrowEffect);
    if (++lifted <= 5 || lifted % 50 == 0)
        LOG("[vr] bow: a fire, ice or light arrow's wait on the next arrow lifted (the game's arrow-effect flag cleared, "
            "%u steps so far: set again each step while an arrow flies)", lifted);
}

void link_executing(uint32_t link, Cpu* cpu) {
    GameWorkTimer workTimer(GameWork::Execute);  // (docs/VR_PERFORMANCE.md: the VR work on the game thread)
    if (link) hook_pull_diag_before(link);
    g_vrXZMoved = 0;
    if (running() && link) magic_arrow_no_wait(link);
    if (running() && link && cpu) hook_catch_guard(link, cpu);
    test_body_follow(link);
    if (running() && link) {
        god_hands_link_before(link, cpu);  // (held in a God Hand's palm: set before his logic too)
        god_hands_line_checks(cpu, link);  // (the extended reach: the world in the way, once a step)
    }
    // the body follows the head (docs/VR_BODY_FOLLOW.md): while Link stands in first-person play he faces where the
    // body faces (and while he conducts), set before his logic so his animation, model, arms and what he holds all
    // turn with him this step
    if (running() && link) {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_head.calibrated() && g_link.valid && link == g_link.link && body_follows_head(link)) {
            set_link_facing(link, radians_to_s16(link_facing(g_map.heading, g_body.yaw)));
        }
        room_scale_move(link, cpu);
        back_slide(link, cpu);
        spring_diag_before(link);  // (after VR's own moves of him this step: they are in it)
        rope_swing_watch(link);
        rope_turn_to_view(link);
    }
    // the physical sword's capsules: its hits of the last collision check (haptics), then unarmed, so that Link's
    // logic sees no attack of its own (link_executed arms them again while the hand swings)
    if (g_physicalLink && g_physicalLink == link) {
        const Config c = config();
        std::lock_guard<std::mutex> lock(g_mutex);
        for (int i = 0; i < 3; ++i) {
            const uint32_t cps = link + kAtCps + i * kCpsStride;
            if ((ld32(cps) & 1) && (ld32(cps + 4) & 1) && g_ledger.record(ld32(cps + 8)))
                sword_hit_feedback(c, cps, ld32(cps + 8), dominant_side(c), true);
            st32(cps, ld32(cps) & ~1u);
        }
    }
    g_physicalLink = 0;
    // the game's held item and hand indices back before his logic runs (apply_hands set them for the frames drawn)
    if (g_handsLink && g_handsLink == link && !hands_saved(link))
        LOG("[vr] a new Link at the old one's address: the old one's item (0x%X) not put in his hand", unsigned(g_savedItem));
    if (hands_saved(link)) {
        st16(link + kEquipItem, g_savedItem);
        st8(link + kLeftHandIdx, g_savedHands[0]);
        st8(link + kRightHandIdx, g_savedHands[1]);
    }
    g_handsLink = 0;
    // the telescope, the Wind Waker or a Picto Box put away once its use ends in first person (vr_sword.h
    // PutAwayAfterUse): the game's own deleteEquipItem, with its put-away sound, before his logic sees the item
    if (running() && link && link == g_link.link && g_link.valid) {
        static PutAwayAfterUse putAway;
        const uint16_t item = ld16(link + kEquipItem);
        const uint32_t proc = ld32(link + kCurProc);
        const bool inUse = proc == 0 || proc == 0x9A || proc == 0x9B || conducting() || picto_aim() ||
                           (ld32(play() + kPlayPlayerStatus0) & kTelescopeLook);  // (procScope 0, TactWait / TactPlay)
        const bool idle = first_person_play() && proc >= 4 && proc <= 7;
        if (putAway.update(item, inUse, idle)) {
            const Cpu saved = *cpu;
            guest_call(cpu, kDeleteEquipItem, {link, 1});
            *cpu = saved;
            LOG("[vr] put away: item 0x%02X after its use (action 0x%X), now 0x%X", unsigned(item), unsigned(proc),
                unsigned(ld16(link + kEquipItem)));
        }
    }
}

void link_draw_end(uint32_t link) {
    GameWorkTimer workTimer(GameWork::Draw);  // (docs/VR_PERFORMANCE.md: the VR work on the game thread)
    if (running() && link) hookshot_tip_end(link);
    if (g_statusAddr) st32(g_statusAddr, g_statusSaved);
    g_statusAddr = 0;
}

// ---- what Link holds over his head (docs/VR_HELD_ITEMS.md, "Pots and barrels")
bool hides_held_object(uint32_t actor) {
    constexpr uint32_t kActorStatus = 0x2E0, kCarryNow = 0x2000;  // fopAcM_checkCarryNow
    if (!actor || !running() || !first_person_play()) return false;
    const uint32_t link = g_link.link;
    if (!link || !g_link.valid || ld32(link + kKeptGrabActor) != actor) return false;
    if (ld32(link + kKeptEquipActor) == actor) return false;  // the stick he holds as a weapon (it is kept as grabbed too)
    if (!(ld32(actor + kActorStatus) & kCarryNow)) return false;  // let go: drawn again
    if (carried_bomb(link) == actor) return false;  // a bomb: in the hand, seen (link_executed)
    static uint32_t logged = 0;
    if (logged != actor) {
        logged = actor;
        LOG("[vr] held overhead: actor %08X hidden in first person while Link carries it", actor);
    }
    return true;
}

// daBoko_Draw of `actor`, before the original: the weapon Link holds placed at the tracked hand as his draw placed it
void weapon_drawing(uint32_t actor) {
    GameWorkTimer workTimer(GameWork::Draw);  // (docs/VR_PERFORMANCE.md: the VR work on the game thread)
    if (!actor || !running()) return;
    const uint32_t link = g_link.link;
    if (!link || !g_link.valid || ld32(link + kKeptEquipActor) != actor || !g_heldTarget.valid) return;
    const uint32_t model = ld32(actor + kBokoModel);
    if (model != g_heldTarget.model) return;
    // its joints are in its base's frame (its own calculation from the base Link's setItemModel set) or, drawn again
    // in a later pass of the same step, in the frame this put them in: moved from that frame to the tracked one
    uint16_t count = 0;
    const uint32_t mtx = matrices_of(model, count);
    if (!mtx || count > 32) return;
    const Joint root = read_joint(mtx, 0);
    Quat fromRot;
    Vec3 fromAt;
    if (same(root.pos, g_held.rootPlaced)) {
        fromRot = g_held.placedRot;
        fromAt = g_held.placedAt;
    } else {
        const Joint base = read_joint(model + kModelBaseMtx, 0);
        if (!finite(base.pos)) return;
        fromRot = base.rot;
        fromAt = base.pos;
    }
    move_model(model, fromAt, g_heldTarget.at, normalize(g_heldTarget.rot * conjugate(fromRot)));
    g_held.placedRot = g_heldTarget.rot;
    g_held.placedAt = g_heldTarget.at;
    const Joint placedRoot = read_joint(mtx, 0);
    g_held.rootPlaced = placedRoot.pos;
    // its root joint in its base's frame (frame_correct finds the base its blended joints are in from it)
    g_weaponGrip.rootRot = normalize(conjugate(g_heldTarget.rot) * placedRoot.rot);
    g_weaponGrip.rootPos = rotate(conjugate(g_heldTarget.rot), placedRoot.pos - g_heldTarget.at);
    g_weaponGrip.rootValid = finite(placedRoot.pos);
    static int logged = 0;
    if (logged < 3) {
        ++logged;
        LOG("[vr] held weapon: its own draw %s Link's in this frame (placed at the tracked hand again)",
            g_linkDrawnFrame == render::frame_count() ? "after" : "before");
    }
}

}  // namespace vr::game

// (2026-12-02, the owner: "when you take out the deku leaf, in first person VR it auto fires ... we should wait for the
// user to swing for it to fire") The game itself fans the leaf on taking it out: an item change finished outside an
// event sets daPyRFlg0_UNK80 (d_a_player_main_03.cpp, the item's take-out), and daPy_lk_c::checkNextActionFromButton
// (023EFF20) then uses the item at once: the Deku Leaf's procFanSwing_init. In first person that flag is cleared for the
// Deku Leaf before the check: Link holds it out, and a swing of the left hand (or the left trigger) fans it, as with
// the leaf held. Only that one-step flag: the leaf's own button press, the glide in the air and third person are the
// game's. WWHD_VR_LEAF_TAKEOUT_FAN=1: fanned on taking it out, as the game does
namespace vr::game {
// (2026-12-02, the owner: "when deku leaf first comes out its invisible") The leaf's model in his hand is made by the
// game only as he leaves its fan swing or glide: daPy_lk_c::commonProcInit (023DFDD8) calls setSmallFanModel (023DDF9C)
// when the procedure it ends is FAN_SWING (0x92) or FAN_GLIDE (0x93). A take-out always went on into the fan swing, so
// the take-out itself makes none; with the swing left out (below) he held the leaf with no model ("held: item 0x34,
// model 00000000" at each take-out in the owner's log, a model only after the first swing) until the first swing. Now
// that one-step check makes it, by the game's own setSmallFanModel, as the swing's end would (its item heaps: the
// other of the two, as there)
constexpr uint32_t kSetSmallFanModel = 0x023DDF9C;
bool leaf_takeout_held(uint32_t link, Cpu* cpu) {
    constexpr uint32_t kResetFlg0 = 0x3C0, kTakeoutUse = 0x80;  // daPy_py_c::mResetFlg0, daPyRFlg0_UNK80
    static const bool fan = [] {
        const char* e = std::getenv("WWHD_VR_LEAF_TAKEOUT_FAN");
        return e && *e == '1';
    }();
    if (fan || !link || ld16(link + kEquipItem) != kItemDekuLeaf || !(ld32(link + kResetFlg0) & kTakeoutUse)) return false;
    if (!first_person_play()) return false;
    st32(link + kResetFlg0, ld32(link + kResetFlg0) & ~kTakeoutUse);
    if (cpu && !ld32(link + kEquipModel)) {
        const Cpu saved = *cpu;
        guest_call(cpu, GC(kSetSmallFanModel), {link});
        *cpu = saved;
        static int madeLogged = 0;
        if (madeLogged++ < 20) LOG("[vr] Deku Leaf: its model made on taking it out (setSmallFanModel): %08X", ld32(link + kEquipModel));
    }
    static int logged = 0;
    if (logged++ < 20)
        LOG("[vr] Deku Leaf: taken out without its fan swing (first person: a swing of the left hand or the left trigger "
            "fans it; WWHD_VR_LEAF_TAKEOUT_FAN=1: fanned at once, as the game does)");
    return true;
}
}  // namespace vr::game
// (2026-12-04, the owner: the empty bottle "copying deku leaf is good") The game swings the empty bottle as it is taken
// out: daPy_lk_c::checkNewItemChange (023EF7CC) calls procBottleSwing_init (023EDD9C) with 1 for a bottle not yet in his
// hand, which puts it there (deleteEquipItem 023DC7AC, then setBottleModel 023DF0FC with 0x50) and starts the swing
// (procedure 0xA5). In first person the take-out only puts it in his hand: the same two calls, no swing; Link holds it
// (the game's own state for it: checkNextActionFromButton then swings the bottle in his hand, procBottleSwing_init with
// 0, on its button: a full swing of the hand presses it, g_bottleSwing). A swing of the bottle already in hand (0), the
// other bottles and third person are the game's. WWHD_VR_BOTTLE_TAKEOUT_SWING=1: swung on taking it out, as the game does
namespace vr::game {
bool bottle_takeout_held(Cpu* c) {
    static const bool swing = [] {
        const char* e = std::getenv("WWHD_VR_BOTTLE_TAKEOUT_SWING");
        return e && *e == '1';
    }();
    const uint32_t link = c->r[3];
    if (swing || c->r[4] != 1 || !link || !first_person_play() || g_thirdPerson.load()) return false;
    const Cpu saved = *c;
    guest_call(c, GC(0x023DC7AC), {link, 0});                 // daPy_lk_c::deleteEquipItem(this, 0)
    guest_call(c, GC(0x023DF0FC), {link, kItemEmptyBottle});  // daPy_lk_c::setBottleModel(this, EMPTY_BOTTLE)
    *c = saved;
    static int logged = 0;
    if (logged++ < 20)
        LOG("[vr] empty bottle: taken out held, not swung (first person: a full swing of the %s hand swings it; held item "
            "0x%X, model %08X; WWHD_VR_BOTTLE_TAKEOUT_SWING=1: swung at once, as the game does)",
            aim_side(config(), kItemEmptyBottle) ? "right" : "left", unsigned(ld16(link + kEquipItem)), ld32(link + kEquipModel));
    return true;
}
}  // namespace vr::game
extern "C" void f_023EDD9C_orig(Cpu* c);
extern "C" void hook_023EDD9C(Cpu* c) {  // daPy_lk_c::procBottleSwing_init(this, newItem)
    if (vr::game::bottle_takeout_held(c)) {
        c->r[3] = 1;  // (its result: the procedure began; checkNewItemChange returns after it either way)
        return;
    }
    f_023EDD9C_orig(c);
}
extern "C" void f_023EFF20_orig(Cpu* c);
extern "C" void hook_023EFF20(Cpu* c) {  // daPy_lk_c::checkNextActionFromButton
    vr::game::leaf_takeout_held(c->r[3], c);
    f_023EFF20_orig(c);
}
