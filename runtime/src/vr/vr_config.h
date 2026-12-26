// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// VR settings (docs/VR_CONTROLS.md): saved with the other settings as "vr.*" key=value lines
// (hostui::get / hostui::set, the form motion.h uses for "gyro.*"). Every value is validated and clamped;
// an unknown key or an unreadable value keeps the default, so a damaged settings file never stops the game.
#pragma once
#include <atomic>
#include <initializer_list>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "../platform/quest_theater.h"
#include "vr_dynres.h"
#include "vr_handheld.h"
#include "vr_near_head.h"
#include "vr_headset.h"
#include "vr_god_hands.h"
#include "vr_framesynth.h"
#include "vr_upscale.h"

namespace vr {

enum class Turn : int { Snap = 0, Smooth = 1 };
enum class MoveDirection : int { Head = 0, LeftHand = 1 };
enum class Posture : int { Standing = 0, Seated = 1 };
// the GamePad screen in the headset: a panel while its menus are open, always, never, or (Handheld) a handheld device
// drawn from either hip (docs/VR_HANDHELD_GAMEPAD.md), with the panel still shown for the menus opened by a button
enum class GamePadScreen : int { Menus = 0, Always = 1, Off = 2, Handheld = 3 };
// where the menu panel goes: where the head looks when it opens (then fixed in the room), locked to the head,
// or straight ahead of the tracking space's forward direction (the recentred direction)
enum class MenuPlacement : int { Gaze = 0, Head = 1, Front = 2 };
// vr.eyeCrop (docs/VR_MENU.md, "Double vision on Linux"; "Bubble vision on Quest and VDXR"): each eye submitted as
// only the part of the symmetric image that shows its own field of view, with that part's exact field of view (the
// display's projection), or the whole symmetric image for the runtime to reproject. Auto: cropped everywhere except
// SteamVR on Windows (which reprojects the whole image right); on, off (the default): always, never. With each eye drawn
// with its own projection (the default, vr::own_eye_projection) the whole image is the eye's field: nothing to crop; it
// matters only with WWHD_VR_EYE_PROJECTION=shared
enum class EyeCrop : int { Auto = 0, On = 1, Off = 2 };
inline bool eye_crop_on(EyeCrop m, bool onLinux, bool steamvr) {  // (not "linux": a macro on Linux)
    return m == EyeCrop::On || (m == EyeCrop::Auto && (onLinux || !steamvr));
}
enum class WheelButton : int { X = 0, Y = 1, R = 2 };
// a PC VR build (Windows, desktop Linux), not a standalone headset's (Android: Quest, Steam Frame - Lepton; Linux arm64:
// Steam Frame - Native): VR upscaling, frame synthesis and dynamic resolution are off there by default (the user's
// choice, 2026-11-03), each still choosable
#if defined(__ANDROID__) || (defined(__linux__) && defined(__aarch64__))
inline constexpr bool kPcVrBuild = false;
#else
inline constexpr bool kPcVrBuild = true;
#endif
// a Quest (the Android build on a Meta Quest; not the Steam Frame's Android layer), at run time
inline bool quest_headset() {
#ifdef __ANDROID__
    return quest_theater::device();
#else
    return false;
#endif
}
// (format 33, vr_headset.h) a Quest 3 or Quest 3S, by the device's own model (Android's ro.product.model): 90 Hz with
// Capped 30 FPS by default (format 35); frame synthesis Auto as every Quest (format 38)
inline bool quest3_family() {
#ifdef __ANDROID__
    if (!quest_theater::device()) return false;
    std::string m = quest_theater::product_model();
    for (char& ch : m) ch = char(std::tolower((unsigned char)ch));
    return m.find("quest 3") != std::string::npos || m.find("quest3") != std::string::npos;
#else
    return false;
#endif
}
// a Steam Frame build (Native: Linux arm64; Lepton: its Android flavor), whose defaults may differ from a Quest's
#if defined(WWHD_STEAM_FRAME_NATIVE) || defined(WWHD_STEAM_FRAME_LEPTON) || (defined(__linux__) && defined(__aarch64__) && !defined(__ANDROID__))
inline constexpr bool kSteamFrameBuild = true;
#else
inline constexpr bool kSteamFrameBuild = false;
#endif
// Steam Frame - Native (Linux arm64, not the Android layer)
#if defined(WWHD_STEAM_FRAME_NATIVE) || (defined(__linux__) && defined(__aarch64__) && !defined(__ANDROID__))
inline constexpr bool kSteamFrameNativeBuild = true;
#else
inline constexpr bool kSteamFrameNativeBuild = false;
#endif
// the frame rate drawn for the headset, by meaning (docs/VR_FRAME_RATE.md; interp_pacing.h VrFrameMode): unlocked (as
// fast as the headset shows evenly and the computer draws), capped at the refresh rate (Full: 90 fps at 90 Hz), at
// half of it (Half: 45 fps at 90 Hz), or auto (full while its frames fit, else half). Original (the game's own 30 fps)
// is read from older settings only and becomes Half. The game logic stays at 30 steps a second in each
enum class FrameRate : int { Unlocked = 0, Half = 1, Original = 2, Auto = 3, Full = 4 };  // (= pacing::VrFrameMode)
// the headset refresh rates the settings offer (Hz); the one asked for at the start where the runtime lets the game
// choose (XR_FB_display_refresh_rate), and the one the frame-rate caps are named after
inline constexpr int kRefreshRates[] = {60, 72, 80, 90, 120};
constexpr int kDefaultRefreshRate = 90;
// the refresh rate a headset starts at: 90 Hz. A Quest: 72 Hz with Capped 36 FPS and the runtime's frame synthesis
// making the frame between two (format 31, 2026-11-23, the user's choice: "make the quest 3 default 72hz and 36 fps and
// make sure frame synth works for it"); 90 Hz with Steady 30 FPS from format 21 to 30
constexpr int kQuestRefreshRate = 72;
// (format 35, 2026-11-27, the owner: "make quest 3 and 3s defaults 90hz and 30fps capped") a Quest 3 or Quest 3S at
// 90 Hz (with Capped 30 FPS, below: each frame three refreshes, 33.3 ms); the other Quests keep 72 Hz
inline int default_refresh_rate() {
    return quest3_family() ? 90 : quest_headset() ? kQuestRefreshRate : kDefaultRefreshRate;
}
// a refresh rate as one of kRefreshRates: within 0.6 Hz of one (runtimes report 89.9, 119.88, 59.94, 72.0: a rate
// rounded or in NTSC steps; 61 or 88 Hz are other rates), else 0
inline int supported_refresh_rate(float hz) {
    if (!(hz > 0)) return 0;
    for (int r : kRefreshRates)
        if (hz > r - 0.6f && hz < r + 0.6f) return r;
    return 0;
}

// The version of the vr.* settings ("vr.format"): written with them; older files (no key) read the same way
// 2: the shield-hand grip no longer on ZR (vr_bindings.h migrate_bindings); 3 to 5: the sword tilt's default
// -40 -> -10 -> +20 -> +45 (migrate_config); 8: the frame rate's default unlocked -> 90 fps; 9: the frame rate by
// meaning (full, half) and the refresh rate one of kRefreshRates; 10: the sword hand's trigger no longer on A
// (migrate_bindings: it opens the item wheel); 14: frame synthesis auto on a Quest (2026-11-04, a test build only);
// 15: off again there (the user's choice, the same day): a Quest's auto saved by format 14 back to off; 16: the menu
// zoom; 17: vr.renderScale the headset resolution (the eye pictures' size), not the headset images' size alone; 18:
// a standalone headset's default 0.55 -> 0.65; 19: ambient occlusion off by default on a Quest; 20: a Quest at 72 Hz,
// capped at half (36 fps), by default; 21: a Quest at 90 Hz with Steady 30 FPS (each frame three refreshes) by default; 22: foveation Medium by
// default on a Quest and Steam Frame - Native (High before); 23: Steam Frame - Native at 90 Hz with Capped 30 FPS by
// default; 25: a Quest's Headset resolution 0.70 by default; 24: "Move where you look" off by default (the left stick walks where the left controller points);
// 26: "Move where you look" on by default again; 27: foveation Low by default on a Quest (Medium before); 28: frame
// synthesis Auto on a Quest; 29: Steam Frame - Native foveation Low and edge smoothing (FXAA) on, as a Quest; 30: the
// GamePad screen's default the handheld GamePad (docs/VR_HANDHELD_GAMEPAD.md; "menus" saved before takes it); 31: a Quest
// at 72 Hz with Capped 36 FPS (frame synthesis making the frame between two) by default; 33: frame synthesis On by
// default on a Quest 3 and Quest 3S (Auto before; 72 Hz, Capped 36 as every Quest); 34: a Quest's field of view 0.75
// by default (0.85 before); 35: a Quest 3 and Quest 3S at 90 Hz with Capped 30 FPS by default (72 Hz, Capped 36 before);
// 36: frame synthesis Off by default on a Quest 3 and Quest 3S (On before; not used at 30 fps);
// 37: the Cyclos Hands' defaults the owner's settings (grab distance, selection forgiveness, throw, slap and thrust);
// 38: frame synthesis Auto by default on a Quest 3 and Quest 3S (Off before);
// 39: the blade's and hands' push defaults the owner's (strength 100, softness 0.9, slide 3; 2026-12-04);
// 40: Near-Object Head Correction off in every save (its menu option removed; 2026-12-24);
// 32: the item wheel by hand
// 0.35 m ahead of the eyes (0.5 before: "they need to reach too far")
constexpr int kSettingsFormat = 40;

// The defaults are the settings the project's VR port was tuned with in the headset (PS VR2, SteamVR; 2026-10-25)
// Headset resolution's quick choices (the VR menus' buttons beside the slider; 2026-11-09: 0.70 between the 0.65
// default and 0.75 on a Quest) and the slider's step: a value is kept to 0.05s so a controller's drag lands on one.
inline constexpr float kHeadsetResolutionPresets[] = {kPcVrBuild ? 0.75f : 0.65f, kPcVrBuild ? 1.0f : 0.70f,
                                                      kPcVrBuild ? 1.25f : 0.75f, kPcVrBuild ? 1.5f : 1.0f};
inline float snap_headset_resolution(float v) { return std::round(v * 20.0f) / 20.0f; }

struct Config {
    bool enabled = true;                // start in VR when an OpenXR runtime and headset are available
    Posture posture = Posture::Standing;
    float heightOffset = 0;             // metres added to the calibrated eye height (seated players: +)
    // True size (asked for by players, 2026-11-20: "they want to be their own size and height"): first person from your
    // own eye height above Link's feet, in his world at its scale (vr.unitsPerMetre), instead of from his eyes, about
    // 1 m up. A grown player stands taller than Link; his body and arms are not drawn, only his hands, free at the
    // controllers.
    // Your eye height is your measured stature's (vr.bodyStature) eye height, kept: not the headset's height at a
    // recentre, which sitting or a wrong floor changed (a seated player was made 230 cm tall, 2026-12-16).
    // Postures (crawling, swimming, climbing) still put the view at his eyes. docs/VR_FIRST_PERSON_CAMERA.md, "True size"
    // (2026-12-16) on with Body off too: your view at a height's eyes (True Height or the height set), only your hands
    // drawn; off only with Toon Link VRIK (his own eyes). On by default: Body off is the default
    bool trueSize = true;
    float playerHeight = 1.70f;         // metres: no longer used by True size (vr.bodyStature, measured, replaced it)
    // metres: your stature, measured in the game from your arms held straight out to the sides (body::ArmsOutMeasure),
    // or from your standing eye height when the floor agrees with it; 0 before the first measurement (an average adult's,
    // body::kAverageStature, is used). Kept between sessions; only a new measurement changes it
    float bodyStature = 0.0f;
    // (2026-12-16, the owner) Real VRIK (vr.trueSize: a person's proportions, the view at that body's eyes) is the same in
    // every way but its height: True Height on, your actual height (vr.bodyStature, measured); off, vr.bodyHeight, set
    // with its slider (Link's own height, 1.22 m, to begin with). Toon Link VRIK (vr.trueSize off) is Link's own body
    bool trueHeight = false;  // (Manual at Link's own height to begin with, the owner: "starting at links height")
    float bodyHeight = 1.22f;
    float unitsPerMetre = 100;          // game units per real metre (Link is about 1.2 m tall); see matchLinkBody
    // the world scaled to Link's body: game units per metre = Link's arm over yours (vr.realArmLength), so your hands
    // are drawn where they are and his arms reach as far as yours; off: vr.unitsPerMetre
    bool matchLinkBody = false;
    bool leftHanded = false;            // sword in the left hand, shield in the right
    Turn turn = Turn::Smooth;
    float snapDegrees = 30;
    float smoothDegreesPerSecond = 120;
    // the left stick's forward (the menus' "Move where you look", under Hide Link's arms): the head's heading (on) or
    // where the left controller points (off). On by default again since format 26 (2026-11-12, the user's choice; off
    // was the default in formats 24 and 25)
    MoveDirection moveDirection = MoveDirection::Head;
    float moveSpeed = 1;                // scale of the left stick before the game reads it (the game runs/walks)
    // the headset resolution (docs/VR_SETTINGS.md, "Headset resolution"): the eye pictures drawn at this share of the
    // runtime's recommended eye image (on a PC the headset's images too, a 1:1 copy). 1 on a PC; 0.65 on a standalone
    // headset (the user's choice, 2026-11-08: Quest 3 1092x1144 of 1680x1760, 1.4x the pixels its 0.75x internal
    // resolution drew, sharper for some GPU time), upscaled there
    // (format 25, 2026-11-12) 0.70 on a Quest: a player's Quest 3 held 28-30 fps there with the GPU savings (the user's
    // choice); other standalone headsets 0.65, PC VR 1
    float renderScale = kPcVrBuild ? 1.0f : quest_headset() ? 0.70f : 0.65f;
    float maxHeadOffset = 1.0f;         // metres the head may lean / walk away from Link before it is held back
                                        // (VR fork: 1 m, was 0.6; walls hold it shorter: vr_game.cpp g_wallLean)
    // first person: metres the view sits in front of (+) or behind (-) Link's eyes (the game's eye point; 0 = his eyes)
    float eyeForward = 0;
    bool startThirdPerson = false;      // normal play starts in the third-person view (the right stick click toggles)
    // first person: Link's body moves under your head when you lean or walk in your play space (while he stands or
    // walks on the ground; docs/VR_FIRST_PERSON_CAMERA.md "The body under the head")
    bool roomScale = true;
    // first person: the view turns round with Link during the spin attack and the Hurricane Spin (docs/VR_CONTROLS.md,
    // "Spin attacks"); off keeps the view still while he spins. On by default (2026-11-04)
    bool spinCamera = true;
    // Streaming optimal (docs/VR_STREAMING.md, 2026-11-05): on a streamed headset (Virtual Desktop, Air Link, Steam
    // Link, ALVR) at 72 or 80 Hz the game draws 72 or 80 fps, a frame on every refresh, instead of 60; the stream's
    // encoder gets a frame every refresh. No effect on a wired headset. Detect Headset sets it from the runtime
    bool streamingOptimal = false;  // (off by default: the user's choice, 2026-11-05; Detect Headset turns it on for a streamed headset)
    // Depth for Virtual Desktop (docs/VR_STREAMING.md, 2026-11-05): with Streaming optimal, on Virtual Desktop's own
    // runtime (VDXR) the game sends each eye's depth (XR_KHR_composition_layer_depth), so its frame smoothing (SSW) and
    // reprojection move the picture with head translation and depth when a frame is late or the network stalls. Not
    // while text, menus, the GamePad screen or the item wheel are shown (their quads went behind the scene in VDXR's
    // composition, 2026-11-03). Other runtimes: vr.frameSynthesis as before. Applies at the next start
    bool vdxrDepth = false;  // (off by default: the user's choice, 2026-11-05; Detect Headset turns it on for a streamed headset, 2026-12-01)
    // Automatic streaming settings (docs/VR_STREAMING.md, 2026-12-01, the owner's): a headset streamed to a PC, known by
    // name at the start, gets Streaming optimal for the session, and on VDXR Depth for Virtual Desktop; the two settings
    // above are not written. Changing either by hand turns this off (choose_streaming)
    bool streamingAuto = true;
    // the spin attack's and the Hurricane Spin's speed (docs/VR_CONTROLS.md, "Spin speed"): their animations' rate and
    // the Hurricane Spin's turn each step scaled together, so his model, his sword and the view's turn stay in step;
    // 1 the game's own (2026-11-04)
    float spinSpeed = 1.0f;
    // normal play: the game's HUD at the screen's edges drawn this share of the way from the view's centre to
    // them. The eye picture spans the headset's whole field (about 120 degrees); at its edges the HUD was outside what
    // the lenses show (docs/VR_HUD.md)
    float hudInset = 0.3f;  // 0.5 (corners about 43 / 34 degrees out) was still out of view in the headset
    float hudSize = 0.5f;   // and this share of its size: the game's size looked too large in the headset
    // sword grip: the blade's root in the controller's grip space (metres) and its tilt forward (degrees)
    float gripOffsetX = 0, gripOffsetY = 0, gripOffsetZ = -0.04f;
    // a weapon picked up from an enemy (the stick): moved in the controller's grip space (metres: +x right, +z towards
    // you) from where its handle is put at the hand; asked for in the headset, a little right and closer. Right-handed
    // play only (vr.leftHanded off), where they were set
    float stickOffsetX = 0.03f, stickOffsetY = 0, stickOffsetZ = 0.10f;  // (0.04, then 0.07: still too far out)
    // the shield moved in its own level frame (metres: +x right, +y up, +z towards you from its face) from its mirrored
    // place. Held flush with the body (settings format 11), the hand's fingers went through it (reported in the
    // headset): by default out in front of the fist, a little right and up, so its handle is in the hand (as set in the
    // headset). (Before format 12 it was in the controller's grip space, -0.13 z for the shield out of the back of the
    // hand.) Right-handed play only (vr.leftHanded off), where they were set
    // (2026-11-14: the user's own placement, set in the game's VR menu, made the default)
    float shieldOffsetX = 0.096f, shieldOffsetY = -0.016f, shieldOffsetZ = -0.004f;
    // the shield turned freely with its controller (asked for, 2026-11-12, with a video of the stiff shield: "unlocked
    // rotation on the wrist moving in and out and around"): its face where the controller points and its top along the
    // controller's top, so rolling and twisting the wrist turn it. Off: held flush with the body, its top straight up
    // and its face tilted at most 60 degrees (as before)
    bool shieldFreeRotation = true;
    // turn smoothing (docs/FRAME_INTERPOLATION_IMPLEMENTATION.md, change 3, stage 1; asked for, 2026-11-12): while the
    // view turns (a smooth turn, the view following Link round) and the game draws fewer frames than the headset shows
    // (Steady 30, 45 fps), the last frame is shown again on the refreshes between, turned by how far the view has turned
    // since it was drawn, so turning is as smooth as the headset's refresh rate. Off: the runtime shows the last frame
    // turned with the head only, the view's own turn stepping at the frame rate (as before). Off by default after its
    // headset run at Capped 45 (2026-11-12: "its worse now"): turning at 118 degrees/s it showed 127 frames again in 10 s
    // and the missed refreshes went from 10-36 to 147: a frame shown again took the slot a game frame wanted and delayed it.
    // On again the same day, planned right after each game frame (vr_vulkan.cpp planned_repeats)
    bool turnSmoothing = true;
    // steady hands while turning (docs/VR_HANDS_LAYER_PLAN.md, step 5; asked for, 2026-11-12): with Turn smoothing, Link's
    // hands, sword, shield and what he holds are sent to the headset as a layer of their own, so the refreshes between
    // the game's frames turn the world but not his hands. Only at 30 and 45 fps (Steady 30, Capped 45, Auto Mode when it
    // drops); never at a real 90. Off: his hands turn with the world (as before). On by default in every build (user,
    // 2026-11-13: "always on by default"; its cost on a standalone headset still to be measured, step 6)
    bool handsLayer = true;
    // (2026-12-03, the owner after trying them at 30 fps: "Head movement smoothing, Hold the body while turning, Movement
    // smoothing, all make things worse remove them") removed: vr.headSmoothing, vr.turnNearHold, vr.movementSmoothing
    // (an old value in a settings file is ignored)
    // Near-Object Head Correction (vr.nearHeadCorrection: off, basic, full; docs/VR_NEAR_HEAD_CORRECTION.md, asked for
    // 2026-12-24): at 30 fps, near things drawn where the eyes will be on each refresh a picture is shown on. On any
    // headset, by this setting alone. Off by default (the owner, the same day: the removed Head
    // movement smoothing, the same method, felt like it fought the head; tried the same day, worse on than off). No menu entry
    near_head::Mode nearHeadCorrection = near_head::Mode::Off;
    // A sharper picture on a Quest 3 or 3S (2026-12-24, vr_picture_detail.h), two switches, read at the start; nothing
    // elsewhere. The textures on there, the foveation off until its GPU cost is measured in a headset (the owner's
    // choices). No menu entry
    bool sharpTextures = quest3_family();  // vr.sharpTextures: texture levels for the enlarged picture (docs/VR_UPSCALING.md)
    bool foveationWholeField = false;  // vr.foveationWholeField: foveation's rings on the whole field (docs/VR_FOVEATION.md)
    // the drawn sword moved in the sword-hand controller's grip space (metres: +x right, +z towards you, along the fist)
    // from the game's grip mirrored onto the hand: its handle had sat a little out of the fist (reported in the
    // headset). Right-handed play only (vr.leftHanded off), where the game's grip is mirrored
    float swordOffsetX = 0.0f, swordOffsetY = 0.0f, swordOffsetZ = 0.03f;
    // the blade tilted up from where the controller points (OpenXR's aim pose; the line through the fist before
    // settings format 6). From the fist (44 degrees above where Touch-style controllers point) a forward thrust stood
    // the blade up into the face (reported in the headset)
    float gripPitchDegrees = 20;
    // the sword hand's wrist turned into line with the forearm (1) or as the controller holds the sword (0); the
    // sword turns with the hand (asked for in the headset: the wrist bent up to hold the sword)
    float swordWristStraight = 1.0f;
    // the Skull Hammer turned about its shaft from the controller's hold (0: its face away from the controller's top; 180,
    // the default: turned over, asked for in the headset so its flat end faces down; docs/VR_SKULL_HAMMER.md)
    float hammerRollDegrees = 180;
    float bladeLength = 0.85f;          // metres from root to tip of the drawn sword (Hero's Sword)
    // m/s of the hand: a swing starts (TPVR: 2.2; at the tip before format 6). 2.0 left most side slices unstarted
    // (in the headset: asked to be more sensitive)
    float swingStartSpeed = 1.6f;
    float swingEndSpeed = 0.8f;         // m/s of the hand: a swing ends
    float swingMinTime = 0.05f;         // s above the start speed before it counts (no flicks)
    float swingCooldown = 0.25f;        // s after a swing before the next may start
    // the game's attack (its animation and sound) only for a full swing, down, left to right or right to left (asked
    // for in the headset): once the hand has carried this far (metres) across (a side slice) or down (a chop).
    // Measured in the headset: side slices carried the hand 0.19 to 0.43 m, chops 0.24 to 0.49 m; 0.25 for both missed
    // many slices and some chops. swingFullDegrees and swingFullDistance are no longer used
    float swingAcrossDistance = 0.12f;
    float swingDownDistance = 0.15f;
    // a thrust (asked for in the headset: the sword drawn in, then pushed out): the hand carried this far (metres)
    // forward, mostly forward and along the blade, attacks with the game's forward thrust (procCutF). 0.10 (0.15 at
    // first: asked for lower in the headset, easier for people)
    float swingThrustDistance = 0.10f;
    float swingFullDegrees = 35.0f;
    float swingFullDistance = 0.2f;
    float hapticStrength = 0.6f;        // 0 = off
    bool cutsceneFollow = true;         // events: the game's camera position with head rotation (else flat)
    bool showBody = false;              // draw Link's whole model in first person (normally his head is hidden)
    // first person: Link's body not drawn, only his hands and what they hold (docs/VR_FIRST_PERSON_CAMERA.md, "Hiding
    // the body"); wins over showBody. On by default (the user's choice, 2026-11-04)
    bool hideBody = true;
    // first person: Link's arms not drawn, his hands are (and what they hold): each arm folded into its hand (docs/
    // VR_FIRST_PERSON_CAMERA.md, "Hiding the arms"); with hideBody or on its own. On by default (2026-11-04)
    bool hideArms = true;
    // (body IK, docs/VR_BODY_IK.md; experimental, off by default until tried in the headset, 2026-12-16) first person,
    // standing: his drawn legs face the way your body does (turning only past 30 degrees of your view), his chest turns
    // towards your head and hands and his head faces where you look. Only the drawing: his facing in the game (where he
    // swings, what A talks to) is unchanged
    bool bodyIk = false;
    // (docs/VR_HANDS_LAYER_PLAN.md; asked for, 2026-11-13) with Link's hands in their own layer: the game's shadows drawn
    // on him (his body, hands and what they hold). Off: none are, his own shadow on the ground stays. Off by default in
    // every build (user, 2026-11-13) until the background's shadows on him with it on are fixed (headset runs)
    bool shadowsOnLink = false;
    // the game's screen effects in the headset (docs/VR_SCREEN_EFFECTS.md); on is the original picture, off the default
    // (asked for after the headset test, 2026-10-30). The screen blur (Swift Sail, some attacks: the last frame laid
    // over the new one, zoomed) and the bloom (the glow round bright light; the game's Bloom strength setting still
    // scales it when on)
    bool screenBlur = false;
    bool bloom = false;
    // the heat haze (Dragon Roost, lava rooms, hot ground: the particles that bend the picture behind them, draw group 4;
    // vr_ui.h draws_particle_group), off by default like the two above
    bool heatHaze = false;
    // the game's depth of field (agl DepthOfField, interp_fx.cpp hook_027824A8): its near and far blur, off in the
    // headset by default like the three above (asked for, 2026-11-06: stereo already gives the depth, and the blur stays
    // where the game focuses, not where you look). Only the blur: the same effect's colour control (the sealed Hyrule's
    // grey), vignetting (the telescope) and distortion are kept
    bool depthOfField = false;
    // the game's ambient occlusion (the soft shading under characters and in corners: PS 44BDFD00, gfx/vulkan draw.cpp
    // and shaders.cpp): on by default (asked for, 2026-11-06: a toggle, "not on by default for now"); off, its pass
    // writes no occlusion and skips its depth taps (GPU time per eye), the sun's shadows unchanged. Off by default on a
    // Quest (the user's choice, 2026-11-10: the GPU is the limit there), still choosable
    bool ambientOcclusion = !quest_headset();
    // the sun's lens flare (dKyr_drawLenzflare, interp.cpp hook_02570210: its rays, rings and glow over the picture,
    // transparent quads across much of both eyes when looking near the sun). Off by default on a Quest (2026-11-11, the
    // user's choice: fewer expensive effects where the GPU is the limit), on elsewhere; the sun itself is drawn either way
    bool lensFlare = !quest_headset();
    // the sun's shadow map (the HD version's sun atlas: three cascades, its casters drawn into each, gfx/vulkan draw.cpp
    // sun_atlas_target): off, none of its draws are drawn; the game still clears the map each frame, so nothing casts a
    // sun shadow and everything is lit. Off by default on a Quest 3 and Quest 3S (2026-11-26, the owner's choice, to
    // measure the frame rate without it: a Quest 3S log had 1,200 to 2,900 of its draws a frame and the render thread
    // waiting 8 to 10 ms a frame for them), on elsewhere
    bool sunShadows = !quest3_family();
    // the draw distance (aspect.cpp stereo_clipper, docs/VR_PERFORMANCE.md "Draw distance"): the share of the game's own
    // culling distance (mDoLib_clipper's far plane) things are drawn to: actors, the islands' scenery, grass and trees
    // past it are not drawn. The projection's far plane is unchanged. 0.7 on a Quest (2026-11-11, the user's choice:
    // less detail in the distance where the GPU is the limit; Steam Frame - Native too, format 23), the game's whole
    // distance elsewhere
    float drawDistance = (quest_headset() || kSteamFrameNativeBuild) ? 0.7f : 1.0f;
    // the field of view drawn (docs/VR_EYE_PROJECTION.md "Field of view", vr.cpp fov_scale): each eye's field narrowed
    // to this share of its tangents, the eye pictures by as much (the same sharpness, fewer pixels), the rest black.
    // 0.75 .. 1 in steps of 0.05, the launcher's slider, applied at the session's start. 0.75 on a Quest since format 34 (0.85 from 2026-11-12, the
    // user's choice, AstroQuest's default), 1 elsewhere; always 1 in PC VR (not offered there)
    // (format 34, 2026-11-25, the owner: "set FOV default to 75% now") 0.75 on a Quest (0.85 before)
    float fieldOfView = quest_headset() ? 0.75f : 1.0f;
    bool trackedSword = true;           // draw the sword at the tracked hand (else where Link's animation holds it)
    // TPVR's physical sword: while the sword hand swings (swingStartSpeed), the blade cuts and hits along its tracked
    // path without the game's attack animation; full swings still play the game's attack
    bool physicalSword = true;
    // (2026-12-03, asked for: "create a toggle in sword settings VR to turn off upward swings") the physical sword's
    // upward swings (the blade moving more up than across or forward): off, they do not cut
    bool swordUpwardSwings = true;
    // (2026-12-03, asked for again) an upward swing cuts only this fast (m/s at the blade's measuring point, the swing's
    // peak so far) with the edge leading: the blade turned from edge-on to its motion by at most swordEdgeDegrees.
    // Otherwise it does not cut (the blade's push still moves what it touches)
    float swordUpwardHitSpeed = 7.0f;
    float swordEdgeDegrees = 45.0f;
    // (2026-12-03, asked for: "when the player presses the blade against an enemy, the enemy must physically move out of
    // its way"; vr_blade_push.h) the blade pushes the bodies it is inside of, every step, whether it hits or not: by the
    // game's own push (the actor moves in its next execute and checks walls itself), its weight taking its share
    bool swordPush = true;
    // the player's strength in the push (2026-12-03, the owner: the enemies' weights stay the game's, our push is made
    // stronger) (50 since 2026-12-03: the owner, "i think push strenght of 50 works"; 0 to 100). Since 2026-12-04
    // (vr_blade_push.h): strength / 50 times the player's press force (50 at 50: a light enemy follows the blade, the
    // heaviest class holds until about 60) and the sword arm's mass in a strike
    // (100, softness 0.9 and slide 3 since 2026-12-04: the owner's own settings made the defaults, "make my current
    // settings for pushing (sword and hand) the defaults")
    float swordPushStrength = 100.0f;
    // (2026-12-03, asked for: "i want to feel a small vibration when i push") the sword hand's vibration while the blade
    // pushes an enemy (0 off .. 1; stronger with a harder push)
    float swordPushHaptic = 0.2f;
    float swordPushSoftness = 0.9f;  // the blade sinks in more before the enemy follows (0: each kind's own, 0.9: very soft)
    // (2026-12-04, the owner's spec "Audit and Fix Physical Sword Pushing"; vr_blade_push.h) the push's physics: the
    // ground's friction on a pushed enemy's slide (m/s^2: higher stops it sooner and needs a harder press to start it),
    // the share of an upward strike's speed that lifts a grounded enemy (0: none; it always comes back down to the floor),
    // and the sword arm's effective mass in a strike (times a light enemy's: a swing's impulse)
    float swordPushSlide = 3.0f;
    float swordPushLift = 1.0f;
    float swordPushImpact = 1.5f;
    bool swordPushDebug = false;     // the deepest contact and its push drawn on the second beam
    // (2026-12-04, the owner: "lets allow links hands to allow physically push things like the sword does, we can use the
    // same force metrics there") Link's hands push as the blade does (vr_blade_push.h: the same contact, force, floor
    // and immovable rules, the same settings), and press push blocks the game's way
    bool handPush = true;
    // (2026-12-03) the blade pressed into an enemy: a swing starting there cuts only this fast (m/s), else it pushes
    float swordPressCutSpeed = 6.0f;
    // (docs/VR_SWORD_COMBAT_PLAN.md) sword hits' haptics by the blade's speed where it struck (vr_sword_motion.h); off:
    // one pulse of hapticStrength for every hit, as before
    bool swordImpactHaptics = true;
    // m/s of the blade three quarters of the way to its tip: as fast or faster arms the physical sword (its hits) even
    // when the hand moves slower than swingStartSpeed (a swing from the elbow or wrist); 0: the hand's swings only.
    // The game's attack animations still start from the hand's swing (vr_sword_motion.h blade_arm)
    // (4.5 since 2026-11-20 with swordSwingDistance: a light flick reached 3 m/s and Link yelled, reported in the
    // headset; BladeSwing, vr_sword_motion.h)
    // (6.0 since 2026-12-03, the owner's log: small slow wrist flicks peaked at 4.5-5.9 m/s over 0.30-0.33 m and hit,
    // deliberate swings at 6.3-11.9; "small slow wrist flicks were registering as hits")
    float physicalSwordSpeed = 6.0f;
    // metres the blade's measuring point (three quarters to its tip) must travel at that speed before a swing counts
    // (its hits armed, Link's voice): a real swing, not a light movement of the hand. With vr.swordPlayerOnly
    float swordSwingDistance = 0.30f;
    // (2026-11-20, asked for with a video: "moving your arm normally makes link yell ... the yell should only happen on
    // real swings", "only plays when you swing a bit harder") m/s the blade's measuring point must reach in a real swing
    // before Link yells: the swing cuts from vr.physicalSwordSpeed, the yell only once it is this hard. Once a swing,
    // when its peak gets there. 0: every real swing, as before
    float swordVoiceSpeed = 7.0f;
    // (2026-11-20, asked for: "when motion controls are swinging all swings and hits need to be done by the player ...
    // like a real sword") first person with the sword: no swing presses the game's attacks (B, its cuts, the jump
    // attack, combo resets, queued swings); the tracked blade cuts where it goes, locked on too. The game's moves stay
    // on their buttons (asked for: "parry and spin and b attacks should stay"): B attacks, A parries (the finishing cut
    // the game's, started by your swing), the spin attack. Off: swings play the game's attacks as before
    bool swordPlayerOnly = true;
    // m/s of the blade where it struck: a physical-sword hit this fast or faster gets a finishing cut's power (2, the
    // game's normal cut 1). 0: off (the game's own power for every hit)
    // (10 since 2026-11-20, the player-only sword: the first headset test's hits struck at 2.3 to 22.7 m/s)
    float swordStrongHitSpeed = 10.0f;
    // (diagnostics) once a second, the sword's motion as measured: samples, their rate, the tip's peak speed
    bool swordDebug = false;
    // the item wheel (docs/VR_ITEM_WHEEL.md): opened by the sword hand's trigger or the off hand's grip over its shoulder;
    // the item goes on itemWheelButton (X: the off hand's primary button)
    bool itemWheel = true;
    // chosen by moving the hand that opened it onto the item, taken by letting go of the trigger or grip (off: chosen with
    // the right stick, taken by letting go of the trigger or by pulling the arm forward, as before 2026-11-22)
    bool itemWheelHand = true;
    // the off hand's grip over its shoulder: off (the default since 2026-11-22), it takes out the last item Link held
    // out (its button pressed, as the wheel's choice is); on, it opens the item wheel as before. The sword hand's trigger
    // opens the wheel either way
    bool shoulderItemWheel = false;
    float itemWheelDistance = 0.35f;  // m: choosing by hand, the wheel this far ahead of the eyes (0.5 until format 32)
    // the body follows the head (docs/VR_BODY_FOLLOW.md): standing in first-person play, Link turns to face where you
    // look once your head has turned this far (degrees) from his body, and turns until within 5 degrees of it
    float bodyFollowDegrees = 30.0f;
    WheelButton itemWheelButton = WheelButton::X;
    bool debugCollision = false;        // VR collision visualisation (development)
    // the GamePad window on the desktop while a VR session runs (the headset shows the GamePad screen as a panel);
    // presenting it took 8.6 ms of every VR frame (docs/VR_PERFORMANCE.md)
    bool desktopGamePad = false;
    // menu scenes (title, file select): their camera this much farther from what it frames and their layouts
    // drawn this much smaller (1.5 = 50 % farther); gameplay is never affected. 3 since 2026-11-04 (format 16): at 2
    // the file select was too wide to see whole in the headset (the conversations' text has been at 3 since its own)
    float menuZoomOut = 3.0f;
    // events (cutscenes): the game's camera this much farther from what it frames (1 = as the game frames it)
    float cutsceneZoomOut = 1.0f;
    // events and conversations: the TV's text and textboxes drawn this much smaller around the view's centre (as if
    // that much farther), and moved up (+) or down (-) by this share of the half view height
    float textZoomOut = 3.0f;           // a third of the size: 1.6 and then 2 were still large in the headset
    float textHeight = 0.05f;           // near the middle of the view, slightly below it (+0.2 was too high)
    // conversations in first person (docs/VR_CUTSCENE_TEXT.md, "Conversations in first person"): the view stays at
    // Link's eyes (not the game's camera), and the text box stays in the world where you looked when it began
    bool firstPersonTalk = true;
    // its text box follows your head, as every other text does (the default, the owner's, 2026-11-29); off: it stays in the
    // world where you looked when the conversation began
    bool talkTextFollow = true;
    // the telescope's eyepiece (the game's mask, its zoom gauge and stick prompts) drawn at this share of its full size,
    // centred, as the Picto Box's viewfinder; the eye picture around it is black (docs/VR_TELESCOPE.md). (Until
    // 2026-11-14 a share of the size that covers the eye, 0.85: the gauge and prompts were outside the lenses' view)
    // (0.50 since 2026-11-14 in the headset: at 0.70 its controls still could not all be read)
    float telescopeSize = 0.50f;
    // the Picto Box's viewfinder (its frame, zoom gauge, count and prompts) drawn at this share of its full size,
    // centred; the photo is the part inside the frame, so it shrinks with it (docs/VR_PICTO_BOX.md). Full size put
    // the zoom gauge outside what the lenses show
    float pictoBoxSize = 0.70f;
    // the wrist HUD (docs/VR_WRIST_HUD.md): the hearts on top of the left wrist, the item buttons underneath it, the
    // magic bar on top of the right wrist, the rupees underneath it, each switched on or off; placed from the controller's grip, wristHudAlong
    // metres towards the elbow and wristHudLift metres off its axis, drawn at wristHudScale of their size
    bool armHearts = true, wristItems = true, wristRupees = true, wristMagic = true;
    float wristHudAlong = 0.07f, wristHudLift = 0.035f, wristHudScale = 1.0f;
    // the menu panel (the GamePad screen: pause, item, map and bag menus); its own settings, not the camera's
    GamePadScreen gamepadScreen = GamePadScreen::Handheld;
    MenuPlacement menuPlacement = MenuPlacement::Gaze;
    float menuDistance = 1.4f;          // metres from the head to the panel (headset: 1.7 looked small, 1.1 too close)
    float menuHeight = -0.08f;          // metres above (+) or below (-) eye level
    float menuScale = 1.0f;             // times the base width of 0.8 m
    float menuCurvature = 0.0f;         // 0 flat .. 1 curved around the head (runtimes with cylinder layers)
    // the handheld GamePad (vr.gamepad.*, docs/VR_HANDHELD_GAMEPAD.md; gamepadScreen Handheld): see vr_handheld.h
    // HandheldConfig for each one's meaning; handheld_config() below gathers and checks them
    bool gamepadEnabled = true, gamepadHolster = true, gamepadTouch = true, gamepadHaptics = true;
    float gamepadLeftHip[3] = {-0.20f, -0.62f, 0.02f}, gamepadRightHip[3] = {0.20f, -0.62f, 0.02f};
    float gamepadHolsterHeight = 0.0f, gamepadHolsterRotation = 20.0f;
    float gamepadReachRadius = 0.16f, gamepadPullDistance = 0.04f, gamepadSensitivity = 1.0f;
    float gamepadZoneScale = 1.0f;
    // God Hands (docs/VR_GOD_HANDS_PLAN.md): the player's translucent hands in the boat's Free Roam Camera
    bool godHands = true;
    float godHandsOpacity = 0.45f, godHandsScale = 1.3f;
    float godHandsHoldDrop = 40.0f, godHandsHoldOut = 150.0f, godHandsThrowScale = 1.96f;
    float godHandsReachLeft = 60.0f, godHandsReachRight = 60.0f;
    // the finger's ray tilted down (degrees) and a slap's swing (m/s across the view; across over out): vr_god_hands.h
    float godHandsRayPitch = 30.0f, godHandsSlapSpeed = 0.5f, godHandsSlapAcross = 1.0f;
    float godHandsThrustSpeed = 0.8f, godHandsThrustForward = 0.72f;  // a thrust's forward speed (m/s) and share
    // the God Hands' targeting (vr_god_hands.h TargetingConfig): the tolerance past a target's outline (degrees), how far
    // the locked one is kept (times its outline), a switch's margin and time, an acquisition's time, the ray's fades (s)
    float godHandsTargetTolerance = 10.0f, godHandsTargetKeep = 1.15f, godHandsTargetSwitchMargin = 0.25f;
    float godHandsTargetSwitchTime = 0.08f, godHandsTargetAcquireTime = 0.0f;
    float godHandsTargetFadeIn = 0.08f, godHandsTargetFadeOut = 0.12f;  // vr.gamepad.holster.zoneScale: the grab zone's size (vr_handheld.h in_grab_zone)
    float gamepadGripOffset[3] = {0.142f, 0.0f, 0.009f};  // (0.15, 0, 0.026 on the first design's horns)
    float gamepadFingertip[3] = {0.0f, -0.025f, -0.085f}, gamepadTouchOffset[3] = {0, 0, 0};
    float gamepadTouchContact = 0.0f, gamepadFingerRadius = 0.006f;
    float gamepadGripRotation = 0.0f, gamepadScale = 1.25f, gamepadTouchSensitivity = 1.0f, gamepadReturnDistance = 0.14f;
    float refreshRate = float(default_refresh_rate());  // Hz, one of kRefreshRates: asked of the headset (XR_FB_display_refresh_rate)
    // switch frame interpolation on for the session if it is off (the rates above 30 fps need it). On by default: briefly
    // off on 2026-11-12, then on again the same day (the user's choice: 90 fps needs it; at 30 and 45 every frame shows
    // two or three times and ghosts whatever smooths it)
    bool autoFrameRate = true;
    // vr.frameRate: full (the refresh rate: 90 fps at 90 Hz), half, unlocked, auto. (VR fork) Auto Mode by default:
    // capped at the refresh rate while its frames fit, else at half (was full)
    // On a Quest capped at half the refresh rate: 36 fps at its default 72 Hz (the user's choice, 2026-11-11)
    // (a Quest and Steam Frame - Native: Capped 30 FPS, steady at 90 Hz; the Frame since format 23, the user's choice)
    // (a Quest: Capped 36 FPS at its 72 Hz since format 31, 2026-11-23, the user's choice; frame synthesis, Auto there,
    // makes the frame between two: vr_vulkan.cpp paces the game at half the refresh rate while frames carry motion vectors)
    // (format 35) a Quest 3 or Quest 3S: Capped 30 FPS at its 90 Hz (a Quest 3S player's logs at 72 Hz, Capped 36: frames
    // 27.8 and 41.7 ms in turn and the game time per frame 0.33 to 1.83 steps, the in-between frames over their time)
    FrameRate frameRate = quest3_family() ? FrameRate::Original
                        : quest_headset() ? FrameRate::Half : kSteamFrameBuild ? FrameRate::Original : FrameRate::Auto;
    // vr.upscaler (docs/VR_UPSCALING.md, vr_upscale.h): auto (the best the device offers: Quest Super Resolution, DLSS
    // on an NVIDIA RTX PC, else SGSR1 where the eye picture is upscaled), off, sgsr1, superResolution, dlss, and by
    // choice only sgsr2 and fsr1
    upscale::Mode upscaler = kPcVrBuild ? upscale::Mode::Off : upscale::Mode::Auto;  // (PC VR: off by default)
    // vr.foveation (docs/VR_FOVEATION.md, gfx/vulkan/foveation.cpp): fixed foveated rendering on the two-eye passes, the
    // edges of each eye shaded in 2x2 (and 4x4) blocks: 0 off, 1 low, 2 medium, 3 high. Medium on a Quest and on Steam
    // Frame - Native (2026-11-11, the user's choice, High until the shading rate maps are seen in a headset: format 22),
    // off elsewhere; only where the GPU supports it (the start's log says). Low on a Quest since format 27 (2026-11-12,
    // the user's choice: a Quest 3S player saw the picture pixelated, and Medium shaded 69% of each eye in 2x2 blocks
    // with the GPU busy half of the time at 30 fps)
    // Low on Steam Frame - Native too since format 29 (2026-11-14, the user's choice: the Quest's)
    int foveation = (quest_headset() || kSteamFrameNativeBuild) ? 1 : 0;
    // vr.desktopView (2026-11-12, the user's choice; SteamVR's VR View choices): what the desktop window shows while the
    // headset plays, on a PC: 0 the left eye (as before), 1 the right eye, 2 both eyes side by side, 3 nothing (black;
    // the window's picture not composed), 4 / 5 both eyes, left / right dominant (SteamVR's: one picture of both eyes'
    // fields, the dominant eye's with the other blended in, wider than one eye's). vr.desktopViewFill: the eye picture fills the window, its edges cropped,
    // instead of the whole picture with black bars. Only the window: the headset's pictures are not changed
    int desktopView = 0;
    bool desktopViewFill = false;
    // SGSR1's edge sharpness, 1 (soft) .. 2 (Qualcomm's default); 1.5 on the Steam Frame (2026-11-03: 2 may halo the
    // game's dark outlines; docs/diagnosis/STEAM_FRAME_VR_OPTIMIZATION_AUDIT.md section 6)
    float upscaleSharpness = kSteamFrameBuild ? 1.5f : 2.0f;
    // CAS's sharpness (vr.upscaler cas, the Quest's auto since 2026-11-11), 0 (soft) .. 1 (AMD's strongest); 0.5
    float casSharpness = 0.5f;
    // (2026-11-12) edge smoothing (FXAA) in the CAS pass, before its sharpening: the Quest draws without anti-aliasing,
    // every edge stair-stepped (a player's report). On by default on a Quest (the user's choice), off elsewhere
    // On Steam Frame - Native too since format 29 (2026-11-14, the user's choice: CAS is its Auto upscaler as a Quest's)
    bool casFxaa = quest_headset() || kSteamFrameNativeBuild;
    float fsrSharpness = 0.2f;          // FSR 1's RCAS: stops of reduction, 0 (sharpest) .. 2 (AMD's samples: 0.2)
    // vr.frameSynthesis (docs/VR_FRAME_SYNTHESIS.md, vr_framesynth.h): auto (the runtime's frame synthesis on a
    // standalone headset that offers it, the game at half the refresh rate; depth for reprojection elsewhere), off, on.
    // Applies at the next start (the runtime's extensions are chosen when VR starts)
    // Off by default (the user's choices of 2026-11-03): PC VR; the Steam Frame until it is tested there (a player's
    // run with it smeared and tore, and QuakeVR's Frame port ships it off after artifacts). Off on a Quest too
    // (2026-11-04: auto there for one test build, then off again by the user's choice). Every choice stays choosable.
    // 2026-11-13: Auto by default on a Quest (the user's choice, after a Quest 3 player's run with it on felt good to
    // them: about 21 fps drawn, shown about twice as smooth, the GPU 86-98% busy); still off on PC VR and the Steam Frame
    // (format 33, 2026-11-25, the owner: "make it 72hz and capped 36fps with frame syn on") On for a Quest 3 and Quest
    // 3S at their 72 Hz, Capped 36: Meta's synthesis (half the refresh rate) makes the frame between two. A Quest 3S's log
    // with it off had frames 2 and 3 refreshes apart in turn (the render thread at 23 to 37 ms of 27.8)
    // (format 36, 2026-11-27, the owner: "turn it off by default because its not compatible with 30fps mode") Off for a
    // Quest 3 and Quest 3S, now at 90 Hz, Capped 30 by default (format 35): Meta's synthesis makes frames only at half the
    // refresh rate (45 at 90 Hz), so at 30 it was held anyway (vr_framesynth::set_held) and the refresh filling made the
    // refreshes between frames. Still choosable (F1 > VR); the other Quests keep Auto
    // (format 38, 2026-11-28, the owner: "for quest 3 make frame syn default setting to auto") Auto for a Quest 3 and
    // Quest 3S too, as the other Quests. At their 90 Hz, Capped 30 it is still held (above): it works at half the
    // refresh rate only
    framesynth::Mode frameSynthesis = quest_headset() ? framesynth::Mode::Auto : framesynth::Mode::Off;
    // vr.dynamicResolution (docs/VR_DYNAMIC_RESOLUTION.md, vr_dynres.h): off, quality, balanced, performance, custom;
    // Custom's range (of the internal resolution, linear), GPU target (busy %) and settle time (s). Applies at once
    dynres_vr::Mode dynamicResolution = dynres_vr::Mode::Off;  // (off everywhere by default)
    float dynresMin = 0.75f, dynresMax = 1.0f, dynresGpuTarget = 90.0f, dynresSettle = 2.0f;
    EyeCrop eyeCrop = EyeCrop::Off;  // (vr.eyeCrop, above): not needed with each eye's own projection; applies from the next frame
    float stickDeadZone = 0.15f;        // radial dead zone of the controllers' sticks
    // conducting with the Wind Waker (docs/VR_WIND_WAKER.md): the hands also play it, each where it is held from where
    // it was when conducting began (the left hand the notes, as the left stick; the right the beat, as the right stick),
    // a direction once it is batonHandReach metres out that way (held until it is back within 60 % of that)
    bool batonHands = true;
    float batonHandReach = 0.12f;
    // (asked for, 2026-11-14) first person: the song starts by itself 1.5 s after the Wind Waker is raised or the song is
    // back at its start (a new beat, a measure ended), as if its first note had been played (vr_game.cpp baton_auto_start).
    // Off (the default): the game's own, the song starts with the first note
    bool batonAutoStart = false;  // (off by default, asked for 2026-11-14)
    // (2026-11-14) the layouts while Link conducts (the bar of notes and beat, a song's message) at this share of their
    // size, as if farther away: at full size they were too close to read whole
    float batonUiSize = 0.60f;
    bool armIK = true;                  // Link's arms follow the controllers
    // Link's arms reach where the controllers are: the hand target is not held to his shoulder's reach (the arm moves
    // out from the shoulder instead) and the wrist turns as far as the controller (docs/VR_ARM_ANIMATION.md)
    bool detachedArms = true;
    bool aimLaser = true;  // the red aiming laser while the bow, hookshot, boomerang or grappling hook aims (docs/VR_AIMING.md)
    float realArmLength = 0.6f;         // metres from shoulder to grip of the player (for scaling to Link's arms)
    // (2026-11-13) controller calibration per headset model (openxr_session.cpp controller_profile): degrees the
    // controllers' poses (aim and grip) are turned by in their own frame before anything reads them, pitch (+ up), yaw
    // (+ left) and roll (+ counter-clockwise), the right hand's; the left hand's mirrored (yaw and roll negated). One set
    // per model, so a correction for one never changes another: a Quest 3 (vr.calibration.quest3.*), a Quest 3S
    // (vr.calibration.quest3s.*), every other headset (vr.calibration.other.*). All 0 by default
    float calibQuest3Pitch = 0, calibQuest3Yaw = 0, calibQuest3Roll = 0;
    float calibQuest3SPitch = 0, calibQuest3SYaw = 0, calibQuest3SRoll = 0;
    // (vr_headset.h, the launcher's Detect Headset) the headset's profile: the one identified from the runtime's name, or
    // with vr.headset.override this one (Quest 3, Quest 3S, Steam Frame, PS VR2)
    bool headsetOverride = false;
    HeadsetModel headsetModel = HeadsetModel::Quest3;
    float calibOtherPitch = 0, calibOtherYaw = 0, calibOtherRoll = 0;
    // replacement texture packs ("textures" mod packages, gfx/texture_pack.h; docs/superpowers/specs runtime texture
    // adapter): vr.texturePacks switches them on (does anything only with such a package enabled; applies at the next
    // start), and vr.texturePackBudgetMB is the VRAM their images may take (0: automatic, half of the graphics card's
    // memory budget but no more than is free once the VR session runs, at least 1 GiB)
    bool texturePacks = true;
    float texturePackBudgetMB = 0;
};

// Link's arm, shoulder to wrist, in game units (as the game measures it in his HD model: vr_game.cpp), and the world
// scale vr.matchLinkBody gives for an arm of `realArmLength` metres: his arm over yours, within vr.unitsPerMetre's range.
// The settings show it; the game uses the arm it measures (the same in every scene so far).
constexpr float kLinkArmUnits = 35.3f;

// True size (vr.trueSize): your stature in metres, measured (vr.bodyStature) or, before the first measurement, an average
// adult's (ANSUR II's sample mean); and your standing eye height from it, the eyes' share of the stature (ANSUR II: 0.935
// men, 0.933 women). Never the headset's height at a recentre: seated, or over a wrong floor, that is not your standing
// eye height (docs/VR_BODY_IK.md "Your size")
// (the average: ANSUR II's sample, 4082 men at 1.756 m and 1986 women at 1.629 m)
constexpr float kEyeShareOfHeight = 0.935f, kAverageStatureMetres = 1.71f;
inline float true_size_stature(float measured) {
    return measured >= 1.3f && measured <= 2.3f ? measured : kAverageStatureMetres;
}
inline float true_size_eye_metres(float measuredStature) { return true_size_stature(measuredStature) * kEyeShareOfHeight; }
// Real VRIK's height in metres, the one value its size, proportions, arms and eye height come from: your actual
// height with True Height (measured, an average adult's before that), else the height set (vr.bodyHeight)
constexpr float kBodyHeightMin = 0.8f, kBodyHeightMax = 2.3f;
// a person's shoulder to wrist over their stature (body::kHumanShoulderToWrist, the same: checked where both are seen):
// Real VRIK's arms are yours, this share of your measured stature, at any height set
constexpr float kShoulderToWristShare = 0.305f;
inline float body_vrik_stature(const Config& c) {
    return c.trueHeight ? true_size_stature(c.bodyStature) : std::clamp(c.bodyHeight, kBodyHeightMin, kBodyHeightMax);
}
inline float body_vrik_eye_metres(const Config& c) { return body_vrik_stature(c) * kEyeShareOfHeight; }
// (2026-12-16, the owner) The Body choice, one dropdown for what were four switches: Body off (his body and arms hidden,
// only your hands, free at the controllers: vr.hideBody, vr.hideArms; the view at your height's eyes, vr.trueSize, as
// True size without his body always was), Toon Link VRIK (his own body drawn, the body IK on: vr.bodyIk; the view at his
// eyes) and Real VRIK (a person's proportions, the view at its eyes: vr.trueSize). The height (True Height or Manual) is
// Body off's and Real VRIK's. Read from the four (another mix, from an older settings file, shows as the nearest);
// choosing writes all four
enum class BodyMode { Off, ToonLink, Real };
inline BodyMode body_mode(const Config& c) {
    if (c.hideBody) return BodyMode::Off;
    return c.trueSize ? BodyMode::Real : BodyMode::ToonLink;
}
inline void set_body_mode(Config& c, BodyMode m) {
    c.hideBody = c.hideArms = m == BodyMode::Off;
    c.bodyIk = m != BodyMode::Off;
    c.trueSize = m != BodyMode::ToonLink;
}
inline float matched_world_scale(float realArmLength) {
    return realArmLength > 0 ? std::clamp(kLinkArmUnits / realArmLength, 40.0f, 250.0f) : 100.0f;
}

inline bool parse_float(const std::string& s, float& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    const float v = std::strtof(s.c_str(), &end);
    if (end == s.c_str() || *end != '\0' || !std::isfinite(v)) return false;
    out = v;
    return true;
}
inline bool parse_bool(const std::string& s, bool& out) {
    if (s == "1" || s == "true" || s == "on") { out = true; return true; }
    if (s == "0" || s == "false" || s == "off") { out = false; return true; }
    return false;
}

namespace detail {
struct FloatKey { const char* key; float Config::*field; float lo, hi; };
inline const FloatKey kFloats[] = {
    {"vr.heightOffset", &Config::heightOffset, -1.0f, 1.0f},
    {"vr.unitsPerMetre", &Config::unitsPerMetre, 40.0f, 250.0f},
    {"vr.playerHeight", &Config::playerHeight, 1.0f, 2.3f},
    {"vr.bodyStature", &Config::bodyStature, 0.0f, 2.3f},
    {"vr.bodyHeight", &Config::bodyHeight, 0.8f, 2.3f},
    {"vr.snapDegrees", &Config::snapDegrees, 10.0f, 90.0f},
    {"vr.smoothDegreesPerSecond", &Config::smoothDegreesPerSecond, 20.0f, 360.0f},
    {"vr.moveSpeed", &Config::moveSpeed, 0.2f, 1.0f},
    {"vr.spinSpeed", &Config::spinSpeed, 0.5f, 1.0f},
    {"vr.renderScale", &Config::renderScale, 0.5f, 2.0f},
    {"vr.maxHeadOffset", &Config::maxHeadOffset, 0.05f, 2.0f},
    {"vr.eyeForward", &Config::eyeForward, -0.3f, 0.3f},
    {"vr.hudInset", &Config::hudInset, 0.15f, 1.0f},
    {"vr.hudSize", &Config::hudSize, 0.2f, 1.5f},
    {"vr.gripOffsetX", &Config::gripOffsetX, -0.3f, 0.3f},
    {"vr.gripOffsetY", &Config::gripOffsetY, -0.3f, 0.3f},
    {"vr.gripOffsetZ", &Config::gripOffsetZ, -0.3f, 0.3f},
    {"vr.stickOffsetX", &Config::stickOffsetX, -0.3f, 0.3f},
    {"vr.stickOffsetY", &Config::stickOffsetY, -0.3f, 0.3f},
    {"vr.stickOffsetZ", &Config::stickOffsetZ, -0.3f, 0.3f},
    {"vr.shieldOffsetX", &Config::shieldOffsetX, -0.4f, 0.4f},
    {"vr.shieldOffsetY", &Config::shieldOffsetY, -0.4f, 0.4f},
    {"vr.shieldOffsetZ", &Config::shieldOffsetZ, -0.4f, 0.4f},
    {"vr.swordOffsetX", &Config::swordOffsetX, -0.3f, 0.3f},
    {"vr.swordOffsetY", &Config::swordOffsetY, -0.3f, 0.3f},
    {"vr.swordOffsetZ", &Config::swordOffsetZ, -0.3f, 0.3f},
    {"vr.gripPitchDegrees", &Config::gripPitchDegrees, -90.0f, 90.0f},
    {"vr.swordWristStraight", &Config::swordWristStraight, 0.0f, 1.0f},
    {"vr.hammerRollDegrees", &Config::hammerRollDegrees, -180.0f, 180.0f},
    {"vr.bladeLength", &Config::bladeLength, 0.3f, 1.5f},
    {"vr.swingStartSpeed", &Config::swingStartSpeed, 0.5f, 10.0f},
    {"vr.swingEndSpeed", &Config::swingEndSpeed, 0.2f, 8.0f},
    {"vr.swingMinTime", &Config::swingMinTime, 0.0f, 0.3f},
    {"vr.swingFullDegrees", &Config::swingFullDegrees, 20.0f, 160.0f},
    {"vr.swingFullDistance", &Config::swingFullDistance, 0.1f, 1.0f},
    {"vr.swingAcrossDistance", &Config::swingAcrossDistance, 0.05f, 0.6f},
    {"vr.bodyFollowDegrees", &Config::bodyFollowDegrees, 10.0f, 90.0f},
    {"vr.drawDistance", &Config::drawDistance, 0.4f, 1.0f},
    {"vr.fieldOfView", &Config::fieldOfView, 0.75f, 1.0f},
    {"vr.swingDownDistance", &Config::swingDownDistance, 0.05f, 0.6f},
    {"vr.swingThrustDistance", &Config::swingThrustDistance, 0.05f, 0.6f},
    {"vr.swingCooldown", &Config::swingCooldown, 0.0f, 1.5f},
    {"vr.hapticStrength", &Config::hapticStrength, 0.0f, 1.0f},
    {"vr.swordStrongHitSpeed", &Config::swordStrongHitSpeed, 0.0f, 12.0f},
    {"vr.physicalSwordSpeed", &Config::physicalSwordSpeed, 0.0f, 15.0f},
    {"vr.swordSwingDistance", &Config::swordSwingDistance, 0.05f, 1.0f},
    {"vr.swordVoiceSpeed", &Config::swordVoiceSpeed, 0.0f, 20.0f},
    {"vr.swordPushStrength", &Config::swordPushStrength, 0.0f, 100.0f},
    {"vr.swordPushHaptic", &Config::swordPushHaptic, 0.0f, 1.0f},
    {"vr.swordPressCutSpeed", &Config::swordPressCutSpeed, 2.0f, 15.0f},
    {"vr.swordUpwardHitSpeed", &Config::swordUpwardHitSpeed, 2.0f, 15.0f},
    {"vr.swordEdgeDegrees", &Config::swordEdgeDegrees, 10.0f, 80.0f},
    {"vr.swordPushSoftness", &Config::swordPushSoftness, 0.0f, 0.9f},
    {"vr.swordPushSlide", &Config::swordPushSlide, 0.5f, 15.0f},
    {"vr.swordPushLift", &Config::swordPushLift, 0.0f, 2.0f},
    {"vr.swordPushImpact", &Config::swordPushImpact, 0.2f, 5.0f},
    {"vr.menuZoomOut", &Config::menuZoomOut, 1.0f, 4.0f},
    {"vr.cutsceneZoomOut", &Config::cutsceneZoomOut, 1.0f, 3.0f},
    {"vr.textZoomOut", &Config::textZoomOut, 1.0f, 3.0f},
    {"vr.textHeight", &Config::textHeight, -0.5f, 0.5f},
    {"vr.telescopeSize", &Config::telescopeSize, 0.3f, 1.0f},
    {"vr.batonUiSize", &Config::batonUiSize, 0.3f, 1.0f},
    {"vr.pictoBoxSize", &Config::pictoBoxSize, 0.5f, 1.0f},
    {"vr.wristHudAlong", &Config::wristHudAlong, -0.05f, 0.2f},
    {"vr.wristHudLift", &Config::wristHudLift, 0.0f, 0.1f},
    {"vr.wristHudScale", &Config::wristHudScale, 0.5f, 2.0f},
    {"vr.menuDistance", &Config::menuDistance, 0.4f, 4.0f},
    {"vr.menuHeight", &Config::menuHeight, -0.8f, 0.8f},
    {"vr.menuScale", &Config::menuScale, 0.25f, 3.0f},
    {"vr.menuCurvature", &Config::menuCurvature, 0.0f, 1.0f},
    {"vr.refreshRate", &Config::refreshRate, 0.0f, 240.0f},
    {"vr.stickDeadZone", &Config::stickDeadZone, 0.0f, 0.6f},
    {"vr.realArmLength", &Config::realArmLength, 0.3f, 1.0f},
    {"vr.calibration.quest3.pitch", &Config::calibQuest3Pitch, -90.0f, 90.0f},
    {"vr.calibration.quest3.yaw", &Config::calibQuest3Yaw, -90.0f, 90.0f},
    {"vr.calibration.quest3.roll", &Config::calibQuest3Roll, -90.0f, 90.0f},
    {"vr.calibration.quest3s.pitch", &Config::calibQuest3SPitch, -90.0f, 90.0f},
    {"vr.calibration.quest3s.yaw", &Config::calibQuest3SYaw, -90.0f, 90.0f},
    {"vr.calibration.quest3s.roll", &Config::calibQuest3SRoll, -90.0f, 90.0f},
    {"vr.calibration.other.pitch", &Config::calibOtherPitch, -90.0f, 90.0f},
    {"vr.calibration.other.yaw", &Config::calibOtherYaw, -90.0f, 90.0f},
    {"vr.calibration.other.roll", &Config::calibOtherRoll, -90.0f, 90.0f},
    {"vr.batonHandReach", &Config::batonHandReach, 0.05f, 0.4f},
    {"vr.upscaleSharpness", &Config::upscaleSharpness, 1.0f, 2.0f},
    {"vr.fsrSharpness", &Config::fsrSharpness, 0.0f, 2.0f},
    {"vr.casSharpness", &Config::casSharpness, 0.0f, 1.0f},
    {"vr.dynresMin", &Config::dynresMin, 0.5f, 1.0f},
    {"vr.dynresMax", &Config::dynresMax, 0.5f, 1.0f},
    {"vr.dynresGpuTarget", &Config::dynresGpuTarget, 50.0f, 98.0f},
    {"vr.dynresSettle", &Config::dynresSettle, 0.5f, 32.0f},
    {"vr.texturePackBudgetMB", &Config::texturePackBudgetMB, 0.0f, 65536.0f},
    {"vr.gamepad.holster.height", &Config::gamepadHolsterHeight, -0.5f, 0.5f},
    {"vr.gamepad.holster.rotation", &Config::gamepadHolsterRotation, -90.0f, 90.0f},
    {"vr.gamepad.holster.reachRadius", &Config::gamepadReachRadius, 0.06f, 0.40f},
    {"vr.gamepad.holster.zoneScale", &Config::gamepadZoneScale, 0.5f, 1.5f},
    {"vr.godHands.opacity", &Config::godHandsOpacity, 0.15f, 0.9f},
    {"vr.itemWheelDistance", &Config::itemWheelDistance, 0.25f, 0.8f},
    {"vr.godHands.scale", &Config::godHandsScale, 0.6f, 2.0f},
    {"vr.godHands.holdDrop", &Config::godHandsHoldDrop, 0.0f, 150.0f},
    {"vr.godHands.holdOut", &Config::godHandsHoldOut, 0.0f, 400.0f},
    {"vr.godHands.throwScale", &Config::godHandsThrowScale, 0.2f, 2.0f},
    {"vr.godHands.reachLeft", &Config::godHandsReachLeft, 2.0f, 60.0f},
    {"vr.godHands.reachRight", &Config::godHandsReachRight, 2.0f, 60.0f},
    {"vr.godHands.rayPitch", &Config::godHandsRayPitch, 0.0f, 60.0f},
    {"vr.godHands.slapSpeed", &Config::godHandsSlapSpeed, 0.5f, 3.0f},
    {"vr.godHands.slapAcross", &Config::godHandsSlapAcross, 0.3f, 3.0f},
    {"vr.godHands.thrustSpeed", &Config::godHandsThrustSpeed, 0.8f, 4.0f},
    {"vr.godHands.thrustForward", &Config::godHandsThrustForward, 0.5f, 0.98f},
    {"vr.godHands.targetTolerance", &Config::godHandsTargetTolerance, 0.0f, 10.0f},
    {"vr.godHands.targetKeep", &Config::godHandsTargetKeep, 1.0f, 1.6f},
    {"vr.godHands.targetSwitchMargin", &Config::godHandsTargetSwitchMargin, 0.0f, 1.0f},
    {"vr.godHands.targetSwitchTime", &Config::godHandsTargetSwitchTime, 0.0f, 0.5f},
    {"vr.godHands.targetAcquireTime", &Config::godHandsTargetAcquireTime, 0.0f, 0.5f},
    {"vr.godHands.targetFadeIn", &Config::godHandsTargetFadeIn, 0.0f, 0.5f},
    {"vr.godHands.targetFadeOut", &Config::godHandsTargetFadeOut, 0.0f, 0.5f},
    {"vr.gamepad.holster.pullDistance", &Config::gamepadPullDistance, 0.04f, 0.40f},
    {"vr.gamepad.holster.sensitivity", &Config::gamepadSensitivity, 0.5f, 2.0f},
    {"vr.gamepad.gripRotation", &Config::gamepadGripRotation, -90.0f, 90.0f},
    {"vr.gamepad.scale", &Config::gamepadScale, 0.6f, 1.6f},
    {"vr.gamepad.touch.sensitivity", &Config::gamepadTouchSensitivity, 0.5f, 2.0f},
    {"vr.gamepad.returnDistance", &Config::gamepadReturnDistance, 0.06f, 0.40f},
    {"vr.gamepad.touch.contact", &Config::gamepadTouchContact, -0.01f, 0.03f},
    {"vr.gamepad.touch.fingerRadius", &Config::gamepadFingerRadius, 0.0f, 0.03f},
};
// the three-number settings ("x,y,z", metres)
struct Vec3Key { const char* key; float (Config::*field)[3]; float limit; };
inline const Vec3Key kVec3s[] = {
    {"vr.gamepad.holster.leftOffset", &Config::gamepadLeftHip, 1.2f},
    {"vr.gamepad.holster.rightOffset", &Config::gamepadRightHip, 1.2f},
    {"vr.gamepad.gripOffset", &Config::gamepadGripOffset, 0.3f},
    {"vr.gamepad.touch.fingertip", &Config::gamepadFingertip, 0.2f},
    {"vr.gamepad.touch.offset", &Config::gamepadTouchOffset, 0.05f},
};
struct BoolKey { const char* key; bool Config::*field; };
inline const BoolKey kBools[] = {
    {"vr.enabled", &Config::enabled}, {"vr.leftHanded", &Config::leftHanded},
    {"vr.desktopViewFill", &Config::desktopViewFill},
    {"vr.cutsceneFollow", &Config::cutsceneFollow}, {"vr.showBody", &Config::showBody},
    {"vr.hideBody", &Config::hideBody}, {"vr.bodyIk", &Config::bodyIk}, {"vr.trueSize", &Config::trueSize}, {"vr.trueHeight", &Config::trueHeight},
    {"vr.hideArms", &Config::hideArms}, {"vr.shieldFreeRotation", &Config::shieldFreeRotation},
    {"vr.shadowsOnLink", &Config::shadowsOnLink},
    {"vr.turnSmoothing", &Config::turnSmoothing}, {"vr.handsLayer", &Config::handsLayer},
    {"vr.trackedSword", &Config::trackedSword}, {"vr.firstPersonTalk", &Config::firstPersonTalk}, {"vr.talkTextFollow", &Config::talkTextFollow}, {"vr.autoFrameRate", &Config::autoFrameRate},
    {"vr.physicalSword", &Config::physicalSword}, {"vr.itemWheel", &Config::itemWheel},
    {"vr.itemWheelHand", &Config::itemWheelHand}, {"vr.shoulderItemWheel", &Config::shoulderItemWheel},
    {"vr.swordImpactHaptics", &Config::swordImpactHaptics}, {"vr.swordDebug", &Config::swordDebug},
    {"vr.swordPlayerOnly", &Config::swordPlayerOnly}, {"vr.swordUpwardSwings", &Config::swordUpwardSwings},
    {"vr.swordPush", &Config::swordPush}, {"vr.swordPushDebug", &Config::swordPushDebug}, {"vr.handPush", &Config::handPush},
    {"vr.armIK", &Config::armIK}, {"vr.matchLinkBody", &Config::matchLinkBody},
    {"vr.detachedArms", &Config::detachedArms}, {"vr.aimLaser", &Config::aimLaser},
    {"vr.desktopGamePad", &Config::desktopGamePad}, {"vr.armHearts", &Config::armHearts},
    {"vr.wristItems", &Config::wristItems}, {"vr.wristRupees", &Config::wristRupees}, {"vr.wristMagic", &Config::wristMagic},
    {"vr.startThirdPerson", &Config::startThirdPerson},
    {"vr.roomScale", &Config::roomScale},
    {"vr.spinCamera", &Config::spinCamera},
    {"vr.streamingOptimal", &Config::streamingOptimal},
    {"vr.streamingAuto", &Config::streamingAuto},
    {"vr.headset.override", &Config::headsetOverride},
    {"vr.vdxrDepth", &Config::vdxrDepth},
    {"vr.screenBlur", &Config::screenBlur}, {"vr.bloom", &Config::bloom}, {"vr.heatHaze", &Config::heatHaze},
    {"vr.depthOfField", &Config::depthOfField},
    {"vr.ambientOcclusion", &Config::ambientOcclusion},
    {"vr.lensFlare", &Config::lensFlare},
    {"vr.sunShadows", &Config::sunShadows},
    {"vr.casFxaa", &Config::casFxaa},
    {"vr.sharpTextures", &Config::sharpTextures},
    {"vr.foveationWholeField", &Config::foveationWholeField},
    {"vr.debugCollision", &Config::debugCollision}, {"vr.batonHands", &Config::batonHands},
    {"vr.batonAutoStart", &Config::batonAutoStart},
    {"vr.texturePacks", &Config::texturePacks},
    {"vr.godHands", &Config::godHands},
    {"vr.gamepad.enabled", &Config::gamepadEnabled}, {"vr.gamepad.holster.enabled", &Config::gamepadHolster},
    {"vr.gamepad.touch.enabled", &Config::gamepadTouch}, {"vr.gamepad.haptics", &Config::gamepadHaptics},
};
}  // namespace detail

// one saved key; false if the key is not a VR key or the value was not usable (the default stays)
inline bool from_kv(Config& c, const std::string& key, const std::string& value) {
    for (const auto& f : detail::kFloats)
        if (key == f.key) {
            float v;
            if (!parse_float(value, v)) return false;
            c.*f.field = std::clamp(v, f.lo, f.hi);
            return true;
        }
    for (const auto& b : detail::kBools)
        if (key == b.key) return parse_bool(value, c.*b.field);
    for (const auto& k : detail::kVec3s)
        if (key == k.key) {
            float v[3];
            size_t at = 0;
            for (int i = 0; i < 3; ++i) {
                const size_t end = i < 2 ? value.find(',', at) : value.size();
                if (end == std::string::npos || !parse_float(value.substr(at, end - at), v[i])) return false;
                at = end + 1;
            }
            for (int i = 0; i < 3; ++i) (c.*k.field)[i] = std::clamp(v[i], -k.limit, k.limit);
            return true;
        }
    if (key == "vr.turn") {
        if (value == "snap") c.turn = Turn::Snap;
        else if (value == "smooth") c.turn = Turn::Smooth;
        else return false;
        return true;
    }
    if (key == "vr.moveDirection") {
        if (value == "head") c.moveDirection = MoveDirection::Head;
        else if (value == "hand") c.moveDirection = MoveDirection::LeftHand;
        else return false;
        return true;
    }
    if (key == "vr.menuPlacement") {
        if (value == "gaze") c.menuPlacement = MenuPlacement::Gaze;
        else if (value == "head") c.menuPlacement = MenuPlacement::Head;
        else if (value == "front") c.menuPlacement = MenuPlacement::Front;
        else return false;
        return true;
    }
    if (key == "vr.format") {
        float v;
        return parse_float(value, v);  // read, never stored: newer formats keep the keys this version knows
    }
    if (key == "vr.gamepadScreen") {
        if (value == "menus") c.gamepadScreen = GamePadScreen::Menus;
        else if (value == "always") c.gamepadScreen = GamePadScreen::Always;
        else if (value == "off") c.gamepadScreen = GamePadScreen::Off;
        else if (value == "handheld") c.gamepadScreen = GamePadScreen::Handheld;
        else return false;
        return true;
    }
    if (key == "vr.headset.model") {
        HeadsetModel m;
        if (!parse_headset_key(value, m) || m == HeadsetModel::Generic) return false;
        c.headsetModel = m;
        return true;
    }
    if (key == "vr.eyeCrop") {
        if (value == "auto") c.eyeCrop = EyeCrop::Auto;
        else if (value == "on") c.eyeCrop = EyeCrop::On;
        else if (value == "off") c.eyeCrop = EyeCrop::Off;
        else return false;
        return true;
    }
    if (key == "vr.dynamicResolution") return dynres_vr::parse_mode(value.c_str(), c.dynamicResolution);
    if (key == "vr.nearHeadCorrection") {
        if (value == "off") c.nearHeadCorrection = near_head::Mode::Off;
        else if (value == "basic" || value == "grid") c.nearHeadCorrection = near_head::Mode::Grid;
        else if (value == "full") c.nearHeadCorrection = near_head::Mode::Full;
        else return false;
        return true;
    }
    if (key == "vr.frameSynthesis") {
        if (value == "auto") c.frameSynthesis = framesynth::Mode::Auto;
        else if (value == "off") c.frameSynthesis = framesynth::Mode::Off;
        else if (value == "on") c.frameSynthesis = framesynth::Mode::On;
        else return false;
        return true;
    }
    if (key == "vr.desktopView") {
        if (value == "left") c.desktopView = 0;
        else if (value == "right") c.desktopView = 1;
        else if (value == "both") c.desktopView = 2;
        else if (value == "off") c.desktopView = 3;
        else if (value == "leftDominant") c.desktopView = 4;
        else if (value == "rightDominant") c.desktopView = 5;
        else return false;
        return true;
    }
    if (key == "vr.foveation") {
        if (value == "off") c.foveation = 0;
        else if (value == "low") c.foveation = 1;
        else if (value == "medium") c.foveation = 2;
        else if (value == "high") c.foveation = 3;
        else return false;
        return true;
    }
    if (key == "vr.upscaler") {
        if (value == "auto") c.upscaler = upscale::Mode::Auto;
        else if (value == "off") c.upscaler = upscale::Mode::Off;
        else if (value == "sgsr1") c.upscaler = upscale::Mode::Sgsr1;
        else if (value == "superResolution") c.upscaler = upscale::Mode::SuperResolution;
        else if (value == "dlss") c.upscaler = upscale::Mode::Dlss;
        else if (value == "sgsr2") c.upscaler = upscale::Mode::Sgsr2;
        else if (value == "fsr1") c.upscaler = upscale::Mode::Fsr1;
        else if (value == "cas") c.upscaler = upscale::Mode::Cas;
        else return false;
        return true;
    }
    if (key == "vr.frameRate") {
        if (value == "unlocked") c.frameRate = FrameRate::Unlocked;
        else if (value == "full") c.frameRate = FrameRate::Full;
        else if (value == "half") c.frameRate = FrameRate::Half;
        else if (value == "auto") c.frameRate = FrameRate::Auto;
        else if (value == "steady30") c.frameRate = FrameRate::Original;
        // older formats: 45 (half the rate), 30 (the game's own), and the fixed 60, 90 and 120 fps of format 8 (all
        // three the full rate: each was chosen as the headset's own)
        else if (value == "45") c.frameRate = FrameRate::Half;
        else if (value == "30") c.frameRate = FrameRate::Original;
        else if (value == "60" || value == "90" || value == "120") c.frameRate = FrameRate::Full;
        else return false;
        return true;
    }
    if (key == "vr.itemWheelButton") {
        if (value == "x") c.itemWheelButton = WheelButton::X;
        else if (value == "y") c.itemWheelButton = WheelButton::Y;
        else if (value == "r") c.itemWheelButton = WheelButton::R;
        else return false;
        return true;
    }
    if (key == "vr.posture") {
        if (value == "standing") c.posture = Posture::Standing;
        else if (value == "seated") c.posture = Posture::Seated;
        else return false;
        return true;
    }
    return false;
}

// (VR fork) 120 Hz offers only Capped 60 FPS and Auto Mode for now: the game draws nowhere near 120 in VR yet, and
// Unlocked and Capped 120 there only showed uneven frames. Revisit when the frame rate allows (docs/VR_FRAME_RATE.md)
constexpr int kHalfOnlyRefreshRate = 120;
// the swing thresholds must keep their order: the end speed below the start speed
// the refresh rate is one of kRefreshRates (anything else, the runtime's choice 0 of older formats among it, the
// default), the frame rate one the menu offers (Original, Steady 30 FPS, where the rate is a multiple of 30: else Half)
inline void validate(Config& c) {
    if (c.swingEndSpeed >= c.swingStartSpeed) c.swingEndSpeed = c.swingStartSpeed * 0.5f;
    const int hz = supported_refresh_rate(c.refreshRate);
    c.refreshRate = float(hz ? hz : default_refresh_rate());
    if (c.frameRate == FrameRate::Original && int(c.refreshRate) % 30) c.frameRate = FrameRate::Half;
    if (int(c.frameRate) < 0 || int(c.frameRate) > int(FrameRate::Full)) c.frameRate = FrameRate::Full;
    if (int(c.refreshRate) == kHalfOnlyRefreshRate && c.frameRate != FrameRate::Half && c.frameRate != FrameRate::Original)
        c.frameRate = FrameRate::Auto;  // (its two choices: Capped 60 FPS and Auto Mode)
}

// The frame-rate menu (the overlay's VR page, the launcher), from the refresh rate chosen: its four choices in order,
// each a meaning (FrameRate) with its name and its cap in fps (0: none). The one place the caps are named; a refresh
// rate change keeps the meaning, so Capped 45 FPS at 90 Hz is Capped 60 FPS at 120 Hz
struct FrameRateChoice {
    FrameRate rate;
    int fps;
    std::string name;
};
inline std::vector<FrameRateChoice> frame_rate_choices(int refreshHz) {
    const int hz = supported_refresh_rate(float(refreshHz)) ? refreshHz : kDefaultRefreshRate;
    // (2026-11-11) Capped 30 FPS: the game's own 30 frames a second, each shown for the same whole number of
    // refreshes (3 at 90 Hz, 4 at 120, 2 at 60): no in-between frames, the most GPU time a frame. Only where the
    // refresh rate is a multiple of 30 (72 and 80 Hz would show them unevenly)
    std::vector<FrameRateChoice> out;
    if (hz == kHalfOnlyRefreshRate)
        out = {{FrameRate::Half, hz / 2, "Capped " + std::to_string(hz / 2) + " FPS"}, {FrameRate::Auto, 0, "Auto Mode"}};
    else
        out = {{FrameRate::Unlocked, 0, "Unlocked FPS"},
               {FrameRate::Full, hz, "Capped " + std::to_string(hz) + " FPS"},
               {FrameRate::Half, hz / 2, "Capped " + std::to_string(hz / 2) + " FPS"},
               {FrameRate::Auto, 0, "Auto Mode"}};
    if (hz % 30 == 0 && hz / 2 != 30) out.push_back({FrameRate::Original, 30, "Capped 30 FPS"});
    return out;
}
inline std::string frame_rate_name(FrameRate r, int refreshHz) {
    for (const auto& c : frame_rate_choices(refreshHz))
        if (c.rate == r) return c.name;
    return frame_rate_name(FrameRate::Half, refreshHz);  // (Original: shown as what it becomes)
}
inline std::string refresh_rate_name(int hz) { return std::to_string(hz) + " Hz"; }
// a refresh rate chosen in the menu: the frame rate keeps its meaning (its cap follows the new rate)
// (VR fork) with the default frame rate, Auto Mode; it kept the meaning before
inline void choose_refresh_rate(Config& c, int hz) {
    if (supported_refresh_rate(float(hz)) != hz) return;
    if (int(c.refreshRate) != hz) c.frameRate = Config{}.frameRate;
    c.refreshRate = float(hz);
    validate(c);
}

// Detect Headset (the launcher, docs/VR_FRAME_RATE.md "Detect Headset"): what the runtime reported, and what the
// settings became. `current` the rate it runs now (Hz, 0: not known), `offered` the rates it lets the game ask for
// (XR_FB_display_refresh_rate; empty where it does not)
struct DetectedRefresh {
    bool applied = false;  // the settings now name the headset's rate, capped at it (full)
    int hz = 0;            // that rate
    std::string message;   // for the window: what was found and done, or why nothing changed
};
// The headset's current rate selected, and the frame rate capped at it (Full). A current rate the menu has no choice
// for (144 Hz, say) changes nothing unless the runtime offers one of the menu's rates, which the game then asks for at
// its start (the fastest offered); without a rate (detection failed) nothing changes
inline DetectedRefresh apply_detected_refresh(Config& c, float current, const std::vector<float>& offered) {
    DetectedRefresh d;
    char now[32];
    std::snprintf(now, sizeof now, "%.1f Hz", double(current));
    if (const int hz = supported_refresh_rate(current)) {
        c.refreshRate = float(hz);
        c.frameRate = Config{}.frameRate;  // (the default: Auto Mode)
        validate(c);
        d.applied = true;
        d.hz = hz;
        d.message = "The headset runs at " + std::string(now) + ": " + refresh_rate_name(hz) + ", " +
                    frame_rate_name(c.frameRate, hz) + ".";
        return d;
    }
    if (!(current > 0)) {
        d.message = "The runtime did not report the headset's refresh rate: the settings are unchanged.";
        return d;
    }
    int best = 0;
    for (float r : offered) best = std::max(best, supported_refresh_rate(r));
    if (best) {
        c.refreshRate = float(best);
        c.frameRate = Config{}.frameRate;  // (the default: Auto Mode)
        validate(c);
        d.applied = true;
        d.hz = best;
        d.message = "The headset runs at " + std::string(now) + ", not one of the menu's rates; it offers " +
                    refresh_rate_name(best) + ", which the game asks for at its start: " + refresh_rate_name(best) + ", " +
                    frame_rate_name(c.frameRate, best) + ".";
        return d;
    }
    d.message = "The headset runs at " + std::string(now) + ", which is not one of the menu's rates, and the runtime "
                "does not let the game choose another: the settings are unchanged (set the rate in the runtime's own "
                "settings).";
    return d;
}

// Detect Headset, the streaming half (2026-12-01, the owner: Streaming optimal and Depth for Virtual Desktop on for a
// Quest 3, a Quest 3S or any other headset streamed to a PC). Streamed (1), not (0), not known (-1): `probe` is the game's
// probe's word (-1: it did not answer); the names and the override count too, so a rate that could not be read or an
// override not saved yet still gets the streaming settings. The names' rules are the session's (openxr_session.cpp,
// streamed_), plus the Steam Frame, which on a PC is always streamed. Standalone builds stream nothing
inline int detected_streamed(int probe, const std::string& systemName, const std::string& runtimeName, bool overrideOn,
                             HeadsetModel overrideModel, bool pcBuild = kPcVrBuild) {
    if (!pcBuild) return probe;
    auto lower = [](std::string s) {
        for (char& c : s) c = char(std::tolower((unsigned char)c));
        return s;
    };
    const std::string n = lower(systemName), rt = lower(runtimeName);
    const auto has = [](const std::string& s, const char* w) { return s.find(w) != std::string::npos; };
    for (const char* w : {"playstation_vr2", "psvr2", "lighthouse", "index", "vive", "holographic",
                          "windows mixed reality", "pimax", "bigscreen"})
        if (has(n, w)) return probe;  // (a wired headset, whatever the override says)
    const ChosenHeadset chosen = choose_headset(identify_headset(systemName, runtimeName, false), overrideOn, overrideModel);
    bool quest = has(n, "quest") || (has(n, "steamvr") && has(n, "oculus"));
    if (chosen.overridden) quest = headset_profile(chosen.model).questFixes;
    if (quest || chosen.model == HeadsetModel::SteamFrame || has(n, "pico") || has(rt, "pico") ||
        has(rt, "virtualdesktop") || has(rt, "alvr"))
        return 1;
    return probe;
}
// Its settings: streamed, Streaming optimal and Depth for Virtual Desktop on (the depth is sent on VDXR only); wired,
// Streaming optimal off (the depth is then unused, and left); not known, unchanged. true when something changed
inline bool apply_detected_streaming(Config& c, int streamed) {
    if (streamed < 0) return false;
    const bool optimal = c.streamingOptimal, depth = c.vdxrDepth;
    c.streamingOptimal = streamed == 1;
    if (streamed == 1) c.vdxrDepth = true;
    return c.streamingOptimal != optimal || c.vdxrDepth != depth;
}

// Automatic streaming settings: what the session found at its start by name (openxr_session.cpp): a streamed headset,
// and Virtual Desktop's own runtime. A headset found streamed later by its display times does not count (its rate would
// change in the middle of play)
struct StreamNamed {
    bool streamed = false, vdxr = false;
};
inline std::atomic<int>& stream_named_bits() {
    static std::atomic<int> bits{0};
    return bits;
}
inline void set_stream_named(StreamNamed n) { stream_named_bits().store((n.streamed ? 1 : 0) | (n.vdxr ? 2 : 0), std::memory_order_relaxed); }
inline StreamNamed stream_named() {
    const int b = stream_named_bits().load(std::memory_order_relaxed);
    return {(b & 1) != 0, (b & 2) != 0};
}
// the settings in effect: Streaming optimal, and Depth for Virtual Desktop (with Streaming optimal, on VDXR only)
inline bool streaming_optimal(const Config& c, StreamNamed n = stream_named()) {
    return c.streamingOptimal || (c.streamingAuto && n.streamed);
}
inline bool vdxr_depth(const Config& c, StreamNamed n = stream_named()) {
    return (c.streamingOptimal && c.vdxrDepth) || (c.streamingAuto && n.streamed && n.vdxr);
}
// chosen by hand: both settings as shown, and no longer automatic
inline void choose_streaming(Config& c, bool optimal, bool depth) {
    c.streamingOptimal = optimal;
    c.vdxrDepth = depth;
    c.streamingAuto = false;
}

// the handheld GamePad's settings, gathered and checked (vr_handheld.h)
inline handheld::HandheldConfig handheld_config(const Config& c) {
    handheld::HandheldConfig h;
    auto v3 = [](const float (&a)[3]) { return Vec3{a[0], a[1], a[2]}; };
    h.enabled = c.gamepadEnabled && c.gamepadScreen == GamePadScreen::Handheld;
    h.holster = c.gamepadHolster;
    h.leftHip = v3(c.gamepadLeftHip);
    h.rightHip = v3(c.gamepadRightHip);
    h.hipHeight = c.gamepadHolsterHeight;
    h.holsterTilt = c.gamepadHolsterRotation;
    h.reachRadius = c.gamepadReachRadius;
    h.zoneScale = c.gamepadZoneScale;
    h.pullDistance = c.gamepadPullDistance;
    h.sensitivity = c.gamepadSensitivity;
    h.gripOffset = v3(c.gamepadGripOffset);
    h.gripRotation = c.gamepadGripRotation;
    h.scale = c.gamepadScale;
    h.touch = c.gamepadTouch;
    h.touchSensitivity = c.gamepadTouchSensitivity;
    h.returnDistance = c.gamepadReturnDistance;
    h.haptics = c.gamepadHaptics;
    h.fingertip = v3(c.gamepadFingertip);
    h.touchOffset = v3(c.gamepadTouchOffset);
    h.touchContact = c.gamepadTouchContact;
    h.fingerRadius = c.gamepadFingerRadius;
    return handheld::sanitize(h);
}

// God Hands' settings, gathered and checked (vr_god_hands.h)
inline god_hands::GodHandsConfig god_hands_config(const Config& c) {
    god_hands::GodHandsConfig g;
    g.enabled = c.godHands;
    g.opacity = c.godHandsOpacity;
    g.scale = c.godHandsScale;
    g.reachMax[0] = c.godHandsReachLeft;
    g.reachMax[1] = c.godHandsReachRight;
    g.holdDrop = c.godHandsHoldDrop;
    g.holdOut = c.godHandsHoldOut;
    g.throwScale = c.godHandsThrowScale;
    g.rayPitch = c.godHandsRayPitch;
    g.slapSpeed = c.godHandsSlapSpeed;
    g.slapAcross = c.godHandsSlapAcross;
    g.thrustSpeed = c.godHandsThrustSpeed;
    g.thrustForward = c.godHandsThrustForward;
    g.targeting.tolerance = c.godHandsTargetTolerance * 3.14159265f / 180.0f;
    g.targeting.keep = c.godHandsTargetKeep;
    g.targeting.switchMargin = c.godHandsTargetSwitchMargin;
    g.targeting.switchTime = c.godHandsTargetSwitchTime;
    g.targeting.acquireTime = c.godHandsTargetAcquireTime;
    g.targeting.fadeIn = c.godHandsTargetFadeIn;
    g.targeting.fadeOut = c.godHandsTargetFadeOut;
    return god_hands::sanitize(g);
}

inline std::vector<std::pair<std::string, std::string>> to_kv(const Config& c) {
    std::vector<std::pair<std::string, std::string>> out;
    out.emplace_back("vr.format", std::to_string(kSettingsFormat));
    for (const auto& b : detail::kBools) out.emplace_back(b.key, c.*b.field ? "1" : "0");
    out.emplace_back("vr.turn", c.turn == Turn::Snap ? "snap" : "smooth");
    out.emplace_back("vr.moveDirection", c.moveDirection == MoveDirection::Head ? "head" : "hand");
    out.emplace_back("vr.posture", c.posture == Posture::Standing ? "standing" : "seated");
    out.emplace_back("vr.menuPlacement", c.menuPlacement == MenuPlacement::Gaze ? "gaze"
                                         : c.menuPlacement == MenuPlacement::Head ? "head" : "front");
    out.emplace_back("vr.gamepadScreen", c.gamepadScreen == GamePadScreen::Menus ? "menus"
                                         : c.gamepadScreen == GamePadScreen::Always ? "always"
                                         : c.gamepadScreen == GamePadScreen::Handheld ? "handheld" : "off");
    for (const auto& k : detail::kVec3s) {
        const float* v = c.*k.field;
        char buf[64];
        std::snprintf(buf, sizeof buf, "%g,%g,%g", double(v[0]), double(v[1]), double(v[2]));
        out.emplace_back(k.key, buf);
    }
    out.emplace_back("vr.headset.model", headset_key(c.headsetModel));
    out.emplace_back("vr.eyeCrop", c.eyeCrop == EyeCrop::On ? "on" : c.eyeCrop == EyeCrop::Off ? "off" : "auto");
    out.emplace_back("vr.dynamicResolution", dynres_vr::mode_key(c.dynamicResolution));
    out.emplace_back("vr.nearHeadCorrection", near_head::mode_key(c.nearHeadCorrection));
    out.emplace_back("vr.frameSynthesis", c.frameSynthesis == framesynth::Mode::Off  ? "off"
                                          : c.frameSynthesis == framesynth::Mode::On ? "on"
                                                                                     : "auto");
    out.emplace_back("vr.desktopView", c.desktopView == 1 ? "right" : c.desktopView == 2 ? "both" : c.desktopView == 3 ? "off"
                                       : c.desktopView == 4 ? "leftDominant" : c.desktopView == 5 ? "rightDominant" : "left");
    out.emplace_back("vr.foveation", c.foveation <= 0 ? "off" : c.foveation == 1 ? "low" : c.foveation == 2 ? "medium" : "high");
    out.emplace_back("vr.upscaler", c.upscaler == upscale::Mode::Off               ? "off"
                                    : c.upscaler == upscale::Mode::Sgsr1           ? "sgsr1"
                                    : c.upscaler == upscale::Mode::SuperResolution ? "superResolution"
                                    : c.upscaler == upscale::Mode::Dlss            ? "dlss"
                                    : c.upscaler == upscale::Mode::Sgsr2           ? "sgsr2"
                                    : c.upscaler == upscale::Mode::Fsr1            ? "fsr1"
                                    : c.upscaler == upscale::Mode::Cas             ? "cas"
                                                                                   : "auto");
    out.emplace_back("vr.frameRate", c.frameRate == FrameRate::Original ? "steady30"
                                     : c.frameRate == FrameRate::Half ? "half"
                                     : c.frameRate == FrameRate::Auto                                      ? "auto"
                                     : c.frameRate == FrameRate::Full                                      ? "full"
                                                                          : "unlocked");
    out.emplace_back("vr.itemWheelButton", c.itemWheelButton == WheelButton::X ? "x"
                                           : c.itemWheelButton == WheelButton::Y ? "y" : "r");
    for (const auto& f : detail::kFloats) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%g", double(c.*f.field));
        out.emplace_back(f.key, buf);
    }
    return out;
}

// the documented range of a numeric setting (the launcher's and the overlay's sliders use it); false if unknown
inline bool float_range(const std::string& key, float& lo, float& hi) {
    for (const auto& f : detail::kFloats)
        if (key == f.key) { lo = f.lo; hi = f.hi; return true; }
    return false;
}

// every vr.* key known (the settings layer loads exactly these)
inline std::vector<std::string> keys() {
    std::vector<std::string> k;
    for (const auto& kv : to_kv(Config{})) k.push_back(kv.first);
    return k;
}

// settings saved by an older format: values that were that format's defaults move to the new ones (a value chosen
// since stays)
inline void migrate_config(Config& c, int savedFormat) {
    // format 32: the item wheel by hand nearer (the old default 0.5 goes to the new; a distance chosen stays)
    if (savedFormat < 32 && c.itemWheelDistance == 0.5f) c.itemWheelDistance = Config{}.itemWheelDistance;
    if (savedFormat < 5 && (c.gripPitchDegrees == -40.0f || c.gripPitchDegrees == -10.0f || c.gripPitchDegrees == 20.0f))
        c.gripPitchDegrees = 45.0f;
    // format 6: the sword's tilt is from where the controller points, not the fist (a different angle: the new
    // default), and the swing speeds are the hand's, not the tip's (the old defaults become the new ones)
    if (savedFormat < 6) {
        c.gripPitchDegrees = Config{}.gripPitchDegrees;
        if (c.swingStartSpeed == 2.6f) c.swingStartSpeed = Config{}.swingStartSpeed;
        if (c.swingEndSpeed == 1.2f) c.swingEndSpeed = Config{}.swingEndSpeed;
    }
    // format 7: the hand's speeds lowered for sensitivity (2.0 / 1.0 were the format 6 defaults)
    if (savedFormat < 7) {
        if (c.swingStartSpeed == 2.0f) c.swingStartSpeed = Config{}.swingStartSpeed;
        if (c.swingEndSpeed == 1.0f) c.swingEndSpeed = Config{}.swingEndSpeed;
    }
    // format 8: capped at the refresh rate the default frame rate (unlocked was the format 7 default)
    if (savedFormat < 8 && c.frameRate == FrameRate::Unlocked) c.frameRate = Config{}.frameRate;
    // format 9: the refresh rate one of kRefreshRates (validate: 0, the runtime's choice, and others the default)
    // format 11: the shield held flush with the body, at the hand: the earlier default offset (-0.13 z) would push it
    // out in front of the hand
    if (savedFormat < 11 && c.shieldOffsetX == 0.0f && c.shieldOffsetY == 0.0f && c.shieldOffsetZ == -0.13f) {
        c.shieldOffsetX = c.shieldOffsetY = 0.0f;
        c.shieldOffsetZ = 0.0f;  // (format 11's default; format 12 below moves it on)
    }
    // format 12: the shield's offset in its own level frame, out in front of the fist by default (format 11's 0 put the
    // fingers through it)
    if (savedFormat < 12 && c.shieldOffsetX == 0.0f && c.shieldOffsetY == 0.0f && c.shieldOffsetZ == 0.0f) {
        c.shieldOffsetX = Config{}.shieldOffsetX;
        c.shieldOffsetY = Config{}.shieldOffsetY;
        c.shieldOffsetZ = Config{}.shieldOffsetZ;
    }
    // format 13: a thrust from 0.10 m of the hand's travel (0.15, the first default, saved by format 12)
    if (savedFormat < 13 && c.swingThrustDistance == 0.15f) c.swingThrustDistance = Config{}.swingThrustDistance;
    // format 15: frame synthesis off by default on a Quest again; format 14 (one test build) had moved a Quest's off to
    // auto, which goes back (a Quest's settings only: elsewhere format 14 left it as it was)
#ifdef __ANDROID__
    if (savedFormat == 14 && c.frameSynthesis == framesynth::Mode::Auto && quest_theater::device())
        c.frameSynthesis = framesynth::Mode::Off;
#endif
    // format 16: the title and file select 3x farther and a third of their size (the old default 2 goes to the new)
    if (savedFormat < 16 && c.menuZoomOut == 2.0f) c.menuZoomOut = Config{}.menuZoomOut;
    // format 17 (2026-11-08): vr.renderScale is the headset resolution, the eye pictures' size. On a standalone headset
    // the old value sized only its images (the pictures came from the internal resolution and were stretched into
    // them): it goes to the new default, a saved 1 would draw 3.3x the pixels. On a PC the images keep their size and
    // the pictures now match them
    if (savedFormat < 17 && !kPcVrBuild) c.renderScale = Config{}.renderScale;
    // format 18: a standalone headset's default 0.55 (format 17's, one test build) to 0.65 (a value chosen since stays)
    if (savedFormat == 17 && !kPcVrBuild && c.renderScale == 0.55f) c.renderScale = Config{}.renderScale;
    // format 19: ambient occlusion off by default on a Quest; a Quest's settings saved before (AO on, the old default)
    // take it
    if (savedFormat < 19 && quest_headset()) c.ambientOcclusion = Config{}.ambientOcclusion;
    // format 20: a Quest's settings saved with the old defaults (90 Hz, Auto Mode) take the new ones (72 Hz, capped at
    // half: 36 fps); a rate or frame rate chosen otherwise stays
    if (savedFormat < 20 && quest_headset() && int(c.refreshRate) == kDefaultRefreshRate && c.frameRate == FrameRate::Auto) {
        c.refreshRate = Config{}.refreshRate;
        c.frameRate = Config{}.frameRate;
    }
    // format 21: a Quest's settings with format 20's defaults (72 Hz, capped at half: 36 fps), or the older ones (90 Hz,
    // Auto Mode), take the new ones (90 Hz, Steady 30 FPS); a rate or frame rate chosen otherwise stays
    if (savedFormat < 21 && quest_headset() &&
        ((int(c.refreshRate) == 72 && c.frameRate == FrameRate::Half) ||
         (int(c.refreshRate) == kDefaultRefreshRate && c.frameRate == FrameRate::Auto))) {
        c.refreshRate = Config{}.refreshRate;
        c.frameRate = Config{}.frameRate;
    }
    // format 22: foveation Medium by default where it was High (a Quest, Steam Frame - Native); High saved by the builds
    // with that default takes Medium, another level chosen stays
    if (savedFormat < 22 && (quest_headset() || kSteamFrameNativeBuild) && c.foveation == 3) c.foveation = Config{}.foveation;
    // format 23 (24: Lepton too): a Steam Frame's settings with the old default (90 Hz, Auto Mode) take its new one (90 Hz, Capped
    // 30 FPS); a rate or frame rate chosen otherwise stays
    // format 24: "Move where you look" off by default; settings saved with the old default (head) take the new one
    if (savedFormat < 24 && c.moveDirection == MoveDirection::Head) c.moveDirection = Config{}.moveDirection;
    // format 25: a Quest's Headset resolution 0.70 by default; settings saved with the old default (0.65) take it, a
    // resolution chosen otherwise stays
    if (savedFormat < 25 && quest_headset() && std::fabs(c.renderScale - 0.65f) < 0.001f) c.renderScale = Config{}.renderScale;
    // format 26: "Move where you look" on by default again; settings saved with the old default (hand) by formats 24 and
    // 25 take the new one
    if (savedFormat >= 24 && savedFormat < 26 && c.moveDirection == MoveDirection::LeftHand) c.moveDirection = Config{}.moveDirection;
    // format 27: foveation Low by default on a Quest; Medium saved with the old default takes it, another level chosen
    // stays
    if (savedFormat < 27 && quest_headset() && c.foveation == 2) c.foveation = Config{}.foveation;
    // format 28: frame synthesis Auto by default on a Quest; Off saved with the old default takes it, On chosen stays
    if (savedFormat < 28 && quest_headset() && c.frameSynthesis == framesynth::Mode::Off)
        c.frameSynthesis = Config{}.frameSynthesis;
    // format 29: Steam Frame - Native takes the Quest's foveation Low and edge smoothing; the old defaults saved (Medium,
    // edge smoothing off) take them, another foveation level chosen stays
    if (savedFormat < 29 && kSteamFrameNativeBuild) {
        if (c.foveation == 2) c.foveation = Config{}.foveation;
        c.casFxaa = Config{}.casFxaa;
    }
    // format 30: the handheld GamePad by default; the old default (the panel while its menus are open) saved takes it,
    // Always or Off chosen stays. The menus opened by a button still show the panel with it
    if (savedFormat < 30 && c.gamepadScreen == GamePadScreen::Menus) c.gamepadScreen = Config{}.gamepadScreen;
    if (savedFormat < 24 && kSteamFrameBuild && int(c.refreshRate) == kDefaultRefreshRate &&
        c.frameRate == FrameRate::Auto)
        c.frameRate = Config{}.frameRate;
    // format 31: a Quest's settings with format 21's defaults (90 Hz, Steady 30 FPS) take the new ones (72 Hz, Capped 36
    // FPS); a rate or frame rate chosen otherwise stays
    if (savedFormat < 31 && quest_headset() && int(c.refreshRate) == kDefaultRefreshRate && c.frameRate == FrameRate::Original) {
        c.refreshRate = Config{}.refreshRate;
        c.frameRate = Config{}.frameRate;
    }
    // format 34: a Quest's field of view at the old default (0.85) takes the new one (0.75); another chosen stays
    if (savedFormat < 34 && quest_headset() && c.fieldOfView == 0.85f) c.fieldOfView = Config{}.fieldOfView;
    // format 33: a Quest 3 or Quest 3S with frame synthesis Auto (the old default) takes On; Off chosen stays
    if (savedFormat < 33 && quest3_family() && c.frameSynthesis == framesynth::Mode::Auto)
        c.frameSynthesis = Config{}.frameSynthesis;
    // format 35: a Quest 3 or Quest 3S with format 31's defaults (72 Hz, Capped 36 FPS) takes the new ones (90 Hz, Capped
    // 30 FPS); a rate or frame rate chosen otherwise stays
    if (savedFormat < 35 && quest3_family() && int(c.refreshRate) == 72 && c.frameRate == FrameRate::Half) {
        c.refreshRate = Config{}.refreshRate;
        c.frameRate = Config{}.frameRate;
    }
    // format 36: a Quest 3 or Quest 3S with frame synthesis On (format 33's default) takes the default (Off at format 36,
    // Auto since 38); Auto chosen stays (On cannot be told from the old default: choosable again in F1 > VR)
    if (savedFormat < 36 && quest3_family() && c.frameSynthesis == framesynth::Mode::On)
        c.frameSynthesis = Config{}.frameSynthesis;
    // format 38: a Quest 3 or Quest 3S with frame synthesis Off saved by formats 36 and 37 (their default) takes Auto; an
    // Off saved by an earlier format was chosen (the default was Auto or On then) and stays
    if (savedFormat >= 36 && savedFormat < 38 && quest3_family() && c.frameSynthesis == framesynth::Mode::Off)
        c.frameSynthesis = Config{}.frameSynthesis;
    // format 37: the Cyclos Hands' settings still at an earlier default take the new ones (the owner's, 2026-11-28);
    // another value chosen stays
    if (savedFormat < 37) {
        const Config d;
        auto take = [](float& v, float now, std::initializer_list<float> before) {
            for (float b : before)
                if (v == b) { v = now; return; }
        };
        take(c.godHandsReachLeft, d.godHandsReachLeft, {25.0f});
        take(c.godHandsReachRight, d.godHandsReachRight, {25.0f});
        take(c.godHandsThrowScale, d.godHandsThrowScale, {1.0f});
        take(c.godHandsTargetTolerance, d.godHandsTargetTolerance, {3.0f, 5.0f});
        take(c.godHandsSlapSpeed, d.godHandsSlapSpeed, {1.2f, 0.75f});
        take(c.godHandsThrustSpeed, d.godHandsThrustSpeed, {1.6f, 1.1f});
        take(c.godHandsThrustForward, d.godHandsThrustForward, {0.8f});
    }
    // format 40: Near-Object Head Correction off, whatever was saved: the menu has no option left to turn it off with
    if (savedFormat < 40) c.nearHeadCorrection = near_head::Mode::Off;
    // format 39 (2026-12-04, the owner: "i want all users to get that out of the box experience"): the push settings still
    // at an earlier default take the owner's (strength 50, and 2.5 of its 0.1-5 scale the day before; softness 0; slide 5);
    // another value chosen stays
    if (savedFormat < 39) {
        const Config d;
        auto take = [](float& v, float now, std::initializer_list<float> before) {
            for (float b : before)
                if (v == b) { v = now; return; }
        };
        take(c.swordPushStrength, d.swordPushStrength, {50.0f, 2.5f});
        take(c.swordPushSoftness, d.swordPushSoftness, {0.0f});
        take(c.swordPushSlide, d.swordPushSlide, {5.0f});
    }
}

inline Config from_saved(const std::vector<std::pair<std::string, std::string>>& saved) {
    Config c;
    int format = 1;
    for (const auto& [k, v] : saved) {
        from_kv(c, k, v);
        if (k == "vr.format") format = std::atoi(v.c_str());
    }
    migrate_config(c, format);
    validate(c);
    return c;
}

}  // namespace vr
