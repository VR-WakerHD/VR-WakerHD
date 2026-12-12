// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The handheld GamePad (docs/VR_HANDHELD_GAMEPAD.md): a handheld device kept at either hip, drawn with a grip, held
// in that hand with the game's own GamePad screen on it, and touched with the other hand's fingertip (the game's own
// touch screen: input::PadState touch / tx / ty, through vr::game::filter_pad).
//
// Everything here is pure (no OpenXR, no Vulkan, no game memory) and tested in vr_test.cpp:
// - HandheldConfig: the sizes, the hips, the grip, the touch's depths, checked and clamped (sanitize)
// - the hips and the device's poses (tracking space) from the head and the body's yaw
// - Holster: HOLSTERED -> REACHING -> GRABBED -> DRAWING -> HELD -> RETURNING -> HOLSTERED, for either hand at either hip
// - Touch: the fingertip against the screen: down, move, up, with hysteresis; always let go when it can't be known
//
// Frames. Tracking space: OpenXR's (metres, +Y up, -Z forward). The body frame: from the head, turned by the body's
// yaw (as the item wheel's and the sword draw's reaches: x right, y up, z back). The device's own frame: +X along the
// screen to the right, +Y up the screen, +Z out of the screen towards the viewer, its origin the screen's centre on
// the front face.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "vr_math.h"
#include "vr_sword.h"  // (kShoulderBackFrom: where the back of the shoulders, the sword's and the item's, begins)

namespace vr::handheld {

// ---- configuration (vr.gamepad.*; docs/VR_SETTINGS.md)

struct HandheldConfig {
    bool enabled = true;          // vr.gamepad.enabled
    bool holster = true;          // vr.gamepad.holster.enabled: draw it from the hips (else only the fallback button)
    // the hips in the body frame from the head (metres): the left one; the right one mirrors it unless set apart
    Vec3 leftHip{-0.20f, -0.62f, 0.02f};   // vr.gamepad.holster.leftOffset
    Vec3 rightHip{0.20f, -0.62f, 0.02f};   // vr.gamepad.holster.rightOffset
    float hipHeight = 0.0f;       // vr.gamepad.holster.height: added to both hips' heights (metres, + up)
    float holsterTilt = 20.0f;    // vr.gamepad.holster.rotation: degrees the holstered device leans outward from upright
    float reachRadius = 0.16f;    // vr.gamepad.holster.reachRadius: (no longer used: the grab zone below; kept for old files)
    // the grab zone: the whole body but the back of the shoulders (the owner's ask, 2026-11-22: "paint the entire body
    // with the grab radius, except for the back shoulders, since that's for drawing the sword weapon items ... chest,
    // side, stomach, neck"; before it, only each side below the armpit). In the body frame from the head (metres), each
    // side from the body's middle line (x 0) out (outer):
    // - below the armpit (zoneTop) down past the hips (bottom): from well in front (front: a reclined seat puts the
    //   hips ahead of the head) to behind (back): the sides, the stomach, the hips, the thighs, the lower back
    // - from the armpit up to the neck's top (zoneNeck, below the chin): in front of the shoulders only (upperFront to
    //   vr_sword.h kShoulderBackFrom): the chest, the neck, the front of the shoulders. Behind it is the sword's draw
    //   and the item's (ShoulderReach, the item wheel's shoulder)
    // zoneScale (vr.gamepad.holster.zoneScale) grows or shrinks all but the armpit, the neck and the middle line
    float zoneTop = kShoulderBottom, zoneBottom = -1.00f, zoneOuter = 0.48f, zoneFront = -0.55f, zoneBack = 0.30f;
    float zoneNeck = -0.08f, zoneUpperFront = -0.30f;
    float zoneScale = 1.0f;
    // the shoulders too (the God Hands' views, docs/VR_GOD_HANDS_PLAN.md stage 3): set by the caller there. A hand
    // reaching behind either shoulder (as the item wheel's reach: a sphere behind and below the shoulder, in the body
    // frame from the head) takes it as well as the whole body does (the owner, 2026-11-23: "let the players grab the
    // tablet if they reach in on their own physical body too"); the sword's draw and the item wheel don't work there
    bool shoulders = false;
    // seated (set by the caller: vr.posture, or the headset low over the floor): the lap counts too (kLap). Standing it
    // doesn't: a hand held out in front at the waist, where it rests standing, is off the body (the owner, 2026-11-23)
    bool lap = false;
    static constexpr float kShoulderX = 0.16f, kShoulderY = -0.08f, kShoulderZ = 0.12f, kShoulderRadius = 0.26f;
    // (4 cm since 2026-11-23, the owner: "12cm move won't feel like your pull out a tablet it needs to be less like 4cm";
    // the headset, 049530e: 21 of 30 grips let go before a 12 cm pull)
    float pullDistance = 0.04f;   // vr.gamepad.holster.pullDistance: drawn once the hand is this far from where it took it
    float sensitivity = 1.0f;     // vr.gamepad.holster.sensitivity: 0.5..2; higher takes a smaller pull and a faster hand
    // the grip: where the screen's centre sits from the holding controller's grip (left hand; mirrored for the right),
    // and how far the screen is tilted back from facing the eyes squarely (held_pose)
    // (the hand open, its palm on the slab's near end: the screen's centre 0.142 m from the palm, half the slab's depth
    // behind its face; 0.15 and 0.026 before 2026-11-21, on the horns of the first design)
    Vec3 gripOffset{0.142f, 0.0f, 0.009f};  // vr.gamepad.gripOffset (device frame, metres)
    float gripRotation = 0.0f;    // vr.gamepad.gripRotation (degrees: 0 the screen square to the eyes; + its top tilted back)
    float scale = 1.0f;           // vr.gamepad.scale: 0.6..1.6, the whole device
    bool touch = true;            // vr.gamepad.touch.enabled
    float touchSensitivity = 1.0f;  // vr.gamepad.touch.sensitivity: 0.5..2; higher touches from further out
    // the fingertip from the touching controller's grip pose (metres; the index finger out of the fist): the
    // controller-estimated finger (vr.gamepad.touch.fingertip)
    Vec3 fingertip{0.0f, -0.025f, -0.085f};
    float touchContact = 0.0f;    // vr.gamepad.touch.contact: the finger's surface this near the screen touches (metres)
    float fingerRadius = 0.006f;  // vr.gamepad.touch.fingerRadius: the fingertip's size (metres)
    // vr.gamepad.touch.offset: where the touch lands moved across the screen (x right, y up) and nearer (z), metres:
    // to line the touch up with the finger seen
    Vec3 touchOffset{0, 0, 0};
    float returnDistance = 0.14f; // vr.gamepad.returnDistance: (no longer used: put back on the body; kept for old files)
    bool haptics = true;          // vr.gamepad.haptics
};

// the device's size at scale 1 (metres), after the owner's second mockup (2026-11-21, examples/gamepad.webp, "Tingle
// Tuner v.2"): a wide wooden slab framed in brass, its 16:9 screen (the GamePad's 854 x 480) in a raised brass bezel in
// the middle, the plaque, the D-pad and a speaker on the left, gears, the X Y A B buttons and START / SELECT on the
// right; no horns (the hands hold its ends, thumbs on the face). Proportions measured from the mockup: the screen is
// about 61% of the width, centred
struct DeviceSize {
    float width = 0.272f, height = 0.145f, depth = 0.018f;  // the slab
    float screenWidth = 0.164f, screenHeight = 0.164f * 480.0f / 854.0f;
    float screenRecess = 0.0012f;  // the screen sits this far below the bezel
    float corner = 0.016f;         // the slab's corner radius
};
inline DeviceSize device_size(const HandheldConfig& c) {
    DeviceSize d;
    const float s = c.scale;
    d.width *= s, d.height *= s, d.depth *= s, d.screenWidth *= s, d.screenHeight *= s, d.screenRecess *= s, d.corner *= s;
    return d;
}
// where things are on the face (scale 1, metres, the device's frame: x right, y up, the screen's centre at 0), shared by
// the mesh (build_mesh: the raised parts) and the face's picture (vr_handheld_skin.h: everything painted)
struct FaceLayout {
    float border = 0.0040f;        // the dark band between the screen and the bezel
    float bezel = 0.0060f;         // the brass bezel's width
    float bezelHeight = 0.0022f;   // how far it stands off the face
    float trim = 0.0030f;          // the brass trim round the face's edge
    float columnX = 0.1140f;       // the side columns' centre (|x|)
    float dpadY = 0.0040f, dpadSize = 0.0280f, dpadArm = 0.0092f, dpadHeight = 0.0030f;
    float buttonsY = 0.0120f, buttonSpacing = 0.0108f, buttonRadius = 0.0049f, buttonHeight = 0.0032f;
    float startX = 0.1030f, startY = -0.0320f, selectY = -0.0500f, smallRadius = 0.0038f, smallHeight = 0.0020f;
    float plaqueY = 0.0450f, plaqueWidth = 0.0380f, plaqueHeight = 0.0380f;  // (taller for the portrait: v.2.0)
    float speakerY = -0.0400f, speakerRadius = 0.0115f;
    float triforceY = 0.0632f, triforceSize = 0.0150f;
};
// the bezel's outer half sizes
inline float bezel_half_width(const DeviceSize& d, const FaceLayout& f) { return d.screenWidth * 0.5f + f.border + f.bezel; }
inline float bezel_half_height(const DeviceSize& d, const FaceLayout& f) { return d.screenHeight * 0.5f + f.border + f.bezel; }

inline float clampf(float v, float lo, float hi, float fallback) { return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback; }
inline Vec3 clamp_offset(Vec3 v, float limit, Vec3 fallback) {
    return finite(v) ? Vec3{std::clamp(v.x, -limit, limit), std::clamp(v.y, -limit, limit), std::clamp(v.z, -limit, limit)} : fallback;
}
// out-of-range or not-a-number values: clamped into range, or the default
inline HandheldConfig sanitize(HandheldConfig c) {
    const HandheldConfig d;
    c.leftHip = clamp_offset(c.leftHip, 1.2f, d.leftHip);
    c.rightHip = clamp_offset(c.rightHip, 1.2f, d.rightHip);
    c.hipHeight = clampf(c.hipHeight, -0.5f, 0.5f, d.hipHeight);
    c.holsterTilt = clampf(c.holsterTilt, -90.0f, 90.0f, d.holsterTilt);
    c.reachRadius = clampf(c.reachRadius, 0.06f, 0.40f, d.reachRadius);
    c.zoneScale = clampf(c.zoneScale, 0.5f, 1.5f, d.zoneScale);
    c.pullDistance = clampf(c.pullDistance, 0.04f, 0.40f, d.pullDistance);
    c.sensitivity = clampf(c.sensitivity, 0.5f, 2.0f, d.sensitivity);
    c.gripOffset = clamp_offset(c.gripOffset, 0.3f, d.gripOffset);
    c.gripRotation = clampf(c.gripRotation, -90.0f, 90.0f, d.gripRotation);
    c.scale = clampf(c.scale, 0.6f, 1.6f, d.scale);
    c.touchSensitivity = clampf(c.touchSensitivity, 0.5f, 2.0f, d.touchSensitivity);
    c.fingertip = clamp_offset(c.fingertip, 0.2f, d.fingertip);
    c.touchContact = clampf(c.touchContact, -0.01f, 0.03f, d.touchContact);
    c.fingerRadius = clampf(c.fingerRadius, 0.0f, 0.03f, d.fingerRadius);
    c.touchOffset = clamp_offset(c.touchOffset, 0.05f, d.touchOffset);
    c.returnDistance = clampf(c.returnDistance, 0.06f, 0.40f, d.returnDistance);
    return c;
}

// ---- poses

constexpr float kDegrees = kPi / 180.0f;

// a hip (side -1 left, +1 right) in the body frame from the head
inline Vec3 hip_offset(const HandheldConfig& c, int side) {
    const Vec3 h = side < 0 ? c.leftHip : c.rightHip;
    return {h.x, h.y + c.hipHeight, h.z};
}
// a point in tracking space into the body frame from the head (and back)
inline Vec3 body_from_tracking(Vec3 head, float bodyYaw, Vec3 p) { return rotate(conjugate(yaw_quat(bodyYaw)), p - head); }
inline Vec3 tracking_from_body(Vec3 head, float bodyYaw, Vec3 b) { return head + rotate(yaw_quat(bodyYaw), b); }

// the holstered device at a hip (tracking space): upright, its screen facing out to that side, leaning outward
inline Pose holster_pose_at(const HandheldConfig& c, Vec3 head, float bodyYaw, int side, Vec3 bodyPoint);
inline Pose holster_pose(const HandheldConfig& c, Vec3 head, float bodyYaw, int side) {
    return holster_pose_at(c, head, bodyYaw, side, hip_offset(c, side));
}
// the holstered device at a point of the body (the body frame from the head): where it comes out from when taken
// anywhere in the grab zone
inline Pose holster_pose_at(const HandheldConfig& c, Vec3 head, float bodyYaw, int side, Vec3 bodyPoint) {
    const float s = side < 0 ? -1.0f : 1.0f;
    // the screen (+Z) faces out to the side, its top (+Y) up: +X then points forward for the right hip, back for the left
    const Quat facing = from_basis({0, 0, -s}, {0, 1, 0}, {s, 0, 0});
    const Quat lean = axis_angle({0, 0, 1}, -s * c.holsterTilt * kDegrees);  // the top outward
    return {normalize(yaw_quat(bodyYaw) * lean * facing), tracking_from_body(head, bodyYaw, bodyPoint)};
}
// the screen's orientation at `at`, always readable (asked for, 2026-11-21: "always pulled out with the gamepad screen
// facing the player and always in an orientation that the player can read it clearly"): its face (+Z) towards the
// head, its top (+Y) along the head's up (level with the eyes, never upside down or on its side), its right (+X) the
// viewer's right (never mirrored); then tilted back by `tiltDegrees` (+: the top away from the eyes)
inline Quat readable_orientation(Vec3 at, const Pose& head, float tiltDegrees) {
    Vec3 z = head.position - at;
    z = length(z) > 1e-3f ? z * (1.0f / length(z)) : rotate(head.orientation, {0, 0, 1});
    Vec3 y = rotate(head.orientation, {0, 1, 0});
    y = y - z * dot(y, z);
    if (length(y) < 1e-3f) {  // (held straight above or below the eyes: the head's forward as its top instead)
        y = rotate(head.orientation, {0, 0, -1});
        y = y - z * dot(y, z);
    }
    y = normalize(y, {0, 1, 0});
    const Vec3 x = cross(y, z);
    return normalize(from_basis(x, y, z) * axis_angle({1, 0, 0}, -tiltDegrees * kDegrees));
}
// the device held in a hand (side -1 left, +1 right): where it is comes from that controller's grip (its near grip in
// the palm, the screen's centre gripOffset away towards the body's middle: to the right of a left hand, the left of a
// right one), how it turns from the head (readable_orientation: the wrist's turn never turns the screen away)
// (2026-11-25, the owner: "sometimes when we pull out the tablet it comes out upside down, make sure it always comes out
// the same way facing the player so its readble ... this should work in all views") the turn is taken once, as the pull
// ends (attach_rotation), with the device still at the waist, nearly below the eyes. There "towards the eyes" is
// almost the head's up: a device a little in front of the eyes had its top forward and its face tilted back, one a
// little behind them (the hips, the lower back) its top backward and its face forward, and held rigidly from then on
// that one was upside down once lifted in front. So the turn is worked out as if the device were at least
// kReadableAhead in front of the eyes, at its own height and side (where it is read): its top always forward and up,
// its face towards the eyes. A device further ahead is turned as before
constexpr float kReadableAhead = 0.15f;  // (m) along the head's level forward
inline Vec3 readable_point(Vec3 at, const Pose& head) {
    Vec3 f = rotate(head.orientation, {0, 0, -1});
    f.y = 0;
    if (length(f) < 0.2f) {  // (looking nearly straight down or up: the head's up, level, is where it faces)
        f = rotate(head.orientation, {0, 1, 0}) * (rotate(head.orientation, {0, 0, -1}).y < 0 ? 1.0f : -1.0f);
        f.y = 0;
    }
    if (length(f) < 1e-3f) return at;
    f = normalize(f);
    const float ahead = dot(at - head.position, f);
    return ahead < kReadableAhead ? at + f * (kReadableAhead - ahead) : at;
}
inline Pose held_pose(const HandheldConfig& c, const Pose& grip, int side, const Pose& head) {
    const float s = side < 0 ? 1.0f : -1.0f;
    const Vec3 off{c.gripOffset.x * s * c.scale, c.gripOffset.y * c.scale, c.gripOffset.z * c.scale};
    // facing the head from the screen's centre: found from the hand first, then from the centre found (each pass's
    // error a small fraction of the last: four reach well under a degree at arm's length)
    Quat o = readable_orientation(readable_point(grip.position, head), head, c.gripRotation);
    Vec3 centre = grip.position + rotate(o, off);
    for (int i = 0; i < 4; ++i) {
        o = readable_orientation(readable_point(centre, head), head, c.gripRotation);
        centre = grip.position + rotate(o, off);
    }
    return {o, centre};
}
// held rigidly in the hand once it is out (the owner's ask, 2026-11-22: the tablet moved up and down with the head's
// left and right turns; "only move if the player's hand moves it"): the readable pose is taken once, as it comes out
// (attach_rotation: the device's turn against the controller's), and from then on the device turns and moves only
// with the controller (attached_pose), the screen's centre gripOffset from the hand as before
inline Quat attach_rotation(const Pose& grip, const Pose& device) { return normalize(conjugate(grip.orientation) * device.orientation); }
inline Pose attached_pose(const HandheldConfig& c, const Pose& grip, int side, Quat attach) {
    const float s = side < 0 ? 1.0f : -1.0f;
    const Quat o = normalize(grip.orientation * attach);
    const Vec3 off{c.gripOffset.x * s * c.scale, c.gripOffset.y * c.scale, c.gripOffset.z * c.scale};
    return {o, grip.position + rotate(o, off)};
}
// the grab zone: whether a hand (the body frame from the head) is in it on `side` (-1 left, +1 right), its bounds
// widened by `margin` (hysteresis: out again only beyond the margin)
// the body the grab zone is (the owner, 2026-11-23: "your grip area is too large, it need to be on the body or on where the
// body would be, you have it infront of the body and out where the hands on ... the hit box need to be behind the hands
// enough to where the human's body would be", "have the grip box be placed in accordance to how it would be on a real
// human body"): an adult's torso and hips by height below the eyes (the body frame from the head, metres, +z back),
// each slice's half width and its front and back, plus kBodySkin (the controller's grip point is that far off the body
// with the palm on it). A hand held out in front (25 to 45 cm ahead, where hands rest) is outside it
struct BodySlice {
    float top, bottom;  // (y below the eyes: top > bottom)
    float halfWidth;    // from the body's middle out
    float front, back;  // (z: front negative, ahead of the eyes; back positive)
};
inline constexpr BodySlice kBodyVolume[] = {
    {-0.18f, -0.45f, 0.21f, -0.06f, 0.18f},  // the collarbone to the bottom of the chest (the shoulders' width at the top)
    {-0.45f, -0.65f, 0.18f, -0.08f, 0.15f},  // the waist (the stomach's front, the lower back)
    {-0.65f, -0.95f, 0.22f, -0.08f, 0.14f},  // the hips and upper thighs (where a hand at the side rests too)
};
constexpr float kBodySkin = 0.07f;
// its width out to each side doubled (the owner, 2026-11-23: "tablets it too hard to reach its needs to be wider so it can
// be grabbed anywhere around the body, i saw double the width of the grab hit box"): the body's half width and its skin,
// times this; its front and back as the body's (a hand held out in front stays off it)
constexpr float kGrabWidthScale = 2.0f;
// the lap (2026-11-23, the headset: "I'm still having trouble reaching for the tablet and taking it out when seated"):
// seated, the thighs run forward from the hips under the hands, well ahead of the standing body above (its front 15 cm
// ahead of the eyes at most). Below the waist's top, out to the knees, both thighs' width. Only seated
// (HandheldConfig::lap): standing, a hand there is a hand held out in front. Taking the device out only (a reach, the
// grip and a pull still needed: a hand resting there takes nothing); putting it away is the body itself, so reading it
// low in the lap never puts it back
struct LapVolume {
    float top = -0.42f, bottom = -1.00f;  // (y below the eyes)
    float halfWidth = 0.36f;              // from the body's middle out (both thighs and a hand beside them)
    float front = -0.60f, back = -0.04f;  // (z: the knees' end to the hips' front)
};
inline constexpr LapVolume kLap{};
inline bool in_lap(const HandheldConfig& c, Vec3 hand, int side, float margin = 0.0f) {
    const float out = float(side < 0 ? -1 : 1) * hand.x;
    return finite(hand) && out >= -margin && out <= kLap.halfWidth * c.zoneScale + margin && hand.y <= kLap.top + margin &&
           hand.y >= kLap.bottom - margin && hand.z >= kLap.front * c.zoneScale - margin && hand.z <= kLap.back + margin;
}
// `lap`: the lap counts (taking it out); putting it away is the body alone (in_body_zone)
inline bool in_grab_zone(const HandheldConfig& c, Vec3 hand, int side, float margin = 0.0f, bool lap = true) {
    if (lap && c.lap && in_lap(c, hand, side, margin)) return true;
    if (c.shoulders) {
        const Vec3 shoulder{HandheldConfig::kShoulderX * float(side < 0 ? -1 : 1), HandheldConfig::kShoulderY,
                            HandheldConfig::kShoulderZ};
        if (length(hand - shoulder) <= HandheldConfig::kShoulderRadius * c.zoneScale + margin) return true;
        // (and the whole body, below)
    }
    const float k = c.zoneScale;
    const float out = float(side < 0 ? -1 : 1) * hand.x;  // outward from the body's middle on that side
    if (!finite(hand) || out < -margin) return false;
    // the back of the shoulders, where the sword's draw and the item's reach begin: never (where the reach's
    // hysteresis keeps a hand a little past it, vr_game.cpp's busy keeps it the sword's or the item's)
    if (at_back_of_shoulders(hand)) return false;
    for (const BodySlice& b : kBodyVolume) {
        if (hand.y > b.top + margin || hand.y < b.bottom - margin) continue;
        const float skin = kBodySkin + margin;
        if (out <= (b.halfWidth * k + kBodySkin) * kGrabWidthScale + margin && hand.z >= b.front * k - skin &&
            hand.z <= b.back * k + skin)
            return true;
    }
    return false;
}

// the holding hand's turn, from the device's (the owner's ask, 2026-11-21: the hand open on the GamePad's grip, held to
// it as the sword is to the hand): Link's hand is turned from its controller's grip pose, so the holding controller's
// orientation is put where an open hand holds the device's near grip as a tablet's edge is held. Its palm (the grip
// pose's +X for a left hand, -X for a right one: towards the handle) faces the screen's middle, its fingers (out of the
// fist, -Z) point up the grip (the device's +Y), its thumb (+Y) is on the front (the device's +Z). The same for both
// hands: a right hand's palm faces -X, the screen's middle from its side
inline Quat holding_orientation(const Pose& device) {
    const Quat deviceInGrip = from_basis({1, 0, 0}, {0, 0, -1}, {0, 1, 0});  // the device's axes in the grip's frame
    return normalize(device.orientation * conjugate(deviceInGrip));
}
// the fingertip in tracking space from the touching controller's grip pose (mirrored for the left hand)
inline Vec3 fingertip_point(const HandheldConfig& c, const Pose& grip, int side) {
    const Vec3 f{side < 0 ? -c.fingertip.x : c.fingertip.x, c.fingertip.y, c.fingertip.z};
    return transform(grip, f);
}
// between two poses (the draw's and the return's animation): t 0..1, eased
inline Pose blend_pose(const Pose& a, const Pose& b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    t = t * t * (3.0f - 2.0f * t);
    return {slerp(a.orientation, b.orientation, t), lerp(a.position, b.position, t)};
}
// light smoothing of the held device: small tracking noise settles, larger moves are followed at once (no lag felt).
// `dt` seconds since the last call; a jump (re-tracked, teleport) is taken whole
struct PoseSmoother {
    bool have = false;
    Pose pose;
    static constexpr float kNoise = 0.004f;      // metres: within this, eased towards the target
    static constexpr float kNoiseAngle = 0.03f;  // radians
    static constexpr float kTau = 0.025f;        // s, the easing's time constant inside the noise band
    Pose update(const Pose& target, float dt) {
        if (!have || !finite(target.position) || length(target.position - pose.position) > 0.5f) {
            have = finite(target.position);
            pose = target;
            return pose;
        }
        const float k = 1.0f - std::exp(-std::max(dt, 0.0f) / kTau);
        const float dp = length(target.position - pose.position);
        const float da = angle_between(pose.orientation, target.orientation);
        // beyond the noise band: the excess taken at once, so a real move is never lagged by more than the band
        const float tp = dp > kNoise ? 1.0f - (1.0f - k) * kNoise / dp : k;
        const float ta = da > kNoiseAngle ? 1.0f - (1.0f - k) * kNoiseAngle / da : k;
        pose.position = lerp(pose.position, target.position, tp);
        pose.orientation = normalize(slerp(pose.orientation, target.orientation, ta));
        return pose;
    }
    void reset() { have = false; }
};

// ---- the device's mesh (scale 1, the device's frame): drawn into the eyes' pictures by the render thread
// (vulkan/vr_handheld_draw.cpp). After the owner's mockup (2026-11-21, examples/gamepad.webp): the wooden slab, the
// screen on its face, and the raised parts on the face (the brass bezel's four bars, the D-pad's two bars, the X Y A B
// buttons, START and SELECT). Everything else on the face is painted (vr_handheld_skin.h). Triangles wound
// counter-clockwise seen from outside, each part convex, drawn with back faces culled and the parts far to near (no
// depth image). Every face that looks out of the front (+Z) shows the face's picture where it lies
enum Material : int { kBody = 0, kScreen = 1, kButton = 2, kBrass = 3 };
struct MeshVertex {
    Vec3 p, n;
    float u = 0, v = 0;  // the screen's picture (0..1 from its top left)
    int material = kBody;
};
struct MeshPart { int first = 0, count = 0; Vec3 centre; };
struct Mesh {
    std::vector<MeshVertex> v;
    MeshPart slab, screen;        // (the screen drawn right after the slab)
    std::vector<MeshPart> raised; // the parts standing on the face
};
// a rounded rectangle's outline (half sizes hx, hy, corner radius r), counter-clockwise from the right
inline std::vector<Vec3> rounded_outline(float hx, float hy, float r, int segments = 6) {
    std::vector<Vec3> out;
    r = std::min({r, hx, hy});
    const float cx[4] = {hx - r, -hx + r, -hx + r, hx - r}, cy[4] = {hy - r, hy - r, -hy + r, -hy + r};
    for (int c = 0; c < 4; ++c)
        for (int i = 0; i <= segments; ++i) {
            const float a = (float(c) + float(i) / float(segments)) * (kPi / 2);
            out.push_back({cx[c] + r * std::cos(a), cy[c] + r * std::sin(a), 0});
        }
    return out;
}
inline Mesh build_mesh(const DeviceSize& d = DeviceSize{}, const FaceLayout& f = FaceLayout{}) {
    Mesh m;
    auto tri = [&](const MeshVertex& a, const MeshVertex& b, const MeshVertex& c) { m.v.push_back(a), m.v.push_back(b), m.v.push_back(c); };
    auto vert = [](Vec3 p, Vec3 n, int mat, float u = 0, float v = 0) { MeshVertex x; x.p = p, x.n = n, x.material = mat, x.u = u, x.v = v; return x; };
    // an outline (in the face's plane, about `origin`) extruded from z0 to z1 along +Z, with flat caps: a convex prism
    auto prism = [&](const std::vector<Vec3>& ring, Vec3 origin, float z0, float z1, int mat) {
        const int n = int(ring.size());
        auto at = [&](const Vec3& q, float z) { return Vec3{origin.x + q.x, origin.y + q.y, z}; };
        const Vec3 top{0, 0, 1}, bottom{0, 0, -1};
        const Vec3 cTop{origin.x, origin.y, z1}, cBottom{origin.x, origin.y, z0};
        for (int i = 0; i < n; ++i) {
            const Vec3& a = ring[i];
            const Vec3& b = ring[(i + 1) % n];
            tri(vert(cTop, top, mat), vert(at(a, z1), top, mat), vert(at(b, z1), top, mat));
            tri(vert(cBottom, bottom, mat), vert(at(b, z0), bottom, mat), vert(at(a, z0), bottom, mat));
            const Vec3 e = b - a;
            const Vec3 nrm = normalize(Vec3{e.y, -e.x, 0}, {1, 0, 0});  // (counter-clockwise outline: (dy, -dx) is out)
            const MeshVertex a0 = vert(at(a, z0), nrm, mat), b0 = vert(at(b, z0), nrm, mat);
            const MeshVertex a1 = vert(at(a, z1), nrm, mat), b1 = vert(at(b, z1), nrm, mat);
            tri(a0, b0, b1);
            tri(a0, b1, a1);
        }
    };
    auto part = [&](auto build, Vec3 centre) {
        MeshPart p;
        p.first = int(m.v.size());
        build();
        p.count = int(m.v.size()) - p.first;
        p.centre = centre;
        return p;
    };
    auto box = [](float hx, float hy) { return std::vector<Vec3>{{hx, hy, 0}, {-hx, hy, 0}, {-hx, -hy, 0}, {hx, -hy, 0}}; };
    auto disc = [](float r) {  // (a circle of 24 points: rounded_outline repeats a point where its corners meet)
        std::vector<Vec3> out;
        for (int i = 0; i < 24; ++i) out.push_back({r * std::cos(float(i) * kPi / 12.0f), r * std::sin(float(i) * kPi / 12.0f), 0});
        return out;
    };
    // the slab: front face at z = 0, back at -depth
    m.slab = part([&] { prism(rounded_outline(d.width * 0.5f, d.height * 0.5f, d.corner), {0, 0, 0}, -d.depth, 0.0f, kBody); },
                  {0, 0, -d.depth * 0.5f});
    // the screen just in front of the face (its picture's top left at u, v = 0)
    m.screen = part([&] {
        const float hx = d.screenWidth * 0.5f, hy = d.screenHeight * 0.5f, z = 0.0004f;
        const MeshVertex tl = vert({-hx, hy, z}, {0, 0, 1}, kScreen, 0, 0), tr = vert({hx, hy, z}, {0, 0, 1}, kScreen, 1, 0);
        const MeshVertex bl = vert({-hx, -hy, z}, {0, 0, 1}, kScreen, 0, 1), br = vert({hx, -hy, z}, {0, 0, 1}, kScreen, 1, 1);
        tri(bl, br, tr);
        tri(bl, tr, tl);
    }, {0, 0, 0.0004f});
    // the brass bezel: the top and bottom bars its whole width, the side bars between them
    const float bx = bezel_half_width(d, f), by = bezel_half_height(d, f), bw = f.bezel * 0.5f, bh = f.bezelHeight;
    for (int s : {-1, 1}) {
        const Vec3 c{0, float(s) * (by - bw), bh * 0.5f};
        m.raised.push_back(part([&] { prism(box(bx, bw), c, 0.0f, bh, kBrass); }, c));
    }
    for (int s : {-1, 1}) {
        const Vec3 c{float(s) * (bx - bw), 0, bh * 0.5f};
        m.raised.push_back(part([&] { prism(box(bw, by - f.bezel), c, 0.0f, bh, kBrass); }, c));
    }
    // the D-pad (left column): two crossing bars
    {
        const Vec3 c{-f.columnX, f.dpadY, f.dpadHeight * 0.5f};
        const float L = f.dpadSize * 0.5f, A = f.dpadArm * 0.5f;
        m.raised.push_back(part([&] { prism(rounded_outline(L, A, A * 0.25f), c, 0.0f, f.dpadHeight, kButton); }, c));
        m.raised.push_back(part([&] { prism(rounded_outline(A, L, A * 0.25f), c, 0.0f, f.dpadHeight, kButton); },
                                c + Vec3{0, 0, 0.00001f}));
    }
    // X (top), Y (left), A (right), B (bottom) (right column), START and SELECT below them
    const float bxc = f.columnX, byc = f.buttonsY, sp = f.buttonSpacing;
    const Vec3 buttons[4] = {{bxc, byc + sp, 0}, {bxc - sp, byc, 0}, {bxc + sp, byc, 0}, {bxc, byc - sp, 0}};
    for (const Vec3& b : buttons) {
        const Vec3 c{b.x, b.y, f.buttonHeight * 0.5f};
        m.raised.push_back(part([&] { prism(disc(f.buttonRadius), c, 0.0f, f.buttonHeight, kButton); }, c));
    }
    for (float y : {f.startY, f.selectY}) {
        const Vec3 c{f.startX, y, f.smallHeight * 0.5f};
        m.raised.push_back(part([&] { prism(disc(f.smallRadius), c, 0.0f, f.smallHeight, kButton); }, c));
    }
    return m;
}

// ---- the holster

enum class Phase { Holstered, Reaching, Grabbed, Drawing, Held, Returning };
inline const char* phase_name(Phase p) {
    switch (p) {
    case Phase::Holstered: return "holstered";
    case Phase::Reaching: return "reaching";
    case Phase::Grabbed: return "grabbed";
    case Phase::Drawing: return "drawing";
    case Phase::Held: return "held";
    case Phase::Returning: return "returning";
    }
    return "?";
}

// one update's facts, both hands (index 0 left, 1 right)
struct HolsterInput {
    bool allowed = false;     // the device may be drawn now (a VR session in play; vr_game.cpp)
    bool tracked[2] = {};     // the controller is tracked now
    Vec3 hand[2];             // the controller's grip position in the body frame from the head
    Vec3 velocity[2];         // its velocity (metres per second, any frame)
    bool grip[2] = {};        // the grip held
    bool busy[2] = {};        // that hand is doing something else (holding the sword, drawing the bow, the wheel...)
    bool dismiss = false;     // the fallback: put it away now (a button)
    const char* dismissWhy = nullptr;  // why it was put away (the log); none: "the fallback button"
    bool cancelGrab = false;  // a grab not yet pulled out let go (both grips: the God Hands' toggle)
    bool summon = false;      // the fallback: take it out now, into the off hand (a button)
    int summonHand = 0;       // which hand the fallback puts it in
    float dt = 0;
};
// put away at once when Link takes something out (2026-11-24, the owner: "if the tablet is in the players hand and the
// player uses and item, weapon or sword, the tablet should disappear out of the players hand"): an item or a weapon in his
// hand, or the sword out, while it is out of the holster (grabbed, coming out, held, going back). Not in the Free Roam
// Camera: Link holds the sail there and the God Hands use the device (as the grab zone's busy rule, vr_game.cpp)
inline bool put_away_for_link_item(bool itemInHand, bool swordOut, bool freeRoam, Phase phase) {
    if (freeRoam || phase == Phase::Holstered || phase == Phase::Reaching) return false;
    return itemInHand || swordOut;
}
struct HolsterEvent {
    bool reached = false;     // a hand arrived at a hip (feedback)
    bool drawn = false;       // the device is in the hand now (HELD)
    bool cancelled = false;   // a draw given up (the grip let go before it was out)
    bool aligned = false;     // the held device came to a hip (feedback: it will go in)
    bool holstered = false;   // it went back
    const char* why = "";
    // (diagnostics, the log) a grip pressed with its hand in the grab zone that didn't take the device, and why
    int refusedHand = -1;
    const char* refused = "";
    float moved = 0;          // how far that hand had moved over the reach's window (metres)
};

class Holster {
public:
    // the hand's speed above which a hip is not taken (a hand passing by while swinging: BetterVR's 1.2 m/s idea)
    static constexpr float kSettledSpeed = 1.2f;
    static constexpr float kZoneMargin = 0.03f;   // out of the grab zone again only this far past its bounds
    static constexpr float kGrabStart = 0.25f;    // the pull this part of the pull distance in: drawing
    static constexpr float kCooldown = 0.35f;     // s after it goes back or a draw is given up before another
    // a reach: the hand moved at least kReachDistance (at sensitivity 1) over the last kReachWindow seconds, ending in
    // the zone, as its grip is pressed (the owner, 2026-11-23: "tablet comes out all the time now and time grip is pressed
    // thats incorrect it there need to be a reach in motion"). A hand resting in the zone (with the zone the whole body,
    // a hand at the side always is) doesn't take it. (The first try, 26005422, counted only a hand coming into the zone
    // from outside it: the zone reaching 55 cm in front of the body, a hand in front of you is already in it, and the
    // device could not be taken at all: "now i can't grab the tablet at all")
    static constexpr float kReachWindow = 1.5f;  // (s) the grip within this of the hand coming onto the body
    // or the hand moved this far on the body over kReachWindow (2026-11-23, the headset: 8 grips missed, each its hand
    // moved 7 to 21 cm just before but onto the body over a second earlier; a hand at rest moved 0 to 5 cm in earlier
    // runs, when "just standing there and holding grip" took it)
    static constexpr float kReachMove = 0.04f;  // (6 cm until 2026-11-23: a grip there after a 6 cm reach was refused)
    // (4 cm: the owner, 2026-11-23: "12cm move won't feel like your pull out a tablet it needs to be less like 4cm")
    static constexpr float kReachDistance = 0.04f;
    static constexpr float kReachCredit = 1.0f;  // (s) after a grab let go before it was out: its hand's reach still counts
    static constexpr int kTrail = 64;  // (the hands' recent places: 0.75 s at up to 85 updates a second)

    Phase phase() const { return phase_; }
    int hand() const { return hand_; }    // the hand reaching, grabbing or holding it (-1 none)
    int hip() const { return hip_; }      // the hip it is drawn from or going back to (-1 left, +1 right)
    float progress() const { return progress_; }  // the draw's (0 holstered .. 1 in the hand), the return's back down
    bool held() const { return phase_ == Phase::Held || phase_ == Phase::Returning; }
    bool visible_in_hand() const { return phase_ == Phase::Drawing || held(); }
    // the hand that holds it, or is pulling it out: its grip, trigger and swings belong to the device meanwhile. Not yet
    // when the grip is only pressed in the zone (Grabbed): the grip stays the game's until the pull starts (the boat's
    // grip D-pad, a held grip that doesn't pull)
    bool owns(int h) const { return h == hand_ && (phase_ == Phase::Drawing || held()); }
    // where the hand took hold (the body frame from the head): the draw starts from there
    Vec3 grab_point() const { return grabAt_; }

    HolsterEvent update(const HolsterInput& in, const HandheldConfig& c) {
        HolsterEvent e;
        cooldown_ = std::max(0.0f, cooldown_ - in.dt);
        const float pull = c.pullDistance / c.sensitivity;
        const float settled = kSettledSpeed * c.sensitivity;
        // putting it away: the holding hand back on the body (the body alone, not the lap: below), either side
        auto on_body = [&](int h, float margin) {
            for (int side : {-1, 1})
                if (in.tracked[h] && in_grab_zone(c, in.hand[h], side, margin, false)) return side;
            return 0;
        };
        auto in_zone = [&](int h, int side, float margin) { return in.tracked[h] && in_grab_zone(c, in.hand[h], side, margin); };
        // each hand's recent places (the body frame), for the reach: how far it has come over kReachWindow
        clock_ += std::max(0.0f, in.dt);
        for (int h = 0; h < 2; ++h) {
            if (!in.tracked[h] || !finite(in.hand[h])) continue;
            trailAt_[h] = (trailAt_[h] + 1) % kTrail;
            trail_[h][trailAt_[h]] = {in.hand[h], clock_, true};
        }
        auto moved = [&](int h) {
            float most = 0;
            if (!in.tracked[h]) return most;
            for (const TrailPoint& t : trail_[h])
                if (t.valid && clock_ - t.at <= kReachWindow) most = std::max(most, length(in.hand[h] - t.p));
            return most;
        };
        auto in_any_zone = [&](int h) { return in_zone(h, -1, 0.0f) || in_zone(h, 1, 0.0f); };
        for (float& r : reachCredit_) r = std::max(0.0f, r - std::max(0.0f, in.dt));
        // the reach (2026-11-23, the zone the body itself: the hands are held out from it): the hand came onto the body
        // from off it within kReachWindow (off again only kZoneMargin past its bounds). A hand resting on the body (at
        // the side, on the stomach) has to leave it and come back. (Moving 4 cm anywhere in the old, large zone took it
        // with no reach: "just standing there and holding grip brings it out")
        for (int h = 0; h < 2; ++h) {
            const float m = inZone_[h] ? kZoneMargin : 0.0f;
            const bool inside = in.tracked[h] && (in_zone(h, -1, m) || in_zone(h, 1, m));
            if (inside && !inZone_[h]) sinceEnter_[h] = 0;
            else if (inside) sinceEnter_[h] += std::max(0.0f, in.dt);
            inZone_[h] = inside;
        }
        auto reaching = [&](int h) {
            return (inZone_[h] && (sinceEnter_[h] <= kReachWindow || moved(h) >= kReachMove / c.sensitivity)) ||
                   (reachCredit_[h] > 0 && in_any_zone(h));
        };
        // (diagnostics) a grip pressed in the zone that doesn't take it: why
        auto refuse = [&](int h, const char* why) {
            if (e.refusedHand >= 0) return;
            e.refusedHand = h;
            e.refused = why;
            e.moved = moved(h);
        };
        bool gripPress[2];
        for (int h = 0; h < 2; ++h) {
            gripPress[h] = in.grip[h] && !gripWas_[h];
            gripWas_[h] = in.grip[h];
        }
        auto holster = [&](const char* why) {
            phase_ = Phase::Holstered;
            hand_ = -1;
            progress_ = 0;
            cooldown_ = kCooldown;
            e.why = why;
        };
        if (in.dismiss && phase_ != Phase::Holstered && phase_ != Phase::Reaching) {
            e.holstered = true;
            holster(in.dismissWhy ? in.dismissWhy : "the fallback button");
            return e;
        }
        switch (phase_) {
        case Phase::Holstered:
        case Phase::Reaching: {
            // one grab zone for both hands (the owner, 2026-11-22: "You should just have 1 grip zone both hands can use.
            // Which ever one pull grip first"): no hand claims it; the first grip pulled in it, either hand, takes the
            // device. (Until then the first hand to come in claimed it and only its grip counted: the left hand resting at
            // the side, in the whole-body zone, kept the right from ever taking it)
            if (phase_ == Phase::Holstered && in.summon && in.allowed && cooldown_ <= 0) {
                phase_ = Phase::Held;
                returnArmed_ = false;
                hand_ = std::clamp(in.summonHand, 0, 1);
                hip_ = hand_ == 0 ? -1 : 1;
                progress_ = 1;
                e.drawn = true;
                e.why = "the fallback button";
                return e;
            }
            if (!in.allowed || !c.holster || cooldown_ > 0) {
                for (int h = 0; h < 2; ++h)
                    if (gripPress[h] && in_any_zone(h))
                        refuse(h, !in.allowed ? "not allowed now (a menu, the view, an event)" : !c.holster ? "the holster is off"
                                                                                                  : "just put away (a moment's wait)");
                phase_ = Phase::Holstered;
                hand_ = -1;
                return e;
            }
            auto usable = [&](int h) { return !in.busy[h] && length(in.velocity[h]) <= settled; };
            auto zone_side = [&](int h, float margin) {
                for (int side : {-1, 1})
                    if (in_zone(h, side, margin)) return side;
                return 0;
            };
            // a grip pulled in the zone on a reach (the hand moved there just now): that hand takes it
            for (int h = 0; h < 2; ++h) {
                if (gripPress[h] && in_any_zone(h) && !(usable(h) && reaching(h)))
                    refuse(h, in.busy[h] ? "the hand is busy (an item, the sword, the wheel, a Cyclos Hand on something)"
                              : length(in.velocity[h]) > settled ? "the hand moving too fast"
                                                                 : "no reach (the hand was already on the body: in from off it)");
                if (!gripPress[h] || !usable(h) || !reaching(h)) continue;
                if (const int side = zone_side(h, 0.0f)) {
                    if (hand_ != h || phase_ != Phase::Reaching) e.reached = true;
                    hand_ = h;
                    hip_ = side;
                    grab(in, h);
                    return e;
                }
            }
            // (feedback only: a hand reaching into the zone, for its buzz; the one already reaching kept while it is)
            int inHand = -1, inSide = 0;
            if (hand_ >= 0 && usable(hand_) && reaching(hand_)) inSide = zone_side(hand_, kZoneMargin), inHand = inSide ? hand_ : -1;
            for (int h = 0; h < 2 && inHand < 0; ++h)
                if (usable(h) && reaching(h))
                    if (const int side = zone_side(h, 0.0f)) inHand = h, inSide = side;
            if (inHand < 0) {
                phase_ = Phase::Holstered;
                hand_ = -1;
                return e;
            }
            if (phase_ != Phase::Reaching || inHand != hand_) e.reached = true;
            phase_ = Phase::Reaching;
            hand_ = inHand;
            hip_ = inSide;
            return e;
        }
        case Phase::Grabbed:
        case Phase::Drawing: {
            if (!in.allowed) {  // (not allowed any more mid-draw: a menu, a view whose grips are its controls')
                e.cancelled = true;
                holster("not allowed now");
                return e;
            }
            if (phase_ == Phase::Grabbed && in.cancelGrab) {
                e.cancelled = true;
                holster("both grips held: the Cyclos Hands' toggle");
                return e;
            }
            if (!in.grip[hand_] || !in.tracked[hand_]) {
                e.cancelled = true;
                const int h = hand_;
                const bool letGo = !in.grip[hand_];
                holster(letGo ? "the grip let go before it was out" : "the hand lost tracking");
                // (a grip let go before it was out: taken again at once by the same hand's next grip there, no wait and
                // no new reach; the headset, 049530e: 21 of 30 grips let go before the pull, 8 next grips then refused
                // for the wait, many for no reach)
                if (letGo) {
                    cooldown_ = 0;
                    reachCredit_[h] = kReachCredit;
                }
                return e;
            }
            // the pull: how far the hand has come from where it took hold (any way: up, out or forward; the zone is
            // wide, so the way out of it differs from place to place)
            progress_ = std::clamp(length(in.hand[hand_] - grabAt_) / pull, 0.0f, 1.0f);
            if (phase_ == Phase::Grabbed && progress_ >= kGrabStart) phase_ = Phase::Drawing;
            if (phase_ == Phase::Drawing && progress_ >= 1.0f) {
                phase_ = Phase::Held;
                returnArmed_ = false;
                e.drawn = true;
            }
            return e;
        }
        // putting it away (2026-11-23, the headset: "I also can't put it away at all. As the put away point is not rumbling
        // or being indicated anywhere on my body"): it went back only with the holding hand within 14 cm of a fixed hip
        // point and held there 0.3 s, and slid out of it again ("returning", then "held", twice in the log). Now the same
        // body it comes out of: the holding hand back on the body (the body volume, either side; not the lap, so reading
        // it in the lap never puts it back) is ready to put it back (a firm buzz, ticks while there: vr_game.cpp), and its
        // grip pressed there puts it back. No timer: resting it against the body doesn't put it away by itself
        case Phase::Held:
            if (!in.tracked[hand_]) return e;  // held through a tracking gap
            // (taken out from the body, the hand is still on it: ready to put away only once it has left the body since)
            if (!on_body(hand_, kZoneMargin)) returnArmed_ = true;
            if (!returnArmed_) return e;
            if (const int side = on_body(hand_, 0.0f)) {
                phase_ = Phase::Returning;
                hip_ = side;
                dwell_ = 0;
                progress_ = 1;
                e.aligned = true;
            }
            return e;
        case Phase::Returning:
            if (in.tracked[hand_] && !on_body(hand_, kZoneMargin)) {
                phase_ = Phase::Held;  // taken off the body again: still held
                progress_ = 1;
                return e;
            }
            dwell_ += in.dt;
            if (gripPress[hand_]) {
                e.holstered = true;
                holster("put back on the body with the grip");
            }
            return e;
        }
        return e;
    }

private:
    void grab(const HolsterInput& in, int h) {
        phase_ = Phase::Grabbed;
        hand_ = h;
        grabAt_ = in.hand[h];
        progress_ = 0;
    }
    Phase phase_ = Phase::Holstered;
    int hand_ = -1, hip_ = -1;
    Vec3 grabAt_;
    float progress_ = 0, dwell_ = 0, cooldown_ = 0;
    bool gripWas_[2] = {};
    bool returnArmed_ = false;  // the holding hand has left the body since it came out (putting away needs it)
    struct TrailPoint {
        Vec3 p;
        float at = 0;
        bool valid = false;
    };
    TrailPoint trail_[2][kTrail] = {};   // each hand's recent places (the body frame) and when (clock_)
    int trailAt_[2] = {};
    float clock_ = 0;
    float reachCredit_[2] = {};  // (s left) kReachCredit
    bool inZone_[2] = {};        // each hand on the body (its way-off margin kept)
    float sinceEnter_[2] = {1e9f, 1e9f};  // (s) since it came onto it
};

// the device taken in this view (vr_game.cpp update_handheld): where the grips are a view's own controls (third person,
// the boat: its D-pad, the block) only with the God Hands on; elsewhere (first person on foot) always
// (2026-11-25, the owner: "Tablet should come out in both god hand and regular free roam boat modes") the boat's Free
// Roam Camera takes it with the Cyclos Hands off too, from the same whole-body grab zone (a hand reaching in first, so
// a resting hand's grip stays the boat's D-pad)
// (2026-11-25, the owner: "fix first person view on the boat, link can't pull out the tablet so make it so he can pull
// out the tablet just like in first person view on land") first person on the boat takes it too, the Cyclos Hands off:
// the same reach first, so a resting grip stays the boat's D-pad, as in the boat's Free Roam Camera
inline bool taken_in_view(bool gripsMapped, bool godHandsOn, bool freeRoam = false, bool boatFirstPerson = false) {
    return !gripsMapped || godHandsOn || freeRoam || boatFirstPerson;
}
// the sail (and the tiller) all Link holds: he sails the boat (vr_sail_view.h boat_hop: riding it in play, waiting at
// the tiller, steering or paddling; not the cannon or the salvage arm) and no boat weapon is out (the bow, the boomerang,
// the hookshot: boat_weapon_proc). His hands count as empty for the tablet then, as in the Free Roam Camera
inline bool sail_in_hands(bool sailing, bool boatWeapon) { return sailing && !boatWeapon; }
// whether the seated lap counts for taking it out (kLap). (The headset, 2026-11-25: in the boat's Free Roam Camera with
// the Cyclos Hands on, the hands held low in front to point at Link were in the lap: their rays were off there
// (g_hhInZone) and a grip for Link took the tablet. The owner: "Tablet needs to operate with the same rules as 1st
// person view on land in god hand mode on free roam boat, you need to reach for it".) With the Cyclos Hands on, the
// body alone: the tablet reached for at the waist or the side, the space in front left to the hands
inline bool lap_counts(bool seated, bool godHandsOn) { return seated && !godHandsOn; }
// (the same ask: "When player pulls out tablet in regular free roam boat mode, god hands appear to use the tablet and
// when they put it away the hands disappear too") the Cyclos Hands drawn for the tablet alone: the Free Roam Camera in
// play, the hands not turned on, the device out of its holster (grabbed, coming out, held or going back)
inline bool hands_for_tablet(bool freeRoamPlay, bool handsOn, Phase p) {
    return freeRoamPlay && !handsOn && p != Phase::Holstered && p != Phase::Reaching;
}

// ---- pointing at the screen (the owner, 2026-11-23: "if the players rotate their hand towards the tablet like their
// pointing at it. It should use the finger as the pointer ... See how we ray cast in God mode it should follow a similar
// logic but don't make it actually ray cast"): as the God Hands' finger (vr_god_hands.h finger_dir: along the
// controller's forward), the finger's line through the screen's face (no ray drawn, nothing picked by it: it only says
// the hand points there); then the touch is at the extended finger's tip, not the hand's usual point
constexpr float kPointFace = 0.5f, kPointFaceOut = 0.34f;   // the finger into the screen's face: cos 60 / 70 degrees
constexpr float kPointMargin = 0.04f, kPointMarginOut = 0.07f;  // (m) the line within this of the screen's edges
constexpr float kPointNear = 0.40f;                         // (m) the hand at most this far in front of the screen
constexpr float kPointReach = 0.04f;                        // (m) the extended finger's tip this much further along it
// whether the finger points at the screen: `screen` its pose (front +Z), `d` the device's size, `hand` where the finger
// starts (the hand's usual touch point), `finger` its direction; `was`: it did last time (looser to stop)
inline bool finger_points_at(const Pose& screen, const DeviceSize& d, Vec3 hand, Vec3 finger, bool was) {
    const Vec3 p = transform(inverse(screen), hand);  // (the screen's frame: screen_local, below)
    const Vec3 f = rotate(conjugate(screen.orientation), normalize(finger));
    if (!finite(p) || !finite(f) || p.z < -0.01f || p.z > kPointNear * (d.screenHeight / DeviceSize{}.screenHeight)) return false;
    if (-f.z < (was ? kPointFaceOut : kPointFace)) return false;  // (towards the face: z down into it)
    const float t = std::max(0.0f, p.z) / -f.z;
    const Vec3 hit = p + f * t;
    const float m = was ? kPointMarginOut : kPointMargin;
    return std::fabs(hit.x) <= d.screenWidth * 0.5f + m && std::fabs(hit.y) <= d.screenHeight * 0.5f + m;
}

// the two pointers (the hand's usual point, the extended finger's tip), both live: the one the hand's turn picks
// (`pointing`: the finger's tip) leads; while touching, a touch the leading one would let go (above `release` over the
// screen, or off it) goes on by the other if that one is on the screen
enum class Pointer { Hand, Finger };
inline Pointer pick_pointer(const Pose& screen, const DeviceSize& d, Vec3 hand, Vec3 tip, bool pointing, bool touching,
                            float release) {
    const Pointer lead = pointing ? Pointer::Finger : Pointer::Hand;
    if (!touching) return lead;
    auto on = [&](Vec3 w) {
        const Vec3 p = transform(inverse(screen), w);
        return finite(p) && p.z <= release && std::fabs(p.x) <= d.screenWidth * 0.5f && std::fabs(p.y) <= d.screenHeight * 0.5f;
    };
    if (on(lead == Pointer::Finger ? tip : hand)) return lead;
    const Pointer other = lead == Pointer::Finger ? Pointer::Hand : Pointer::Finger;
    return on(other == Pointer::Finger ? tip : hand) ? other : lead;
}

// ---- the touch screen

// the hand that touches: the one not holding the device (-1: none held)
inline int touch_hand(int holding) { return holding < 0 ? -1 : 1 - holding; }

constexpr int kScreenPixelsX = 854, kScreenPixelsY = 480;  // the GamePad screen
// (2026-12-08) the overlay's close button (View::overlay): a disc in the screen's top right corner, its centre in screen
// coordinates (0..1, v down) and its radius in screen heights; touched as the screen's other buttons are
constexpr float kCloseU = 0.935f, kCloseV = 0.09f, kCloseR = 0.065f;
inline bool close_button_hit(float u, float v) {
    const float dx = (u - kCloseU) * float(kScreenPixelsX) / float(kScreenPixelsY), dy = v - kCloseV;
    const float r = kCloseR * 1.3f;  // (a little larger than drawn: a fingertip's touch lands near, not on)
    return dx * dx + dy * dy <= r * r;
}

// a point in tracking space on the device's screen: x, y across it (metres from its centre), depth in front of it
inline Vec3 screen_local(const Pose& screen, Vec3 p) { return transform(inverse(screen), p); }
// across the screen (metres from its centre) to the touch's 0..1 from the top left (input::PadState tx / ty)
inline void screen_uv(const DeviceSize& d, float x, float y, float& u, float& v) {
    u = x / d.screenWidth + 0.5f;
    v = 0.5f - y / d.screenHeight;
}
// the touch's 0..1 to the GamePad screen's pixels
inline void uv_pixels(float u, float v, int& px, int& py) {
    px = std::clamp(int(u * float(kScreenPixelsX)), 0, kScreenPixelsX - 1);
    py = std::clamp(int(v * float(kScreenPixelsY)), 0, kScreenPixelsY - 1);
}

struct TouchInput {
    bool active = false;      // the device is held, the touch is on, nothing else has the screen
    bool tracked = false;     // the touching hand (and the holding one) are tracked
    Pose screen;              // the screen's pose (tracking space; its front face's centre, the device's frame)
    Vec3 fingertip;           // tracking space
    float dt = 0;             // seconds since the last update (0: no minimum hold, as in the unit tests)
};
// the touch screen's state each update: idle (no finger near), hovering (the finger near the screen, over it: the glow
// under it, nothing sent), touching (on it, still: a touch sent), dragging (on it, moved: the touch follows),
// releasing (the update the finger left it: the touch let go, the game acting on the release as the GamePad's would)
enum class TouchState { Idle, Hovering, Touching, Dragging, Releasing };
inline const char* touch_state_name(TouchState t) {
    switch (t) {
    case TouchState::Idle: return "idle";
    case TouchState::Hovering: return "hovering";
    case TouchState::Touching: return "touching";
    case TouchState::Dragging: return "dragging";
    case TouchState::Releasing: return "releasing";
    }
    return "?";
}
struct TouchEvent {
    TouchState state = TouchState::Idle;
    bool down = false, moved = false, up = false;
    bool touching = false;    // the finger is on the screen now
    bool hover = false;       // near the screen, over it (feedback)
    float u = 0, v = 0;       // where (0..1 from the top left), while touching or hovering
    float distance = 1;       // the fingertip's height over the screen (metres; feedback)
    const char* why = "";     // the release's reason
    // (diagnostics, vr_game.cpp TouchLog) the fingertip over the screen's area (no margin), and where (0..1, not
    // clamped: below 0 or above 1 off the screen's edge)
    bool over = false;
    float rawU = 0, rawV = 0;
};

class Touch {
public:
    // the depths (metres, at sensitivity 1): touched once the finger's surface (its centre less fingerRadius) is within
    // touchContact of the screen (6 mm from its centre by default), let go kGap further out (no flicker as the finger
    // rests on it); a finger pushed this far through still touches
    // (kThrough 0.15 since 2026-11-21, a player's log: all 17 touches let go at once, "the finger went through the
    // device", at 0.05: with nothing to stop it a poke carries on past the screen, 5 cm in about 50 ms, and the game
    // never saw the touch. Now the finger may go as far as the whole hand behind it)
    static constexpr float kGap = 0.010f, kThrough = 0.15f;
    // (2026-11-25, the owner: "the touch screen still was too hard to use for pressing the save button ... make it easier
    // to click menu buttons": of 23 tries in the log 18 were refused "from its side", the fingertip already 11 to 57 mm
    // into the device when it was over the screen, one hovering 3.1 mm over it, inside the 10.2 mm press depth) a new
    // touch: the fingertip over the screen (or within kEdge past its edge: the edge's buttons, the Save plate at its top,
    // held at the edge) between the press depth and this far in, whichever way it came; no "from in front" rule
    static constexpr float kNewThrough = 0.08f;
    // a touch lasts at least this long (the game reads its touch screen 30 times a second: a shorter one could fall
    // between two reads); one let go sooner stays down where it touched until then
    static constexpr float kMinHold = 0.10f;
    static constexpr float kHover = 0.06f;    // feedback from this far
    static constexpr float kEdge = 0.012f;    // a touch slid this far past the edge lets go
    static constexpr float kMoveEpsilon = 0.0005f;  // u/v change counted as a move
    // (2026-11-24, the Save plate: touches that reached the game there did nothing; in the log taps of 133 to 200 ms slid
    // 45 to 90 px and ended 10 to 31 px from where they went down, the tracking's shake and the finger lifting, where
    // the GamePad's own finger stays within a few. A thin button at the screen's top was left before it let go) a touch
    // stays where it went down until the finger has moved this far across the screen (metres, at the device's size 1):
    // then it drags, following the finger from there
    static constexpr float kSlop = 0.006f;

    bool touching() const { return touching_; }
    float u() const { return u_; }
    float v() const { return v_; }

    TouchEvent update(const TouchInput& in, const HandheldConfig& c) {
        TouchEvent e;
        const DeviceSize d = device_size(c);
        auto release = [&](const char* why) {
            if (touching_) {
                e.up = true;
                e.why = why;
            }
            touching_ = false;
            holding_ = false;
            armed_ = false;  // (the next touch once the finger has left the touch's zone: no double tap on a blink)
        };
        if (touching_) heldFor_ += std::max(0.0f, in.dt);
        if (!in.active || !c.touch) {
            release(!in.active ? "the screen is not in use" : "touch is off");
            haveLast_ = false;
            e.state = e.up ? TouchState::Releasing : TouchState::Idle;
            return e;
        }
        if (!in.tracked || !finite(in.fingertip)) {
            release("tracking was lost");
            haveLast_ = false;
            e.state = e.up ? TouchState::Releasing : TouchState::Idle;
            return e;
        }
        Vec3 p = screen_local(in.screen, in.fingertip) + c.touchOffset;
        if (touching_) p.x += offX_, p.y += offY_;  // (rebase: the other point carried on where this one was)
        const float press = (c.touchContact + c.fingerRadius) * c.touchSensitivity, rel = press + kGap * c.touchSensitivity;
        const float hx = d.screenWidth * 0.5f, hy = d.screenHeight * 0.5f;
        // (2026-11-22, the touch audit: of 27 touches in a headset run 11 went down in the screen's top quarter, 4 in
        // its top 12 pixel rows: a finger coming down onto the screen moves across it too, and the read after it
        // reached the surface was taken as where it went down; at 30 to 90 reads a second a finger moving 0.3 m/s
        // across goes 3 to 10 mm, 10 to 35 of the screen's pixels) the down at the point the finger met the surface:
        // between the read before (above it) and this one, where its depth crossed the press depth
        const Vec3 raw = p;
        Vec3 at = p;
        const bool crossed = !touching_ && haveLast_ && last_.z > press && p.z <= press && last_.z - p.z > 1e-5f;
        if (crossed) {
            const float t = std::clamp((last_.z - press) / (last_.z - p.z), 0.0f, 1.0f);
            at = lerp(last_, p, t);
        }
        last_ = raw;
        haveLast_ = true;
        const bool over = std::fabs(p.x) <= hx && std::fabs(p.y) <= hy;
        const bool nearEdge = std::fabs(p.x) <= hx + kEdge && std::fabs(p.y) <= hy + kEdge;
        const bool overAt = std::fabs(at.x) <= hx && std::fabs(at.y) <= hy;
        e.distance = p.z;
        e.over = over;
        float u, v;
        screen_uv(d, p.x, p.y, u, v);
        e.rawU = u, e.rawV = v;
        u = std::clamp(u, 0.0f, 1.0f), v = std::clamp(v, 0.0f, 1.0f);
        if (touching_) {
            const char* why = p.z > rel ? "the finger left the screen" : p.z < -kThrough ? "the finger went through the device"
                              : !nearEdge ? "the finger slid off the screen" : nullptr;
            if (!why) {
                holding_ = false;  // (on the screen: a touch as ever; back on it within the hold, a touch again)
            } else if (in.dt > 0 && heldFor_ < kMinHold) {
                // (kMinHold) a quick touch held where it touched until the game has surely read it
                holding_ = true;
                holdWhy_ = why;
            } else {
                release(why);
            }
            if (holding_ && heldFor_ >= kMinHold) release(holdWhy_);
        }
        const bool inZone = p.z <= press && p.z >= -kNewThrough && (over || overAt || nearEdge);
        if (!touching_ && !inZone) armed_ = true;
        if (!touching_ && !e.up && inZone && armed_) {
            // (kNewThrough) down where it met the surface (`at`, crossed since the last read) or where it is, held on the
            // screen. (Until 2026-11-25 only a finger from in front: the last read over the screen and above the press
            // depth, or its press depth crossed over the screen since; most real presses were refused by it)
            touching_ = true;
            e.down = true;
            float du, dv;
            screen_uv(d, at.x, at.y, du, dv);
            u_ = std::clamp(du, 0.0f, 1.0f), v_ = std::clamp(dv, 0.0f, 1.0f);
            u = u_, v = v_;  // (no move counted on the down itself)
            heldFor_ = 0;
            holding_ = false;
            downX_ = at.x, downY_ = at.y;
            offX_ = offY_ = 0;
        }
        const float slop = kSlop * (d.screenWidth / DeviceSize{}.screenWidth);
        const bool beyondSlop = dragged_ || std::hypot(p.x - downX_, p.y - downY_) > slop;
        if (touching_ && !e.down && !holding_ && beyondSlop && (std::fabs(u - u_) > kMoveEpsilon || std::fabs(v - v_) > kMoveEpsilon)) {
            e.moved = true;
            dragged_ = true;
            u_ = u, v_ = v;
        }
        if (e.down) dragged_ = false;
        e.touching = touching_;
        e.hover = !touching_ && over && p.z > 0 && p.z < kHover;
        if (touching_) e.u = u_, e.v = v_;
        else if (e.hover) e.u = u, e.v = v;
        else if (e.up) e.u = u_, e.v = v_;
        e.state = e.up ? TouchState::Releasing : touching_ ? (dragged_ ? TouchState::Dragging : TouchState::Touching)
                  : e.hover ? TouchState::Hovering : TouchState::Idle;
        return e;
    }
    // the point fed in changes to another (vr_game.cpp: the lead between the hand's point and the extended finger's
    // tip, up to 7 cm apart): `previous` is where the new point was at the last read (tracking space, on `screen` as it
    // was then), so its own way in is judged, not a jump from the other's. (2026-11-24, a headset log: 9 of 10 touches
    // refused "from its side" came the read after the lead went to the hand's point, already 11 to 23 mm behind the
    // surface, with the last read's place the finger's tip's.) While touching, the touch carries on from where it was
    // across the screen: the new point offset onto the old one's place (no jump: a tap stays a tap), until let go
    void rebase(const Pose& screen, Vec3 previous, const HandheldConfig& c) {
        if (!finite(previous)) return;
        const Vec3 p = screen_local(screen, previous) + c.touchOffset;
        if (!finite(p)) return;
        if (touching_) {
            if (haveLast_) offX_ = last_.x - p.x, offY_ = last_.y - p.y;
            return;
        }
        last_ = p;
        haveLast_ = true;
    }
    // let go now (the device put away, a menu took the screen)
    bool cancel() {
        const bool was = touching_;
        if (was) armed_ = false;
        touching_ = false;
        holding_ = false;
        haveLast_ = false;
        return was;
    }

private:
    bool touching_ = false, dragged_ = false;
    bool armed_ = true;             // a new touch may begin (false after one ends, until the finger leaves its zone)
    bool holding_ = false;          // let go but held for kMinHold (where it touched)
    float heldFor_ = 0;             // seconds since the touch began
    const char* holdWhy_ = "";
    float u_ = 0, v_ = 0;
    float downX_ = 0, downY_ = 0;   // where it went down (the screen's frame, metres): kSlop
    float offX_ = 0, offY_ = 0;     // (rebase while touching) the point fed in onto the last one's place
    Vec3 last_;                     // the fingertip at the last read (the screen's frame): where it met the surface
    bool haveLast_ = false;
};

// ---- between the threads: the game thread sets what is drawn (vr_game.cpp update_handheld, each pad read), the render
// thread draws the device and its screen into the eyes' pictures (vulkan/vr_vulkan.cpp)
struct View {
    bool visible = false;     // drawn this frame (taken out, held or going back)
    bool held = false;        // in the hand: the GamePad screen is on it (the floating panel is not shown meanwhile,
                              // except for the VR settings menu)
    bool docked = false;      // in no hand, in front of you (SongStand): its screen lit; the floating panel is as before
    // (2026-12-09, the owner: "a copied overlay on to our tablet with the X button to close", "it should always be the
    // full treasure map") the screen shows VR's own copy of the treasure chart (vr_chart_copy.h, composed from the game's
    // pictures), with a close button in its top right corner (update_handheld). Never the game's TV picture
    bool overlay = false;
    Pose pose;                // the device's frame (tracking space; origin the screen's centre on the front face)
    float scale = 1.0f;       // vr.gamepad.scale
    // feedback on the screen: the fingertip's dot (hover: faint, growing as it nears; touching: bright)
    bool hover = false, touching = false;
    float u = 0, v = 0, distance = 1;
    bool aligned = false;     // held at a hip, about to go in (a faint glow)
    // Link's hand space (the owner's choice, 2026-11-22: "Tablet to Link's hands"): the device and the touch are worked
    // out at the controllers' own places, the device 1/linkK times its size there, and drawn with its place scaled by
    // `linkK` about the eyes' middle, as Link's hands are drawn (his arm over yours: vr_game.cpp link_arms, lag.k): at
    // his hands, at its own size (`scale`: "the tablet's too small", the headset, 2026-11-22, when its size was scaled
    // with its place). 1: drawn as worked out (True size, third person, the God Hands)
    float linkK = 1.0f;
    int holding = -1;         // the hand holding it (-1 none): the God Hands draw that hand before the device
    // the touching hand's shape, drawn into depth only just before the device, so the device is hidden behind it and
    // the holding hand stays behind the device: Link's hand shape (vr_god_hands.h's, read from the game files: open, or
    // the fist while `proxyFist`) at his hand joint as the game drew it (drawn_hand: side -1 left, 1 right). With none
    // drawn lately, no hole (a hole off his hand showed the world as a second hand, the headset, 2026-11-22)
    bool pointing = false;    // the finger points at the screen: the touch at its tip (feedback, the log)
    bool proxy = false;
    int proxySide = 1;
    bool proxyFist = false;
};
// Link's hands as the game drew them (vr_game.cpp frame_correct, each time his body is drawn): each hand joint's matrix,
// his hand model's units to the tracking space, column-major 4x4, in the drawn space (as the eyes see it: no as_drawn)
// `model`: which of his arms that joint is (-1 his left, 1 his right: the shape the game draws there, vr_god_hands.h
// kDrawnOpenMesh), 0 the controller's side; usually the same, not when his arms' sets are swapped (vr_game.cpp g_jointSet)
void set_drawn_hand(int side, const float m[16], int model = 0);
// the last one within `maxAge` seconds (false: none)
bool drawn_hand(int side, float m[16], float maxAge, int* model = nullptr);
// the view as drawn: Link's hand space applied (scaled by linkK about `eyesMiddle`, the eyes the picture is drawn for)
inline Pose scale_about(const Pose& p, Vec3 centre, float k) { return {p.orientation, centre + (p.position - centre) * k}; }
inline View as_drawn(const View& v, Vec3 eyesMiddle) {
    View d = v;
    const float k = std::isfinite(v.linkK) && v.linkK > 0.05f ? v.linkK : 1.0f;
    if (k == 1.0f || !finite(eyesMiddle)) return d;
    d.pose = scale_about(v.pose, eyesMiddle, k);  // (its size stays `scale`: worked out 1/k as large)
    d.distance = v.distance * k;
    return d;
}
// The song list while conducting (the owner, 2026-11-29: "when you look down the tablet should be visible and displaying
// the song list menu"): the device stands in front of the body, below the eyes, facing them, and shows while you look
// down. Placed as conducting begins and left there (a turn or a step moves it only while it is not shown)
struct SongStand {
    static constexpr float kShow = 25.0f, kHide = 17.0f;      // (degrees) the head down to show it, and up again to hide
    static constexpr float kDown = 0.45f, kAhead = 0.42f;     // (m) from the head
    static constexpr float kTurn = 50.0f, kStep = 0.25f;      // (degrees, m) placed again past these
    bool placed = false, shown = false;
    float yaw = 0;
    Vec3 at;
    Pose pose;
    void reset() { placed = shown = false; }
    bool update(const Pose& head) {
        const Vec3 f = rotate(head.orientation, {0, 0, -1});
        if (!finite(f) || !finite(head.position)) return shown = false;
        const float down = std::asin(std::clamp(-f.y, -1.0f, 1.0f)) / kDegrees;
        // (looking nearly straight down the way ahead is the head's top)
        Vec3 level = std::hypot(f.x, f.z) > 0.2f ? f : rotate(head.orientation, {0, 1, 0});
        const float headYaw = std::atan2(-level.x, -level.z);
        const float turned = std::fabs(std::remainder(headYaw - yaw, 2 * kPi)) / kDegrees;
        if (!placed || (!shown && (turned > kTurn || length(head.position - at) > kStep))) {
            placed = true, yaw = headYaw, at = head.position;
            const Pose upright{yaw_quat(yaw), at};
            const Vec3 p = at + rotate(upright.orientation, {0, -kDown, -kAhead});
            pose = {readable_orientation(p, upright, 0), p};
        }
        return shown = down > (shown ? kHide : kShow);
    }
};
void set_view(const View& v);
// render thread: the device as last set (false: nothing drawn)
bool view(View& out);

}  // namespace vr::handheld
