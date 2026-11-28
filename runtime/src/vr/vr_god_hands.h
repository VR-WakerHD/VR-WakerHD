// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// God Hands (docs/VR_GOD_HANDS_PLAN.md): two translucent hands that belong to the VR player, only in the boat's Free
// Roam Camera. They are their own model, never Link's: copied from Link's hand (the "hands" model of Link.bfres, from
// the player's own game files, read at start), made simple and smooth, and drawn as a layer over the world's picture
// in the tracking space (vulkan/vr_god_hands_draw.cpp), placed from the controllers alone. The Free Roam Camera's zoom,
// slide and focus never enter their transform: they are drawn with the eyes' tracking-space poses, not the game's.
//
// Pure here (tested in vr_test.cpp): the settings, the mesh's simplification and mirroring, the hands' poses. The game
// thread sets the view (vr_game.cpp update_god_hands); the render thread draws it.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "vr_math.h"

namespace vr::god_hands {

// the tolerances (settings.ini vr.godHands.target*, sanitize below)
struct TargetingConfig {
    // (radians, 5 degrees; 3 until 2026-11-26, a player: "it's a bit hard to select the boat and or Link") past a target's
    // outline as seen: still acquired (forgiving)
    // (10 degrees since 2026-11-28, the owner's settings)
    float tolerance = 0.17453293f;
    float keep = 1.15f;          // the locked target kept out to this times its outline and tolerance (no flicker)
    float switchMargin = 0.25f;  // a near miss takes over from another near miss only this much nearer (tolerance bands)
    float switchTime = 0.08f;    // (s) ... for this long (a clear point on another target switches at once)
    float acquireTime = 0.0f;    // (s) a first target held this long before its ray shows (0: at once)
    float fadeIn = 0.08f, fadeOut = 0.12f;  // (s) the ray growing in on a lock, thinning out on a loss
    // one target over another as seen (Link on the deck): the smaller one is what the ray is on when its outline is at
    // most this share of the other's (the owner, 2026-11-22: "in areas where there is overlap ... select link")
    static constexpr float kOver = 0.7f;
};
inline TargetingConfig sanitize(TargetingConfig k) {
    const TargetingConfig d;
    auto fix = [](float v, float lo, float hi, float def) { return std::isfinite(v) ? std::clamp(v, lo, hi) : def; };
    k.tolerance = fix(k.tolerance, 0.0f, 0.2f, d.tolerance);
    k.keep = fix(k.keep, 1.0f, 1.6f, d.keep);
    k.switchMargin = fix(k.switchMargin, 0.0f, 1.0f, d.switchMargin);
    k.switchTime = fix(k.switchTime, 0.0f, 0.5f, d.switchTime);
    k.acquireTime = fix(k.acquireTime, 0.0f, 0.5f, d.acquireTime);
    k.fadeIn = fix(k.fadeIn, 0.0f, 0.5f, d.fadeIn);
    k.fadeOut = fix(k.fadeOut, 0.0f, 0.5f, d.fadeOut);
    return k;
}

struct GodHandsConfig {
    bool enabled = true;     // vr.godHands
    float opacity = 0.45f;   // vr.godHands.opacity: 0.15..0.9
    float scale = 1.3f;      // vr.godHands.scale: 0.6..2 times a real hand's size (a little larger: they are a god's)
    // each hand's grab distance: how far along its palm's ray it can take something (metres at the Free Roam view's
    // scale, about 100 game units a metre; the owner, 2026-11-22: "reach meant ... the grab distance it can grab link
    // from", not how far the hands push forward: the hands stay at the controllers)
    float reachMax[2] = {60.0f, 60.0f};       // vr.godHands.reachLeft, reachRight: 2..60
    // a character held (CaptureLifecycle, below): how far under the palm he hangs (game units), and the release speed's
    // share of the hand's
    float holdDrop = 40.0f;                   // vr.godHands.holdDrop: 0..150
    float holdOut = 150.0f;                   // vr.godHands.holdOut: 0..400, out from the hand away from the eyes (he is
                                              // the game's size: held at the hand itself he filled the view)
    float throwScale = 1.96f;                 // vr.godHands.throwScale: 0.2..2
    // (2026-11-26, a player: "You have to angle your hand slightly down to highlight them") the finger's ray tilted down
    // from the line through the fist (the grip pose's forward) by this (degrees; finger_dir). The controller's own
    // pointer (OpenXR's aim pose) is 60 below that line on PS VR2 (the log: "its pointing ray is -60.0 degrees above the
    // line through the fist"); 0 the ray as before
    float rayPitch = 30.0f;                   // vr.godHands.rayPitch: 0..60
    // a slap (slap_swing): the hand's speed across the line from the eye (m/s) at least slapSpeed, and at least
    // slapAcross times its speed out along that line (a reach out to point moves along it)
    // (0.75 since 2026-11-26, 1.2 before: "too hard to push the boat forward or slap it around"; the log's refused
    // slaps were 0.78 to 1.04 m/s across)
    // (0.5 since 2026-11-28, the owner's settings; thrustSpeed 0.8 and thrustForward 0.72 too)
    float slapSpeed = 0.5f;                   // vr.godHands.slapSpeed: 0.5..3
    float slapAcross = 1.0f;                  // vr.godHands.slapAcross: 0.3..3
    // a thrust (thrust_push): the hand's speed forward from the head (m/s) at least thrustSpeed, and that forward
    // movement at least thrustForward of its whole speed (the sword's stab share)
    // (1.1 since 2026-11-26, 1.6 before, the same feedback: the log's refused thrusts were 0.82 to 1.16 m/s forward)
    float thrustSpeed = 0.8f;                 // vr.godHands.thrustSpeed: 0.8..4
    float thrustForward = 0.72f;              // vr.godHands.thrustForward: 0.5..0.98
    TargetingConfig targeting;                // vr.godHands.target* (below: Targeter)
};
inline GodHandsConfig sanitize(GodHandsConfig c) {
    const GodHandsConfig d;
    c.opacity = std::isfinite(c.opacity) ? std::clamp(c.opacity, 0.15f, 0.9f) : d.opacity;
    c.scale = std::isfinite(c.scale) ? std::clamp(c.scale, 0.6f, 2.0f) : d.scale;
    for (int h = 0; h < 2; ++h) c.reachMax[h] = std::isfinite(c.reachMax[h]) ? std::clamp(c.reachMax[h], 2.0f, 60.0f) : d.reachMax[h];
    c.holdDrop = std::isfinite(c.holdDrop) ? std::clamp(c.holdDrop, 0.0f, 150.0f) : d.holdDrop;
    c.holdOut = std::isfinite(c.holdOut) ? std::clamp(c.holdOut, 0.0f, 400.0f) : d.holdOut;
    c.throwScale = std::isfinite(c.throwScale) ? std::clamp(c.throwScale, 0.2f, 2.0f) : d.throwScale;
    c.rayPitch = std::isfinite(c.rayPitch) ? std::clamp(c.rayPitch, 0.0f, 60.0f) : d.rayPitch;
    c.slapSpeed = std::isfinite(c.slapSpeed) ? std::clamp(c.slapSpeed, 0.5f, 3.0f) : d.slapSpeed;
    c.slapAcross = std::isfinite(c.slapAcross) ? std::clamp(c.slapAcross, 0.3f, 3.0f) : d.slapAcross;
    c.thrustSpeed = std::isfinite(c.thrustSpeed) ? std::clamp(c.thrustSpeed, 0.8f, 4.0f) : d.thrustSpeed;
    c.thrustForward = std::isfinite(c.thrustForward) ? std::clamp(c.thrustForward, 0.5f, 0.98f) : d.thrustForward;
    c.targeting = sanitize(c.targeting);
    return c;
}

// a throwing motion of the hand (as the bombs': vr_game.cpp kThrowSpeed, kThrowAcross): fast enough, and enough of it
// not straight up or down (lifting and lowering the hand doesn't throw)
inline bool throw_motion(Vec3 handVelocity, float speed, float across) {
    return length(handVelocity) > speed && std::sqrt(handVelocity.x * handVelocity.x + handVelocity.z * handVelocity.z) > across;
}

// ---- the mesh: Link's hand, simplified

struct Mesh {
    std::vector<Vec3> p, n;                       // points and smooth normals
    std::vector<std::array<uint32_t, 3>> tris;    // counter-clockwise seen from outside
};
// the source's triangles (its points in Link's model units), merged onto a grid of `cell` units (vertex clustering:
// small details go, the shape stays), degenerate and repeated triangles dropped, then smoothed (`smooth` passes of
// moving each point a little towards its neighbours' middle: the stylized, rounded look) and given smooth normals
inline Mesh simplify(const std::vector<std::array<double, 3>>& points, const std::vector<std::array<uint32_t, 3>>& tris,
                     float cell, int smooth = 2) {
    Mesh m;
    if (!(cell > 0)) return m;
    std::unordered_map<int64_t, uint32_t> cellOf;
    std::vector<Vec3> sum;
    std::vector<int> count;
    std::vector<uint32_t> remap(points.size(), ~0u);
    auto key = [&](const std::array<double, 3>& q) {
        const int64_t x = int64_t(std::floor(q[0] / cell)), y = int64_t(std::floor(q[1] / cell)), z = int64_t(std::floor(q[2] / cell));
        return ((x & 0x1FFFFF) << 42) | ((y & 0x1FFFFF) << 21) | (z & 0x1FFFFF);
    };
    for (size_t i = 0; i < points.size(); ++i) {
        const auto& q = points[i];
        if (!std::isfinite(q[0]) || !std::isfinite(q[1]) || !std::isfinite(q[2])) continue;
        const int64_t k = key(q);
        auto it = cellOf.find(k);
        if (it == cellOf.end()) {
            it = cellOf.emplace(k, uint32_t(sum.size())).first;
            sum.push_back({});
            count.push_back(0);
        }
        sum[it->second] = sum[it->second] + Vec3{float(q[0]), float(q[1]), float(q[2])};
        ++count[it->second];
        remap[i] = it->second;
    }
    m.p.resize(sum.size());
    for (size_t i = 0; i < sum.size(); ++i) m.p[i] = sum[i] * (1.0f / float(count[i]));
    std::unordered_map<uint64_t, bool> seen;
    for (const auto& t : tris) {
        if (t[0] >= remap.size() || t[1] >= remap.size() || t[2] >= remap.size()) continue;
        const uint32_t a = remap[t[0]], b = remap[t[1]], c = remap[t[2]];
        if (a == ~0u || b == ~0u || c == ~0u || a == b || b == c || a == c) continue;
        // the same triangle twice (either winding of its points): kept once
        uint32_t s[3] = {a, b, c};
        std::sort(s, s + 3);
        const uint64_t k = (uint64_t(s[0]) << 42) | (uint64_t(s[1]) << 21) | s[2];
        if (seen.count(k)) continue;
        seen[k] = true;
        m.tris.push_back({a, b, c});
    }
    // smoothing (each point towards its neighbours' middle, half way)
    for (int pass = 0; pass < smooth; ++pass) {
        std::vector<Vec3> acc(m.p.size());
        std::vector<int> nb(m.p.size(), 0);
        for (const auto& t : m.tris)
            for (int k = 0; k < 3; ++k) {
                acc[t[k]] = acc[t[k]] + m.p[t[(k + 1) % 3]] + m.p[t[(k + 2) % 3]];
                nb[t[k]] += 2;
            }
        for (size_t i = 0; i < m.p.size(); ++i)
            if (nb[i]) m.p[i] = lerp(m.p[i], acc[i] * (1.0f / float(nb[i])), 0.5f);
    }
    // smooth normals: each point's triangles' normals, weighted by their area
    m.n.assign(m.p.size(), Vec3{});
    for (const auto& t : m.tris) {
        const Vec3 w = cross(m.p[t[1]] - m.p[t[0]], m.p[t[2]] - m.p[t[0]]);
        for (int k = 0; k < 3; ++k) m.n[t[k]] = m.n[t[k]] + w;
    }
    for (auto& v : m.n) v = normalize(v, {0, 0, 1});
    return m;
}
// the other hand: mirrored across the model's Y (as the game's right hands mirror its left ones), its triangles wound
// the other way so they still face out
inline Mesh mirror_y(const Mesh& in) {
    Mesh m = in;
    for (auto& v : m.p) v.y = -v.y;
    for (auto& v : m.n) v.y = -v.y;
    for (auto& t : m.tris) std::swap(t[1], t[2]);
    return m;
}

// ---- the hands' poses

// Link's open hand (hands / Polygon5, on his left hand's bone cl_LhandG: a left hand's geometry): its fingers along +X,
// its thumb on +Y, its palm facing +Z (the thumb lies on that side, in the open hand and the fist: measured from the
// game's shapes, 2026-11-22). Our left hand uses it as it is, our right its mirror image across Y (thumb on -Y). Until
// 2026-11-22 the two were the other way round and the palm taken as -Z: the headset showed "the palms are facing
// outwards ... they need to face inwards". A hand in the controller's grip pose: the fingers forward (-Z), the thumb up
// (+Y), the palm facing the handle (+X for a left hand, -X for a right one: OpenXR's grip pose)
inline Quat model_to_grip(int side) {
    // the model's axes in the grip pose's frame (from_basis: where its +X, +Y, +Z go)
    return side < 0 ? from_basis({0, 0, -1}, {0, 1, 0}, {1, 0, 0}) : from_basis({0, 0, -1}, {0, -1, 0}, {-1, 0, 0});
}
constexpr float kMetresPerUnit = 0.0118f;  // Link's hand (about 16 units, wrist to fingertips) at 19 cm, a real hand's
constexpr Vec3 kPalmCentre{5.0f, 0.0f, 1.0f};  // (model units) the point that sits at the controller's grip (palm side)
// a hand's model pose (tracking space) from its controller's grip pose: the palm's centre at the grip, scaled
inline Pose hand_pose(const Pose& grip, int side, const GodHandsConfig& c) {
    const Quat o = normalize(grip.orientation * model_to_grip(side));
    const float s = kMetresPerUnit * c.scale;
    const Vec3 palm{kPalmCentre.x, side < 0 ? kPalmCentre.y : -kPalmCentre.y, kPalmCentre.z};  // (the right: mirrored)
    return {o, grip.position - rotate(o, palm * s)};
}
inline float model_scale(const GodHandsConfig& c) { return kMetresPerUnit * c.scale; }
// the open hand's index fingertip (model units, the left hand: on the thumb's side, +Y; measured from the game's shape,
// 2026-11-22). The handheld GamePad's touch uses it while the God Hands are shown (asked for: "the god hands don't work
// with the tablet touch screen make them work with it too"): the controller's own fingertip estimate is a normal
// hand's, where the larger God Hand's finger isn't
constexpr Vec3 kIndexTip{12.0f, 2.6f, -6.6f};
inline Vec3 index_tip(const Pose& grip, int side, const GodHandsConfig& c);

inline Vec3 index_tip(const Pose& grip, int side, const GodHandsConfig& c) {
    const Pose p = hand_pose(grip, side, c);
    const Vec3 t{kIndexTip.x, side < 0 ? kIndexTip.y : -kIndexTip.y, kIndexTip.z};  // (the right: mirrored)
    return transform(p, t * model_scale(c));
}
// ---- Link's own hands as the game draws them (first person, the handheld GamePad: its touch and the touching hand's
// cut-out, vr_handheld.h View::proxy). With empty hands the game draws his body's own open hands: the "cl" model's shapes
// cl_LhandA__ear_5_ and cl_RhandA__ear_6_ on his hand joints 8 and 12 (vr_game.cpp apply_hands: hand index 0), each
// side its own mesh (not one mirrored), in that joint's own units: the wrist at the origin, the fingers straight along
// +X, the thumb on +Y for the left hand and -Y for the right. NOT the God Hands' shape above: that is the separate
// "hands" model's G pose (Polygon5), its fingers bent 8 units to -Z and its thumb spread. Until 2026-11-23 the touch and
// the cut-out used it on his hand joint: the cut-out was a second hand pointing another way beside his real one (the
// headset video: "weird double ghost hand ... the ghost hand is the one that works for selection") and the touch sat
// at that hand's fingertip, 6.7 units off his drawn finger (about 11 cm of the controller's travel at k 0.59)
// his open hands' index fingertips, the touch's sphere's centre ([0] left, [1] right; measured from the game's two
// shapes, 2026-11-23): in the finger's middle (its thickness, z -0.85 to 0.9), one default finger radius (0.6 units, 6 mm:
// vr.gamepad.touch.fingerRadius) back from its end (x 11.7), so a poke touches as his drawn finger meets the screen
constexpr Vec3 kDrawnIndexTip[2] = {{11.1f, 3.0f, 0.0f}, {11.1f, -2.7f, 0.0f}};
inline Vec3 drawn_index_tip(int side) { return kDrawnIndexTip[side > 0 ? 1 : 0]; }
// the way his fingers point as drawn (pointing at the screen: the extended tip along the finger you see): his hand
// joint's +X (both shapes' fingers lie along it; the joints aren't mirrored)
inline Vec3 drawn_finger_dir(const float m[16]) { return normalize(Vec3{m[0], m[1], m[2]}); }
// that fingertip through his hand joint's matrix as drawn (column-major 4x4: his model's units to the tracking space;
// vr_handheld.h drawn_hand)
inline Vec3 drawn_fingertip(const float m[16], int side) {
    const Vec3 t = drawn_index_tip(side);
    return {m[0] * t.x + m[4] * t.y + m[8] * t.z + m[12], m[1] * t.x + m[5] * t.y + m[9] * t.z + m[13],
            m[2] * t.x + m[6] * t.y + m[10] * t.z + m[14]};
}
// Link's own hand at a controller, when no drawn hand has come lately: his wrist, the model's origin, where the
// controller is (his arm's IK puts his hand joint there: vr_game.cpp link_arms), turned as the God Hands are
// (model_to_grip: the palm towards the handle). `metresPerUnit` his model's size
inline Pose link_hand_pose(const Pose& grip, int side) { return {normalize(grip.orientation * model_to_grip(side)), grip.position}; }
inline Vec3 link_index_tip(const Pose& grip, int side, float metresPerUnit) {
    return transform(link_hand_pose(grip, side), drawn_index_tip(side) * metresPerUnit);
}
// the hand shapes read from the game files (vr_god_hands.cpp meshes): [0] [1] the God Hands' left open and fist, [2] [3]
// their right (mirrored), [4] [5] Link's own open left and right hands as the game draws them (above)
constexpr int kMeshCount = 6;
constexpr int kDrawnOpenMesh[2] = {4, 5};

// ---- reaching the world (the owner's design, 2026-11-22): the hands are a layer over the picture, so what they touch is
// judged as seen, from the eye through the hand. World points in game units (the Free Roam view's mapping turns
// tracking-space points into them). A hand swung through the boat without the grip pushes it the way it swung; the
// grip with the hand over the boat takes it: it stays under the hand as seen, at its own distance (pushing the hand
// away or pulling it in moves it further or nearer), turns with the hand's turn, and goes with the hand's speed when let go

// the angle (radians) between where the hand points from the eye and a target
inline float seen_angle(Vec3 eye, Vec3 hand, Vec3 target) {
    const Vec3 a = hand - eye, b = target - eye;
    const float la = length(a), lb = length(b);
    if (!(la > 1e-4f) || !(lb > 1e-4f)) return kPi;
    return std::acos(std::clamp(dot(a, b) / (la * lb), -1.0f, 1.0f));
}
// how big a target of radius r looks from the eye (half its angle)
inline float seen_radius(Vec3 eye, Vec3 target, float r) {
    const float d = length(target - eye);
    return d > r ? std::asin(r / d) : kPi / 2;
}
// the hand over the target as seen: within the target's own size plus `margin` radians ("relatively close")
inline bool over(Vec3 eye, Vec3 hand, Vec3 target, float radius, float margin) {
    return seen_angle(eye, hand, target) <= seen_radius(eye, target, radius) + margin;
}
// a swing through the target: the hand's movement over one step crossed it as seen (from one side of it to the
// other, or through it), fast enough to count (`speed`, the hand's metres per second, above `minSpeed`)
inline bool swept_through(Vec3 eye, Vec3 from, Vec3 to, Vec3 target, float radius, float speed, float minSpeed) {
    if (!(speed >= minSpeed)) return false;
    // the closest the swing's points came to the target as seen (sampled along it)
    for (int i = 0; i <= 8; ++i)
        if (over(eye, lerp(from, to, float(i) / 8.0f), target, radius, 0.0f)) return true;
    return false;
}
// a slap's swing (2026-11-26, a player: "slapping the boat around is too hard now"): told from a reach by how the hand
// moves, not where it points. (The headset, 2026-11-25: "i tried to select link and the boat and they never got selected
// the boat just kept getting pushed away": a reach out to point crossed the boat as seen faster than kGhPushSpeed and
// threw it. The fix then refused every hand pointing or with its ray on a target, and an open hand swung at the boat
// faces forward, so nearly every slap was refused.) A reach to point moves the hand forward, away from the body; a slap
// sweeps it sideways, down or up. (Not judged against the line from the eye: a reach out from the chest moves mostly
// across that line, the hand starting well below the eyes, so it would have passed for a slap.) Swing: the hand's speed
// off the head's flat forward (`velocity` in the tracking space, m/s; `headForward` where the head faces) at least
// `speed`, and at least `acrossRatio` times its speed along it (forward or back). `across`, `out` given back (the log)
struct SlapSwing { bool swing = false; float across = 0, out = 0; };
inline SlapSwing slap_swing(Vec3 velocity, Vec3 headForward, float speed, float acrossRatio) {
    SlapSwing r;
    const Vec3 f = normalize(Vec3{headForward.x, 0, headForward.z});
    if (!finite(f) || !finite(velocity)) return r;
    const float along = dot(velocity, f);
    r.out = std::fabs(along);
    r.across = length(velocity - f * along);
    r.swing = r.across >= speed && r.across >= acrossRatio * r.out;
    return r;
}
// a thrust (2026-11-26, the owner: "in and out motion (reference sword thrusting) with god hands should push the boat
// forward, similar to how slapping hits it side to side"): the hand pushed forward from the head (flat), as the sword's
// stab (vr_swing.h kStabForward), but faster: the sword's stab starts at about 0.7 m/s, where a calm reach out to point
// at the boat would push it (the 2026-11-25 fling). Thrust: the speed forward (`velocity` in the tracking space, m/s;
// `headForward` where the head faces) at least `speed`, and that at least `forwardShare` of the whole speed. Only
// forward (away from the body), never back. `forward`, `total` given back (the log)
struct ThrustPush { bool thrust = false; float forward = 0, total = 0; };
inline ThrustPush thrust_push(Vec3 velocity, Vec3 headForward, float speed, float forwardShare) {
    ThrustPush r;
    const Vec3 f = normalize(Vec3{headForward.x, 0, headForward.z});
    if (!finite(f) || !finite(velocity)) return r;
    r.forward = dot(velocity, f);
    r.total = length(velocity);
    r.thrust = r.forward >= speed && r.forward >= forwardShare * r.total;
    return r;
}
// whether an open hand's swing may slap (push) the boat: a swing (slap_swing; pointing or a ray on the boat no longer
// refuse it), never the hand holding the GamePad or one in the GamePad's grab zones (going to the holster)
inline bool slap_allowed(bool swing, bool holdsGamePad, bool inGamePadZone) { return swing && !holdsGamePad && !inGamePadZone; }
// a hand's grip for taking (the headset, 2026-11-25: "holding grip when link or the boat is selected doesn't pull them
// into your hand"; only the grip's press on a locked target took it): pressed, it takes the target its ray is locked on,
// then or later while still held. A grip held from before (the both-grips toggle that turned the hands on, or the
// tablet's) or one that took something already takes nothing until it is let go and pressed again
struct HeldGrip {
    bool armed = false;
    void step(bool closed, bool pressed) {
        if (!closed) armed = false;
        else if (pressed) armed = true;
    }
    bool takes() const { return armed; }
    void use() { armed = false; }
};
// a world velocity for something at `targetDistance` from the eye, from the hand's (world-scaled) velocity at
// `handDistance`: as seen, it moves as the hand does, so far things move more
inline Vec3 seen_velocity(Vec3 handVelocity, float handDistance, float targetDistance, float maxSpeed) {
    const float k = handDistance > 1e-3f ? targetDistance / handDistance : 1.0f;
    Vec3 v = handVelocity * k;
    const float len = length(v);
    if (len > maxSpeed) v = v * (maxSpeed / len);
    return v;
}

// the boat held in a hand: where it goes as the hand moves (world, game units)
struct WorldGrab {
    bool held = false;
    int hand = -1;
    float distance0 = 0;   // the target's distance from the eye when taken
    float handDistance0 = 0;  // the hand's (world-scaled) distance from the eye when taken
    Vec3 offset;           // the target's centre from the point on the eye-hand line at its distance, when taken
    float yaw0 = 0, handYaw0 = 0;  // the target's and the hand's yaw when taken
    float baseY = 0;       // its height when taken (the water): it can be lifted at most kLift above it
    bool floor = true;     // kept between baseY and baseY + kLift (the boat on the water); off: anywhere (Link)
    static constexpr float kPushPull = 2.5f;   // the distance's power of the hand's: pushing the hand away by a tenth
                                               // takes the target about a quarter further
    static constexpr float kMinDistance = 150.0f, kMaxDistance = 6000.0f;
    static constexpr float kLift = 300.0f;     // (units) how high it can be lifted off the water

    void take(int h, Vec3 eye, Vec3 hand, Vec3 centre, float yaw, float handYaw) {
        held = true;
        this->hand = h;
        distance0 = std::max(length(centre - eye), 1.0f);
        handDistance0 = std::max(length(hand - eye), 1e-3f);
        offset = centre - (eye + normalize(hand - eye) * distance0);
        yaw0 = yaw, handYaw0 = handYaw;
        baseY = centre.y;
        floor = true;
    }
    // where it is now, and its yaw, from the eye and the hand now
    void place(Vec3 eye, Vec3 hand, float handYaw, Vec3& centre, float& yaw) const {
        const float hd = std::max(length(hand - eye), 1e-3f);
        const float d = std::clamp(distance0 * std::pow(hd / handDistance0, kPushPull), kMinDistance, kMaxDistance);
        centre = eye + normalize(hand - eye) * d + offset;
        if (floor) centre.y = std::clamp(centre.y, baseY, baseY + kLift);
        yaw = wrap_radians(yaw0 + wrap_radians(handYaw - handYaw0));
    }
};

// The palm's ray (the owner's ask, 2026-11-22: "have a ray come out of the palm hands pointing to where they are going
// to pick up the object, so the player can see if they are about to select the boat or link"): from the palm along its
// facing (the grip pose's +X for the left hand, -X for the right: the inward palms, model_to_grip). What it points at is
// what the grip takes (before: the eye through the hand, which no one could see)
inline Vec3 palm_dir(const Quat& grip, int side) { return rotate(grip, Vec3{side < 0 ? 1.0f : -1.0f, 0, 0}); }
// whether a ray from `from` along the unit `dir` passes over `target` (a sphere of `radius`, its outline widened by
// `margin` radians), and how far along the ray it is (`angle`: from the ray to the target's centre)
inline bool ray_over(Vec3 from, Vec3 dir, Vec3 target, float radius, float margin, float& along, float& angle) {
    const Vec3 d = target - from;
    const float dist = length(d);
    along = dot(d, dir);
    if (!(along > 0.0f) || !(dist > 1e-3f)) return false;
    angle = std::acos(std::clamp(along / dist, -1.0f, 1.0f));
    return angle <= std::atan2(radius, dist) + margin;
}

// the finger's ray (the owner, 2026-11-22: "they should cast from your finger and only cast out when you rotate your hand
// forward and point towards Link or an object"): along the pointing finger, the controller's forward (the index finger
// runs along the grip's -Z), from the God Hand's index fingertip (index_tip); tilted down from that line by `pitchDeg`
// (GodHandsConfig::rayPitch: towards the controller's own pointer, which players aim with)
inline Vec3 finger_dir(const Quat& grip, float pitchDeg = 0.0f) {
    const float a = pitchDeg * kPi / 180.0f;
    return rotate(grip, Vec3{0, -std::sin(a), -std::cos(a)});
}
// pointing: the hand turned forward, within kPointCone of where the head faces (flat) and not down past kPointDown
constexpr float kPointCone = 0.25f;   // (cos: about 75 degrees either side)
// (the ray's y: about 65 degrees down at most; 49 until 2026-11-26: from the Free Roam Camera the boat is often well
// below, and a point at it steeper than that cast no ray)
constexpr float kPointDown = -0.9f;
inline bool pointing(Vec3 fingerDir, Vec3 headForward) {
    const Vec3 f = normalize(Vec3{headForward.x, 0, headForward.z});
    const Vec3 d = normalize(fingerDir);
    return finite(f) && finite(d) && dot(Vec3{d.x, 0, d.z}, f) > kPointCone * std::sqrt(d.x * d.x + d.z * d.z) && d.y > kPointDown;
}
// (the owner, 2026-11-25: "the rays cast to easily even when your not trying to point at anything ... when you pull out
// the tablet it throws the boat into the ocean ... boat should only go flying if we intend to do it") pointing() alone
// held for a hand at rest: a controller at the side, on the lap or at the holster faces forward and within 49 degrees
// down, so its ray was on, crossed the boat in view, and made the hand "busy" (the tablet then refused its grip, which
// took the boat). A hand reaches the world only when held out in front of the body: its grip at least kOutAhead ahead of
// the head (flat, along where the head faces) and at most kOutBelow under the eyes (not down at the hip or the lap)
// (vr_handheld.h kBodyVolume, kLap: the body's grab zone reaches 0.15 ahead of the eyes at most (its front 0.08 and
// kBodySkin); the seated lap runs out to 0.60 ahead but from 0.42 under the eyes down)
constexpr float kOutAhead = 0.25f;  // (metres) ahead of the head: past the body's zone
constexpr float kOutBelow = 0.38f;  // (metres) under the eyes at most: above the lap's top
inline bool held_out(Vec3 grip, Vec3 head, Vec3 headForward) {
    const Vec3 f = normalize(Vec3{headForward.x, 0, headForward.z});
    const Vec3 d = grip - head;
    return finite(f) && finite(d) && dot(Vec3{d.x, 0, d.z}, f) >= kOutAhead && d.y >= -kOutBelow;
}
// a deliberate point: the hand held out and the finger roughly along the line from the eye through the hand (pointing at
// what is seen past it, within kAimCone), as well as pointing()'s turn forward
constexpr float kAimCone = 0.82f;  // (cos: about 35 degrees)
inline bool aiming(Vec3 fingerDir, Vec3 grip, Vec3 head, Vec3 headForward) {
    if (!pointing(fingerDir, headForward) || !held_out(grip, head, headForward)) return false;
    const Vec3 sight = normalize(grip - head), d = normalize(fingerDir);
    return finite(sight) && finite(d) && dot(sight, d) >= kAimCone;
}
// a target under the ray as seen (the owner: "when your arrow is directly pointing on link it still doesn't pick him if
// the arrow is anywhere on link it should select him"): the ray drawn over the world from the finger, so what it covers
// in view is what it is on. True when some point of the ray within `maxAlong` is, from the eye, within the target's
// outline (a sphere of `radius`), the target itself within the grab distance; `along` that point's distance along
// the ray (the nearest such point)
// (`seen`, when given: the ray's least angle from the target's centre as seen, and the target's outline's, in radians,
// also when it misses: target_fit judges them)
struct SeenMiss { float angle = 10.0f, outline = 0.0f; };
// `minAlong`: the ray judged only from this far along it (2026-11-25, measured: up close the hand itself is seen in
// front of the boat, so the ray's first centimetres "covered" it wherever the finger pointed; at 50 units out a ray
// aimed at open water was 0.3 radians or more outside the boat's outline and tolerance at 400 to 1500 units)
inline bool ray_seen_over(Vec3 eye, Vec3 from, Vec3 dir, float maxAlong, Vec3 target, float radius, float& along,
                          SeenMiss* seen = nullptr, float minAlong = 0.0f) {
    constexpr int kSteps = 64;
    const float targetDist = length(target - eye);
    if (!(targetDist > 1e-3f) || !(maxAlong > 0)) return false;
    if (length(target - from) - radius > maxAlong) return false;  // (past the grab distance, however it looks)
    const float outline = std::atan2(radius, targetDist);
    const Vec3 T = (target - eye) * (1.0f / targetDist);
    auto angle_at = [&](float t) {
        const Vec3 toP = from + dir * t - eye;
        const float pd = length(toP);
        if (!(pd > 1e-3f)) return 10.0f;
        return std::acos(std::clamp(dot(toP * (1.0f / pd), T), -1.0f, 1.0f));
    };
    // (the least angle along the ray: a dense look, then a narrowing search round the best: a far, small target isn't
    // stepped over)
    float bestT = 0, best = 10.0f;
    minAlong = std::clamp(minAlong, 0.0f, maxAlong);
    const float span = maxAlong - minAlong;
    for (int i = minAlong > 0 ? 0 : 1; i <= kSteps * 4; ++i) {  // (from its start when that is set; as before else)
        const float t = minAlong + span * float(i) / float(kSteps * 4);
        const float a = angle_at(t);
        if (a < best) best = a, bestT = t;
    }
    float lo = std::max(minAlong, bestT - span / float(kSteps * 4)), hi = std::min(maxAlong, bestT + span / float(kSteps * 4));
    for (int k = 0; k < 24; ++k) {
        const float m1 = lo + (hi - lo) / 3.0f, m2 = hi - (hi - lo) / 3.0f;
        if (angle_at(m1) < angle_at(m2)) hi = m2;
        else lo = m1;
    }
    const float t = 0.5f * (lo + hi);
    if (angle_at(t) < best) best = angle_at(t), bestT = t;
    if (seen) seen->angle = best, seen->outline = outline;
    if (best > outline) return false;
    along = bestT;
    return true;
}
// ---- targeting (the owner's spec, 2026-11-25: "God Hand rays are completely invisible during normal movement. They only
// appear when a valid character or object is actively being targeted, and players can easily switch between nearby
// targets without fighting the targeting lock"). Each hand has its own Targeter; the candidates (Link, the boat, the
// grabbable things near) are judged as seen, as the ray is drawn over the world (ray_seen_over: the ray's least angle
// from each one's centre, and its outline). Targeting never takes anything: the grip does, on the locked target
//
// a target the ray may be on, this frame, for one hand
struct TargetCandidate {
    uint32_t id = 0;       // 0: none. kTargetLink, kTargetBoat, or a thing's actor address
    SeenMiss seen;         // (ray_seen_over) the ray's least angle from its centre as seen, and its outline
    float distance = 0;    // from the eye (a tie between two equally good: the nearer)
    bool valid = true;     // can be taken now (not behind the world, still there)
};
constexpr uint32_t kTargetLink = 1, kTargetBoat = 2;
enum class TargetState { Idle, Acquiring, Locked, Switching, Lost, Interacting };
inline const char* target_state_name(TargetState s) {
    switch (s) {
    case TargetState::Idle: return "TARGET_IDLE";
    case TargetState::Acquiring: return "TARGET_ACQUIRING";
    case TargetState::Locked: return "TARGET_LOCKED";
    case TargetState::Switching: return "TARGET_SWITCHING";
    case TargetState::Lost: return "TARGET_LOST";
    case TargetState::Interacting: return "TARGET_INTERACTING";
    }
    return "?";
}
// how well the ray is on a candidate: tier 0 on it (within its outline), 1 a near miss (within the tolerance past it),
// 2 neither. `held`: the locked one, its outline and tolerance widened by keep
struct TargetFit {
    int tier = 2;
    float nearness = 1e9f;     // tier 0: angle / outline (0 its centre, 1 its edge); tier 1: how far into the tolerance (0..1)
    float outline = 0;
    float distance = 0;
    float past = 0;            // tier 1: radians past its outline (and keep's widening)
};
inline TargetFit target_fit(const TargetCandidate& c, const TargetingConfig& k, bool held) {
    TargetFit f;
    if (!c.id || !c.valid || !(c.seen.outline > 0) || !std::isfinite(c.seen.angle)) return f;
    const float w = held ? k.keep : 1.0f, out = c.seen.outline * w, tol = k.tolerance * w;
    f.outline = c.seen.outline;
    f.distance = c.distance;
    if (c.seen.angle <= out) f.tier = 0, f.nearness = c.seen.angle / out;
    else if (tol > 0 && c.seen.angle <= out + tol) f.tier = 1, f.nearness = (c.seen.angle - out) / tol, f.past = c.seen.angle - out;
    return f;
}
// whether a fits better than b (both judged the same way): the lower tier; on both, the smaller when it lies over the
// other (its outline kOver of the other's or less: Link on the boat), else the one nearer its centre; then the nearer
// a near miss on a small target over a bigger one the ray is on (Link on the deck): the small one, in the inner part of
// a fixed angle past its outline (kOverNearAngle). (The headset, 2026-11-25: "too hard to select link ... took too many
// pointing attempts": a ray just off his outline was on the boat under him, which won on its tier.) Out past that the
// bigger one (far off, the tolerance a fixed angle is wide beside a small Link: the hull beside him stays the boat's).
// (Half the tolerance until 2026-11-26; fixed at that half of the old 3 degrees when the tolerance went to 5, so the
// hull beside him stays the boat's)
// (2026-11-26, the owner: "make it easier to the player to select link, right now its hard to alternate between selecting
// link and the boat") the band past his outline also grows with his size as seen, kOverNearShare of it (never under
// kOverNearAngle): from the Free Roam Camera Link is a few degrees across, so 1.5 degrees past him was a thin ring to hit
// from the boat. The hull beside him (130 units from the boat's middle, his radius 52: 2.5 of his outlines from his
// centre, beyond this band's 1.6) stays the boat's, at any zoom
constexpr float kOverNearAngle = 0.025f;  // (radians, about 1.5 degrees)
constexpr float kOverNearShare = 0.6f;    // (of his outline as seen)
inline bool near_over(const TargetFit& a, const TargetFit& b) {
    return a.tier == 1 && b.tier == 0 && a.outline <= b.outline * TargetingConfig::kOver &&
           a.past <= std::max(kOverNearAngle, kOverNearShare * a.outline);
}
inline bool better_fit(const TargetFit& a, const TargetFit& b) {
    if (near_over(a, b)) return true;
    if (near_over(b, a)) return false;
    if (a.tier != b.tier) return a.tier < b.tier;
    if (a.tier == 2) return false;
    if (a.tier == 0) {
        if (a.outline <= b.outline * TargetingConfig::kOver) return true;
        if (b.outline <= a.outline * TargetingConfig::kOver) return false;
    }
    if (std::fabs(a.nearness - b.nearness) > 0.05f) return a.nearness < b.nearness;
    return a.distance < b.distance;
}
struct Targeter {
    TargetState state = TargetState::Idle;
    uint32_t id = 0;         // the target locked (or being lost: its ray fading)
    uint32_t pending = 0;    // the one being acquired or switched to
    float pendingFor = 0;    // (s) how long
    float fade = 0;          // the ray 0..1 (shown above 0)
    float since = 0;         // (s) in this state (debugging: the latency of an acquisition or a switch)
    // the best candidate for this hand (no change), its index or -1; `exclude`, `exclude2` targets it may not take (0: none)
    int choose(const TargetCandidate* c, int n, uint32_t exclude, uint32_t exclude2 = 0) const {
        int best = -1;
        TargetFit bf;
        for (int i = 0; i < n; ++i) {
            if (!c[i].id || c[i].id == exclude || c[i].id == exclude2) continue;
            const TargetFit f = target_fit(c[i], cfg, c[i].id == id && locked());
            if (f.tier < 2 && (best < 0 || better_fit(f, bf))) best = i, bf = f;
        }
        return best;
    }
    bool locked() const { return state == TargetState::Locked || state == TargetState::Switching; }
    bool ray_shown() const { return id != 0 && fade > 0 && state != TargetState::Interacting; }
    // one frame: the candidates, `best` from choose (after the hands' exclusions), dt seconds; `interacting`: the hand holds
    // something (its interaction owns the target, `heldId`). Returns true when the target changed (locked, switched, lost)
    bool step(const TargetCandidate* c, int n, int best, float dt, bool interacting, uint32_t heldId = 0) {
        const uint32_t was = id;
        const TargetState stateWas = state;
        dt = std::isfinite(dt) ? std::clamp(dt, 0.0f, 0.25f) : 0.0f;
        auto lock = [&](uint32_t t) { id = t, state = TargetState::Locked, pending = 0, pendingFor = 0; };
        auto lose = [&] { state = id ? TargetState::Lost : TargetState::Idle, pending = 0, pendingFor = 0; };
        if (interacting) {
            id = heldId, state = TargetState::Interacting, pending = 0, pendingFor = 0, fade = 0;
        } else {
            if (state == TargetState::Interacting) state = TargetState::Idle, id = 0;  // (let go: idle until it is pointed at)
            int cur = -1;
            for (int i = 0; i < n; ++i)
                if (id && c[i].id == id) cur = i;
            const uint32_t bestId = best >= 0 && best < n ? c[best].id : 0;
            switch (state) {
            case TargetState::Idle:
            case TargetState::Lost:
            case TargetState::Acquiring:
                if (!bestId) {
                    if (state == TargetState::Acquiring) state = TargetState::Idle, pending = 0;
                    break;
                }
                if (state == TargetState::Acquiring && bestId == pending) pendingFor += dt;
                else pending = bestId, pendingFor = 0;
                if (pendingFor >= cfg.acquireTime) lock(bestId);
                else state = TargetState::Acquiring;
                break;
            case TargetState::Locked:
            case TargetState::Switching: {
                const TargetFit held = cur >= 0 ? target_fit(c[cur], cfg, true) : TargetFit{};
                if (held.tier == 2) {  // gone, behind the world, or the ray well off it
                    if (bestId) lock(bestId);
                    else lose();
                    break;
                }
                if (!bestId || bestId == id) {
                    state = TargetState::Locked, pending = 0, pendingFor = 0;
                    break;
                }
                const TargetFit other = target_fit(c[best], cfg, false), plain = target_fit(c[cur], cfg, false);
                // at once: the ray on the other and only near (or off) this one, or on a smaller one over this one
                // (or a near miss on a small one over this one: near_over, Link on the boat)
                const bool clear = (other.tier == 0 && (plain.tier > 0 || other.outline <= plain.outline * TargetingConfig::kOver)) ||
                                   near_over(other, plain);
                // after switchTime: a near miss on the other clearly nearer than this one's (both near misses), or on both
                // of like size and nearer the other's centre
                const bool nearer = other.tier == plain.tier && better_fit(other, plain) &&
                                    other.nearness + cfg.switchMargin <= plain.nearness;
                if (clear) lock(bestId);
                else if (nearer) {
                    if (state == TargetState::Switching && pending == bestId) pendingFor += dt;
                    else state = TargetState::Switching, pending = bestId, pendingFor = 0;
                    if (pendingFor >= cfg.switchTime) lock(bestId);
                } else state = TargetState::Locked, pending = 0, pendingFor = 0;
                break;
            }
            case TargetState::Interacting: break;
            }
        }
        // the ray's fade: in while locked, out while lost (then idle), none otherwise
        if (locked()) {
            if (id != was) fade = 0;  // (a new target: grows in from its own start)
            fade = cfg.fadeIn > 0 ? std::min(1.0f, fade + dt / cfg.fadeIn) : 1.0f;
        } else if (state == TargetState::Lost) {
            fade = cfg.fadeOut > 0 ? std::max(0.0f, fade - dt / cfg.fadeOut) : 0.0f;
            if (fade <= 0) state = TargetState::Idle, id = 0;
        } else if (state != TargetState::Interacting) {
            fade = 0;
            if (state == TargetState::Idle) id = 0;
        }
        since = state == stateWas ? since + dt : 0.0f;
        return id != was || (state == TargetState::Lost) != (stateWas == TargetState::Lost);
    }
    TargetingConfig cfg;
};
// the two hands' choices: each its best; both on the same target, the hand already locked on it keeps it (else the
// better fit), and the other takes its next best. `exclude[h]`: a target that hand may not take (one the other holds)
inline void choose_both(const Targeter t[2], const TargetCandidate* const c[2], const int n[2], const uint32_t exclude[2],
                        int best[2]) {
    for (int h = 0; h < 2; ++h) best[h] = t[h].choose(c[h], n[h], exclude[h]);
    if (best[0] < 0 || best[1] < 0 || c[0][best[0]].id != c[1][best[1]].id) return;
    const uint32_t both = c[0][best[0]].id;
    int keeper;
    if (t[0].id == both && t[0].locked() && !(t[1].id == both && t[1].locked())) keeper = 0;
    else if (t[1].id == both && t[1].locked() && !(t[0].id == both && t[0].locked())) keeper = 1;
    else keeper = better_fit(target_fit(c[1][best[1]], t[1].cfg, false), target_fit(c[0][best[0]], t[0].cfg, false)) ? 1 : 0;
    const int other = 1 - keeper;
    best[other] = t[other].choose(c[other], n[other], both, exclude[other]);
}
// a ray against a character's body collider (the game's dCcD_Cyl: a vertical cylinder of `radius` from `base` up by
// `height`), its outline widened by `margin` units: true when the ray passes through it within `maxAlong`, `along` its
// entry. The character's actual hitbox, not his drawn model (the owner's brief, 2026-11-22)
inline bool ray_cylinder(Vec3 from, Vec3 dir, Vec3 base, float radius, float height, float margin, float maxAlong, float& along) {
    const float r = radius + margin;
    const float ylo = base.y - margin, yhi = base.y + height + margin;
    float t0 = 0.0f, t1 = maxAlong;
    // across: the circle in x/z
    const float dx = dir.x, dz = dir.z, ox = from.x - base.x, oz = from.z - base.z;
    const float a = dx * dx + dz * dz;
    if (a < 1e-9f) {
        if (ox * ox + oz * oz > r * r) return false;
    } else {
        const float b = 2.0f * (ox * dx + oz * dz), c = ox * ox + oz * oz - r * r;
        const float disc = b * b - 4.0f * a * c;
        if (disc < 0.0f) return false;
        const float sq = std::sqrt(disc);
        t0 = std::max(t0, (-b - sq) / (2.0f * a));
        t1 = std::min(t1, (-b + sq) / (2.0f * a));
    }
    // up: the slab between its foot and its top
    if (std::fabs(dir.y) < 1e-9f) {
        if (from.y < ylo || from.y > yhi) return false;
    } else {
        float ta = (ylo - from.y) / dir.y, tb = (yhi - from.y) / dir.y;
        if (ta > tb) std::swap(ta, tb);
        t0 = std::max(t0, ta);
        t1 = std::min(t1, tb);
    }
    if (t0 > t1) return false;
    along = t0;
    return true;
}
// a body collider read from the game is believed only within these (else the fallback round his middle)
inline bool sane_cylinder(Vec3 base, float radius, float height) {
    return finite(base) && radius > 5.0f && radius < 200.0f && height > 20.0f && height < 400.0f;
}
// a hold's tilt from the hand (radians), each way at most kMaxTilt (he never turns upside down)
constexpr float kMaxTilt = 0.6f;
inline float clamp_tilt(float a) { return std::clamp(std::isfinite(a) ? a : 0.0f, -kMaxTilt, kMaxTilt); }

// Link drawn into the palm while the grip is held (the owner's ask, 2026-11-22: "lets have the hand draw link into their
// palms when you hold down grip"; held "as seen" before, he stayed at his distance and seemed not to be picked up):
// from where he was taken to the palm over kDrawIn seconds, eased, then kept at the palm. World points
struct DrawIn {
    static constexpr float kDrawIn = 0.3f;  // s: the shortest pull
    Vec3 from;
    float t = 0, duration = kDrawIn;
    float arc = 0;  // (game units) how high the path rises over the straight line at its middle: up out of the water at
                    // once, with no instant lift (a parabola: steepest at the start, flat at both ends' sides)
    void start(Vec3 p, float seconds = kDrawIn, float arcHeight = 0) {
        from = p, t = 0, duration = std::max(seconds, 0.05f), arc = std::max(arcHeight, 0.0f);
    }
    // one frame of dt seconds towards `palm` (where the palm is now: he follows a hand that moves meanwhile)
    Vec3 step(Vec3 palm, float dt) {
        t = std::min(t + std::max(dt, 0.0f), duration);
        const float u = t / duration, e = u * u * (3.0f - 2.0f * u);  // smoothstep: eased out and in, no jolt
        return from + (palm - from) * e + Vec3{0, arc * 4.0f * u * (1.0f - u), 0};
    }
    bool arrived() const { return t >= duration; }
};
// the telekinetic pull's time for a distance (game units): a steady speed, at least kDrawIn, at most kPullMax (a far
// capture travels visibly through the world, a near one doesn't crawl)
constexpr float kPullSpeed = 1800.0f, kPullMax = 1.0f;  // units/s, s
inline float pull_duration(float distance) {
    return std::clamp(std::isfinite(distance) ? distance / kPullSpeed : 0.0f, DrawIn::kDrawIn, kPullMax);
}

// ---- a character captured, held and released (the owner's spec, 2026-11-22: "God Mode must NEVER deactivate
// immediately when the player releases a character ... until the character has completed its release sequence and
// physically landed on a valid surface"). The God Hands' state with a character, from capture to its landing: the
// capture and the release come from the hands (each frame), the landing from the character's own state once a step
// (Link's logic: what he stands in, his vertical speed, how much he still moves against the boat). God Mode (the Free
// Roam Camera with the God Hands on) may end only while idle or targeting, or once the landing is confirmed
enum class GodState { Idle, Targeting, Captured, Pulling, Holding, Releasing, Falling, Landing, Landed, Exiting };
inline const char* god_state_name(GodState s) {
    switch (s) {
    case GodState::Idle: return "GOD_IDLE";
    case GodState::Targeting: return "GOD_TARGETING";
    case GodState::Captured: return "GOD_CAPTURED";
    case GodState::Pulling: return "GOD_PULLING";
    case GodState::Holding: return "GOD_HOLDING";
    case GodState::Releasing: return "GOD_RELEASING";
    case GodState::Falling: return "GOD_FALLING";
    case GodState::Landing: return "GOD_LANDING";
    case GodState::Landed: return "GOD_LANDED";
    case GodState::Exiting: return "GOD_EXITING";
    }
    return "?";
}
// what the character stands in this step (a valid landing surface), and how still he is
struct LandingFacts {
    bool onBoat = false;    // riding the boat again (its deck: the game's own seat)
    bool onGround = false;  // standing or walking on ground, a platform or terrain (his own actions say so)
    bool inWater = false;   // swimming (water is a landing: its own entry, no ground waited for)
    float vy = 0;           // his vertical speed (units a step)
    float moved = 0;        // how far he moved this step, against the boat when on it (units)
    bool belowWorld = false;  // far under the sea: out of the playable world
};
struct CaptureLifecycle {
    static constexpr int kSettleSteps = 8;        // steps of steady contact on ground or the boat (about 0.27 s)
    static constexpr int kSettleWater = 4;        // in water (its waves move him: his stillness isn't asked)
    static constexpr float kStillVy = 2.0f;       // units a step
    static constexpr float kStillMove = 6.0f;     // units a step
    static constexpr float kFallTimeout = 12.0f;  // s airborne before he's put back over the boat (recovery)
    static constexpr float kLandTimeout = 6.0f;   // s touching without settling: settled while still in contact
    GodState state = GodState::Idle;
    int contact = 0;
    float air = 0, touching = 0;
    bool recover = false;  // (set once: the caller puts him back over the boat)
    // the hands' events (each refused where it doesn't belong: no second capture while one runs, no double release)
    void target(bool on) {
        if (state == GodState::Idle && on) state = GodState::Targeting;
        else if (state == GodState::Targeting && !on) state = GodState::Idle;
    }
    bool capture() {
        if (busy()) return false;
        state = GodState::Captured;
        return true;
    }
    void pulling() { if (state == GodState::Captured) state = GodState::Pulling; }
    void arrived() { if (state == GodState::Pulling || state == GodState::Captured) state = GodState::Holding; }
    bool release() {
        if (state != GodState::Captured && state != GodState::Pulling && state != GodState::Holding) return false;
        state = GodState::Releasing;
        contact = 0, air = 0, touching = 0, recover = false;
        return true;
    }
    // once a step after the release: falling, landing (contact), landed (contact steady), then exiting and idle
    GodState step(const LandingFacts& f, float dt) {
        const bool contactNow = f.onBoat || f.onGround || f.inWater;
        switch (state) {
        case GodState::Releasing:
            state = GodState::Falling;
            break;
        case GodState::Falling:
            air += std::max(dt, 0.0f);
            if (contactNow) {
                state = GodState::Landing;
                contact = 1, touching = 0;
            } else if ((air > kFallTimeout || f.belowWorld) && !recover) {
                recover = true;  // (the caller: over the boat again, still falling: it lands as any fall)
                air = 0;
            }
            break;
        case GodState::Landing: {
            touching += std::max(dt, 0.0f);
            if (!contactNow) {  // (a bounce, a slide off an edge: still in the air)
                state = GodState::Falling;
                contact = 0;
                break;
            }
            const bool still = f.inWater || (std::fabs(f.vy) < kStillVy && f.moved < kStillMove);
            contact = still ? contact + 1 : 0;
            if (contact >= (f.inWater ? kSettleWater : kSettleSteps) || touching > kLandTimeout) state = GodState::Landed;
            break;
        }
        case GodState::Landed: state = GodState::Exiting; break;
        case GodState::Exiting: state = GodState::Idle; break;
        default: break;
        }
        return state;
    }
    // a character in the God Hands' care: captured, pulled, held or not yet landed
    bool busy() const { return state >= GodState::Captured && state <= GodState::Landed; }
    bool airborne() const { return state == GodState::Releasing || state == GodState::Falling || state == GodState::Landing; }
    // God Mode may end (the toggle, the view's change): only with no character in its care, or once one has landed
    bool may_exit() const { return !busy() || state == GodState::Landed; }
};

// what's left of a push or a throw: a horizontal velocity (game units per second) that fades, and a height above the
// water that settles back down; applied to the boat's position on top of its own sailing
struct Drift {
    Vec3 velocity;       // (y unused)
    float lift = 0;      // above the water
    static constexpr float kFade = 0.9f;       // s: the velocity's time constant
    static constexpr float kSettle = 0.6f;     // s: the lift's
    void kick(Vec3 v) { velocity = velocity + Vec3{v.x, 0, v.z}; }
    bool active() const { return length(velocity) > 5.0f || lift > 1.0f; }
    // one step of dt seconds: the move it makes now
    Vec3 step(float dt) {
        if (!(dt > 0)) return {};
        const Vec3 move = velocity * dt;
        velocity = velocity * std::exp(-dt / kFade);
        lift *= std::exp(-dt / kSettle);
        if (!active()) velocity = {}, lift = 0;
        return move;
    }
};

// ---- objects at sea (stage 5): a whitelist of the game's carryable things, by the actor's process name (HD numbers,
// as mods/play_context.h's), each with its size as a target; nothing else is taken
struct Grabbable { int16_t proc; float radius; const char* name; };
inline constexpr Grabbable kGrabbables[] = {
    {0x126, 25.0f, "bomb"}, {0x1C5, 35.0f, "pot"}, {0x1C6, 30.0f, "rock"}, {0x1C7, 30.0f, "rock"}, {0x1C8, 45.0f, "barrel"},
};
inline const Grabbable* grabbable(int16_t proc) {
    for (const auto& g : kGrabbables)
        if (g.proc == proc) return &g;
    return nullptr;
}
// a thrown object's flight (the safe release: its own logic doesn't move a thing at rest): from the release speed under
// gravity, until it is back at the height it was picked up from (`floorY`), then left to its own logic. World units
struct Flight {
    bool active = false;
    Vec3 pos, velocity;
    float floorY = 0;
    static constexpr float kGravity = 700.0f;  // units/s^2 (the game's world: about 100 units a metre, its fall softer)
    void start(Vec3 p, Vec3 v, float floor) { active = true, pos = p, velocity = v, floorY = floor; }
    // one step of dt seconds: its new place; done (active false) once it is down
    Vec3 step(float dt) {
        if (!active || !(dt > 0)) return pos;
        velocity.y -= kGravity * dt;
        pos = pos + velocity * dt;
        if (pos.y <= floorY && velocity.y <= 0) {
            pos.y = floorY;
            active = false;
        }
        return pos;
    }
};

// ---- on and off (the owner's ask, 2026-11-22: "in free roam mode left and right grip should toggle it on and off ...
// when you first enter free roam mode there should be no hands"): both grips pressed together (the second within
// kTogether of the first) turn the God Hands, and Link with them, on or off. One grip alone stays a God Hand's grab (and
// the left grip's boat D-pad). Off each time the Free Roam Camera is entered. Both grips let go before the next toggle
struct Toggle {
    static constexpr float kTogether = 0.25f;  // s between the two presses
    bool on = false;
    // each pad read: the grips (index 0 left, 1 right), dt seconds since the last, whether a toggle may happen now (the
    // Free Roam Camera in play, no menu); true when it toggled now. Not allowed, presses are still followed, and the
    // grips must be let go once it is allowed again (both held as a menu closes don't toggle)
    bool update(const bool grip[2], float dt, bool allowed = true) {
        for (int h = 0; h < 2; ++h) {
            if (grip[h] && !was_[h]) since_[h] = 0;  // pressed now
            else if (grip[h]) since_[h] += dt;
            was_[h] = grip[h];
        }
        if (!allowed) {
            armed_ = false;
            if (!grip[0] && !grip[1]) armed_ = true;
            return false;
        }
        if (!grip[0] && !grip[1]) armed_ = true;
        if (!armed_ || !grip[0] || !grip[1]) return false;
        // both held: the newer press (since 0 this read) within kTogether of the older
        if (std::min(since_[0], since_[1]) > 0.0f || std::max(since_[0], since_[1]) > kTogether) return false;
        armed_ = false;
        on = !on;
        return true;
    }
    // the Free Roam Camera entered or left: off, and the grips must be let go first (a grip held as it was entered)
    void reset() {
        on = false;
        armed_ = !was_[0] && !was_[1];
    }

private:
    bool was_[2] = {};
    float since_[2] = {1e9f, 1e9f};
    bool armed_ = true;
};

// ---- between the threads
struct View {
    bool visible = false;      // the Free Roam Camera in play, God Hands on
    float opacity = 0.45f;
    float scale = kMetresPerUnit * 1.3f;  // model units to metres
    bool shown[2] = {};        // each hand tracked
    Pose pose[2];              // each hand's model pose (tracking space)
    bool fist[2] = {};         // its grip held: the fist's shape
    float handScale[2] = {1, 1};  // each hand's size against `scale` (extended reach: a giant hand far out)
};
void set_view(const View& v);
bool view(View& out);  // render thread: false when nothing is drawn

// the hand shapes read from the player's game files (vr_god_hands.cpp): [0] left open, [1] left fist, [2] right open,
// [3] right fist. Read once, on a worker thread, the first time they're asked for; false until they are (or if the
// game files couldn't be read: then never, the log says why)
bool meshes(const Mesh*& out);

}  // namespace vr::god_hands
