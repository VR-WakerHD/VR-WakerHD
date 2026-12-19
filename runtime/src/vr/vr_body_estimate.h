// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// Body IK phase 2 (docs/VR_BODY_IK.md, "Pose estimation"): Link's body estimated from the headset and the two hands,
// before any skeleton is built: his head joint, neck and shoulders, the chest's and the pelvis's facing, crouch and lean,
// the clavicles, and each elbow's angle about its shoulder-to-wrist line (the natural one, the animation's and the
// posed one). Computed every logic step and logged; nothing is written to his skeleton from here yet.
//
// The methods: VRArmIK (Parger et al. 2018, MIT) for the neck, chest facing from the head and the hands, and the
// clavicles (with its upward clavicle sign fixed, its issue #9); Meta's VRIK (the dead-zone root yaw) for the pelvis.
// Every length is Link's (vr_link_rig.h), not an adult's.
#pragma once
#include <algorithm>
#include <cmath>
#include "vr_arm.h"
#include "vr_link_rig.h"
#include "vr_locomotion.h"
#include "vr_math.h"

namespace vr::body {

// his eyes against his head joint, in the head's frame (x right, y up, z forward; units): the rest pose's eyes are about
// 12.5 above and 16 to 19 in front of the head joint, which sits at the back of his head
constexpr Vec3 kEyeFromHead{0.0f, 12.5f, 17.5f};
constexpr float kHeadAboveNeck = 4.008f;           // neck_jnt to head_jnt
constexpr float kShoulderBelowNeck = 79.0f - 76.39f;  // the neck joint above the clavicles' pivot (rest pose)
constexpr float kClavicle = 14.838f;               // the clavicle's pivot (on his centre line) to the shoulder ball
// the chest's facing: the hands' share against the head's, and how far it may turn from the head
constexpr float kHandYawWeight = 0.5f;
constexpr float kChestMaxTwist = 45.0f * kPi / 180.0f;
constexpr float kChestSmoothSeconds = 0.1f;
// the pelvis's facing: a dead zone on the chest's (enter / exit), then a turn to it (as BodyFollow, vr_ik.h)
constexpr float kPelvisEnter = 30.0f * kPi / 180.0f, kPelvisExit = 5.0f * kPi / 180.0f;
constexpr float kPelvisResponse = 6.0f, kPelvisMinRate = 1.0f;  // 1/s, rad/s
// the clavicles (VRArmIK): from half an arm forward or up, 30 degrees per arm length, at most 33
constexpr float kStandingSink = 1.0f;  // units a second
constexpr float kClavicleStart = 0.5f, kClaviclePerArm = 30.0f * kPi / 180.0f, kClavicleMax = 33.0f * kPi / 180.0f;

inline float yaw_of_dir(Vec3 d) { return std::atan2(d.x, d.z); }  // game heading (heading_dir: sin, 0, cos)
inline float wrap(float a) { return std::remainder(a, 2.0f * kPi); }

// the elbow's angle about the shoulder-to-wrist line: 0 straight down, positive towards `outward` (radians). False for
// an arm too straight or too vertical to have one
inline bool elbow_angle(Vec3 S, Vec3 E, Vec3 W, Vec3 outward, float& angle) {
    const Vec3 a = W - S;
    if (!(length(a) > 1e-3f)) return false;
    const Vec3 ax = normalize(a);
    Vec3 down = Vec3{0, -1, 0} - ax * (-ax.y);
    if (length(down) < 0.15f) return false;  // (the arm straight up or down: no "down" across it)
    down = normalize(down);
    Vec3 side = cross(ax, down);
    if (dot(side, outward) < 0) side = side * -1.0f;
    Vec3 e = (E - S) - ax * dot(E - S, ax);
    if (length(e) < 0.5f) return false;  // (the arm all but straight)
    e = normalize(e);
    angle = std::atan2(dot(e, side), dot(e, down));
    return std::isfinite(angle);
}

struct Inputs {
    bool valid = false;
    Vec3 eye;              // his eye point this step (the view's, game units)
    Quat head;             // the headset's orientation in the game
    bool hand[2] = {};     // left, right: the arm's wrist target known
    Vec3 wrist[2];         // the wrist targets (game units)
    Vec3 linkPos;          // his feet
    float linkHeading = 0; // his heading (heading_dir)
    float armLength = rig::kShoulderToWrist;
    float mapHeading = 0;  // the view's turn into the game (WorldMapping::heading): a stick turn or recentre turns the
                           // chest's and pelvis's facings with it, as it turns the player's whole world
    bool holdPelvis = false;
    // how far your head is below where it was at the recentre (units, 0 or more; < 0: unknown, the eyes' highest lately
    // are taken as the standing height instead). The view's own standing height changes with the mode (True size puts it
    // at yours): measured against the highest the eyes had been, leaving True size read as a crouch of 60 units that
    // faded for a minute (a capture, 2026-12-16)
    float headDrop = -1.0f;  // the pelvis kept on his facing (linkHeading): while the game, not the head, turns him
    bool animOk[2] = {}, posedOk[2] = {};
    Vec3 anim[2][3], posed[2][3];  // shoulder, elbow, wrist: as animated, as posed (for the elbow's angles)
    float dt = 1.0f / 30.0f;
};

struct Estimate {
    bool valid = false;
    Vec3 headJoint, neck, shoulderCentre, shoulder[2];
    float headYaw = 0, chestYaw = 0, pelvisYaw = 0;  // game heading convention
    float crouch = 0;                                 // 0 standing .. 1 the eyes down by half the standing height
    float eyeDrop = 0;                                // the eyes below the standing height (units, 0 or more)
    float leanForward = 0, leanRight = 0;             // the neck over his feet, in his frame (units)
    float clavicleForward[2] = {}, clavicleUp[2] = {};  // radians
    float mapHeading = 0;                               // Inputs::mapHeading: what the facings above are measured in
    bool elbowNaturalOk[2] = {}, elbowAnimOk[2] = {}, elbowPosedOk[2] = {};
    float elbowNatural[2] = {}, elbowAnim[2] = {}, elbowPosed[2] = {};  // elbow_angle
};

class Estimator {
public:
    void reset() { seeded_ = false; }

    Estimate update(const Inputs& in) {
        Estimate e;
        if (!in.valid || !finite(in.eye) || !finite(in.linkPos)) return e;
        const float dt = std::clamp(in.dt, 1e-3f, 0.2f);
        const Vec3 fwd = rotate(in.head, Vec3{0, 0, -1}), up = rotate(in.head, Vec3{0, 1, 0}),
                   right = rotate(in.head, Vec3{1, 0, 0});
        // the head joint and neck from the eyes (Link's head, not an adult's)
        e.headJoint = in.eye - (right * kEyeFromHead.x + up * kEyeFromHead.y + fwd * kEyeFromHead.z);
        e.neck = e.headJoint - Vec3{0, kHeadAboveNeck, 0};
        e.shoulderCentre = e.neck - Vec3{0, kShoulderBelowNeck, 0};
        // the head's yaw: its forward across the ground, its up where it looks straight down or up
        Vec3 look = Vec3{fwd.x, 0, fwd.z} + Vec3{up.x, 0, up.z} * (-fwd.y);
        if (!(length(look) > 1e-3f)) look = heading_dir(in.linkHeading);
        e.headYaw = yaw_of_dir(look);
        // the chest: the head's facing and the hands' (each by how far out it reaches: a hand by the chest has no say;
        // a hand behind the head none either: VRArmIK's sticky behind-the-head switch left out)
        Vec3 chestDir = normalize(look);
        for (int s = 0; s < 2; ++s) {
            if (!in.hand[s] || !finite(in.wrist[s])) continue;
            const Vec3 d{in.wrist[s].x - e.shoulderCentre.x, 0, in.wrist[s].z - e.shoulderCentre.z};
            const float len = length(d);
            if (len < 1e-3f || dot(d, normalize(look)) < -0.3f * len) continue;
            chestDir = chestDir + normalize(d) * (kHandYawWeight * std::clamp(len / in.armLength, 0.0f, 1.0f));
        }
        const float wantChest = e.headYaw + std::clamp(wrap(yaw_of_dir(chestDir) - e.headYaw), -kChestMaxTwist, kChestMaxTwist);
        if (!seeded_) {
            chestYaw_ = wantChest;
            pelvisYaw_ = in.linkHeading;
            standingEye_ = in.eye.y - in.linkPos.y;
            mapHeading_ = in.mapHeading;
            seeded_ = true;
        }
        {
            // (a turn of the view into the game since the last step turns the facings kept from it, at once)
            const float turn = wrap(in.mapHeading - mapHeading_);
            mapHeading_ = in.mapHeading;
            if (std::isfinite(turn)) chestYaw_ = wrap(chestYaw_ + turn), pelvisYaw_ = wrap(pelvisYaw_ + turn);
        }
        e.mapHeading = in.mapHeading;
        chestYaw_ = wrap(chestYaw_ + wrap(wantChest - chestYaw_) * (1.0f - std::exp(-dt / kChestSmoothSeconds)));
        e.chestYaw = chestYaw_;
        // the pelvis: still until the chest is kPelvisEnter away, then turned to it until within kPelvisExit
        if (in.holdPelvis) pelvisYaw_ = in.linkHeading, pelvisTurning_ = false;
        const float off = wrap(chestYaw_ - pelvisYaw_);
        if (!pelvisTurning_ && std::fabs(off) > kPelvisEnter) pelvisTurning_ = true;
        if (pelvisTurning_) {
            const float step = std::max(std::fabs(off) * (1.0f - std::exp(-kPelvisResponse * dt)), kPelvisMinRate * dt);
            pelvisYaw_ = wrap(pelvisYaw_ + std::copysign(std::min(step, std::fabs(off)), off));
            if (std::fabs(wrap(chestYaw_ - pelvisYaw_)) < kPelvisExit) pelvisTurning_ = false;
        }
        e.pelvisYaw = pelvisYaw_;
        // crouch: the eyes against the highest they have stood lately (it sinks kStandingSink units a second, so a new
        // height, sitting down for good, becomes the standing one)
        const float eyeHeight = in.eye.y - in.linkPos.y;
        standingEye_ = std::max(eyeHeight, standingEye_ - kStandingSink * dt);
        e.eyeDrop = in.headDrop >= 0 ? in.headDrop : std::max(0.0f, standingEye_ - eyeHeight);
        e.crouch = standingEye_ > 1.0f ? std::clamp(e.eyeDrop / (0.5f * standingEye_), 0.0f, 1.0f) : 0.0f;
        // lean: the neck over his feet, in his frame
        const Vec3 lf = heading_dir(in.linkHeading), lr = heading_right(in.linkHeading);
        const Vec3 rel{e.neck.x - in.linkPos.x, 0, e.neck.z - in.linkPos.z};
        e.leanForward = dot(rel, lf);
        e.leanRight = dot(rel, lr);
        // the clavicles and shoulders, in the chest's frame
        const Vec3 cf = heading_dir(chestYaw_), cr = heading_right(chestYaw_);
        for (int s = 0; s < 2; ++s) {
            const Vec3 outward = s ? cr : cr * -1.0f;  // (heading_right: his right)
            Vec3 dir = outward;
            if (in.hand[s] && finite(in.wrist[s])) {
                const Vec3 p = in.wrist[s] - (e.shoulderCentre + outward * kClavicle);
                const float fwdR = dot(p, cf) / in.armLength, upR = p.y / in.armLength;
                e.clavicleForward[s] = std::clamp((fwdR - kClavicleStart) * kClaviclePerArm, 0.0f, kClavicleMax);
                e.clavicleUp[s] = std::clamp((upR - kClavicleStart) * kClaviclePerArm, 0.0f, kClavicleMax);
                dir = outward * std::cos(e.clavicleForward[s]) + cf * std::sin(e.clavicleForward[s]);
                dir = dir * std::cos(e.clavicleUp[s]) + Vec3{0, 1, 0} * std::sin(e.clavicleUp[s]);
            }
            e.shoulder[s] = e.shoulderCentre + dir * kClavicle;
            // the elbow's angles: natural (natural_pole_body, the rule the arms use), animated, posed
            if (in.hand[s] && finite(in.wrist[s])) {
                const Vec3 S = in.posedOk[s] ? in.posed[s][0] : e.shoulder[s];
                const Vec3 pole = natural_pole_body(cf, s ? 1 : -1, in.wrist[s] - S, in.armLength);
                e.elbowNaturalOk[s] = elbow_angle(S, S + pole * 10.0f, in.wrist[s], outward, e.elbowNatural[s]);
            }
            if (in.animOk[s]) e.elbowAnimOk[s] = elbow_angle(in.anim[s][0], in.anim[s][1], in.anim[s][2], outward, e.elbowAnim[s]);
            if (in.posedOk[s])
                e.elbowPosedOk[s] = elbow_angle(in.posed[s][0], in.posed[s][1], in.posed[s][2], outward, e.elbowPosed[s]);
        }
        e.valid = true;
        return e;
    }

private:
    bool seeded_ = false;
    bool pelvisTurning_ = false;
    float chestYaw_ = 0, pelvisYaw_ = 0, standingEye_ = 0, mapHeading_ = 0;
};

// ---- Human proportions (True size with the body IK, docs/VR_BODY_IK.md "Human proportions")
// An average adult's heights and widths as shares of standing height H (research_notes/Link VR body IK research/
// human_sagittal_geometry.md): eyes 0.935 and the base of the neck (C7) 0.0735 below them, so 0.8615 (ANSUR II, US Army
// 2012, 4082 men and 1986 women, per person); the shoulder joints' centres 0.80 (the acromion is 0.115 below the eyes,
// 0.82, ANSUR II; the joint a little below it); the hip joint 0.53, the knee 0.285, the ankle 0.039 (Drillis and
// Contini; Winter); the shoulder joints 0.20 apart, the hip joints 0.10 apart; the foot, ankle to toes, about 0.10
constexpr float kHumanEye = 0.935f, kHumanNeck = 0.8615f, kHumanShoulderJoint = 0.80f, kHumanHip = 0.53f;
constexpr float kHumanKnee = 0.285f, kHumanAnkle = 0.039f;
constexpr float kHumanShoulders = 0.20f, kHumanHips = 0.10f, kHumanFoot = 0.10f;

// ---- Your stature, measured (True size: research_notes/VR avatar body size calibration/, reports/VR avatar body size
// calibration.md). Every shipped system checked sizes the body once and keeps it (Final IK's VRIK calibrator, Meta's body
// tracking, VRArmIK, HexaBody, Godot XR Tools); none from the head's height as it changes, which is how a seated player
// came out 230 cm tall (sized from the head at each recentre, 2026-12-16). Sitting, crouching and recentring are then
// poses against the kept size. Measured from the arms held straight out to the sides, which needs no floor (Meta's way
// for seated players; VRChat's arm-span measure): grip to grip is the span (1.033 H men, 1.020 women, ANSUR II) less the
// fingers past each grip's centre (the hand 0.110 H, the grip 0.32 of it past the wrist: 0.075 H a side), 0.88 H
constexpr float kGripSpanShare = 0.88f;
// shoulder joint to wrist, set with the shoulders' width so fingertip to fingertip is the span (adding the segment
// tables' upper arm and forearm to the acromion breadth comes out 17 to 19 cm wider than the measured span, ANSUR II):
// half the span 0.5135 less the shoulder 0.10, the wrist to the grip 0.035 and the grip to the fingertip 0.075
constexpr float kHumanShoulderToWrist = 0.305f;

// Detects the arms held out: both grips at about shoulder height (0.02 to 0.45 m below the eyes), level with each other
// (within 0.15 m), on either side of the head (it within 0.3 m of the line between them, a third of the way in from
// either end at least), at least 1.15 m apart, held still (each under 1.5 cm a step) for kHoldSteps. The stature is the
// widest grip spread over the hold over kGripSpanShare, kept only from 1.35 to 2.2 m. One measurement a hold: the hands
// must come in (under 1 m apart) before the next. Tracking space, metres, y up
struct ArmsOutMeasure {
    static constexpr int kHoldSteps = 15;  // 0.5 s at 30 steps a second
    int held = 0;
    bool armed = true;
    float widest = 0;
    Vec3 lastL{}, lastR{};
    bool haveLast = false;
    // the stature (m) when a hold completes, else 0
    float update(const Vec3& eye, const Vec3& l, const Vec3& r, bool valid) {
        const float sep = length(l - r);
        const bool still = haveLast && length(l - lastL) < 0.015f && length(r - lastR) < 0.015f;
        lastL = l;
        lastR = r;
        haveLast = valid;
        if (!valid) {
            held = 0;
            return 0;
        }
        if (sep < 1.0f) armed = true;
        bool pose = armed && sep >= 1.15f;
        if (pose) {
            const float below[2] = {eye.y - l.y, eye.y - r.y};
            pose = below[0] > 0.02f && below[0] < 0.45f && below[1] > 0.02f && below[1] < 0.45f && std::fabs(l.y - r.y) < 0.15f;
        }
        if (pose) {
            const Vec3 a{l.x, 0, l.z}, b{r.x, 0, r.z}, e{eye.x, 0, eye.z};
            const Vec3 ab = b - a;
            const float len2 = dot(ab, ab);
            const float t = len2 > 1e-6f ? dot(e - a, ab) / len2 : -1.0f;
            pose = t > 0.33f && t < 0.67f && length(e - (a + ab * t)) < 0.30f;
        }
        if (!pose || !still) {
            held = 0;
            widest = 0;
            return 0;
        }
        widest = std::max(widest, sep);
        if (++held < kHoldSteps) return 0;
        held = 0;
        armed = false;
        const float stature = widest / kGripSpanShare;
        widest = 0;
        return stature >= 1.35f && stature <= 2.2f ? stature : 0.0f;
    }
};

// each of Link's bones' resizing for a person of height `height` (units) and an arm (shoulder to wrist) of `arm`
struct HumanFactors {
    float torso = 1, shoulder = 1, width = 1, hipSide = 1, thigh = 1, shin = 1, foot = 1, arm = 1, legWidth = 1;
    float height = 0;      // the person's standing height (units): the shoulders are put at a person's height below the neck
    float shoulderShift = 0;  // the shoulders moved along the chest's forward so standing they are a person's ahead of the neck
};
// Link's standing spans as drawn (units): his hip joints above his ankles, his neck's base above his hip joints, his
// shoulder balls apart. His idle stands with bent knees and dropped shoulders, so the rest pose's spans (the defaults)
// left the rebuilt body 4 to 7 units short of a person's
struct StandingSpans {
    float legs = rig::kThigh + rig::kShin - 0.03f, torso = 79.0f - rig::kHipHeight, shoulders = rig::kShoulderWidth;
    float shoulderAhead = 0.0f;  // his shoulder joints' middle ahead of his neck joint, along his chest's forward
};
// a person's shoulder joints ahead of the base of the neck (C7's centre), along the chest's forward, as a share of the
// height: the acromion about 7 cm behind the eye corner, C7 about 9 (human_sagittal_geometry.md; the acromion's place is
// the Kendall ideal posture, not a population mean), 2 cm for a person 1.70 m tall
constexpr float kHumanShoulderAhead = 0.0118f;
inline HumanFactors human_factors(float height, float arm, const StandingSpans& stand = {}) {
    HumanFactors f;
    const float H = height;
    f.torso = (kHumanNeck - kHumanHip) * H / stand.torso;                       // hip joint to the neck's base
    f.height = H;
    // (his standing offset, resized with his torso, against a person's: the clavicles' own reach forward stays on top)
    f.shoulderShift = kHumanShoulderAhead * H - stand.shoulderAhead * f.torso;
    f.shoulder = kHumanShoulders * H / stand.shoulders;                         // the clavicle's pivot to the shoulder
    f.width = f.shoulder;                                                       // his body's thickness, a person's
    f.hipSide = 0.5f * kHumanHips * H / 9.0f;                                   // the pelvis out to the hip joint
    f.thigh = (kHumanHip - kHumanAnkle) * H / stand.legs;                       // (his standing legs to a person's)
    f.shin = f.thigh;
    f.foot = kHumanFoot * H / 5.701f;
    f.arm = arm / rig::kShoulderToWrist;
    f.legWidth = std::max(f.width, 0.6f * f.thigh);                            // (a person's legs are thicker than his)
    return f;
}
// a bone's resizing, in its parent's frame (the offset to joint c): along the parent's +X (the bone) and across it
inline Vec3 human_offset_factor(int c, const HumanFactors& f) {
    switch (c) {
    case 4: case 14: case 15: return {f.torso, f.torso, f.torso};                  // the spine, neck
    case 5: case 9: return {f.torso, f.torso, f.torso};                             // the clavicles' pivots (then lowered)
    case 13: return {f.torso, f.width, f.width};                                    // the back's attach point
    case 6: case 10: return {f.shoulder, f.shoulder, f.shoulder};                   // clavicle to shoulder
    case 7: case 8: case 11: case 12: return {f.arm, f.arm, f.arm};                 // upper arm, forearm
    case 31: case 36: return {f.torso, f.torso, f.hipSide};                         // the pelvis: down, out
    case 32: case 37: return {f.torso, f.torso, f.torso};                           // down to the hip joint
    case 33: case 38: return {f.thigh, f.legWidth, f.legWidth};
    case 34: case 39: return {f.shin, f.legWidth, f.legWidth};
    case 35: case 40: return {f.foot, f.foot, f.foot};
    default: return {f.width, f.width, f.width};                                    // the head's parts (hidden), the rest
    }
}
// a joint's own size (its skin), along its +X and across
inline Vec3 human_joint_scale(int j, const HumanFactors& f) {
    switch (j) {
    case 2: case 3: case 4: case 14: case 29: case 30: case 31: case 36: return {f.torso, f.width, f.width};
    case 5: case 9: return {f.shoulder, f.width, f.width};
    case 6: case 7: case 10: case 11: return {f.arm, f.width, f.width};
    case 32: case 37: return {f.thigh, f.legWidth, f.legWidth};
    case 33: case 38: return {f.shin, f.legWidth, f.legWidth};
    case 34: case 35: case 39: case 40: return {f.foot, f.legWidth, f.legWidth};
    default: return {f.width, f.width, f.width};
    }
}
inline Vec3 times(Vec3 a, Vec3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
// Link's drawn joints (world, J[0..41]) rebuilt with human proportions: each joint placed from its parent's rebuilt
// place by its offset in the parent's frame resized (human_offset_factor), every joint keeping its turn, its skin
// resized (human_joint_scale); then the whole lifted or lowered so his ankles' mean is at `ankleY`. False if any joint
// is not a number
inline bool human_body(Joint (&J)[rig::kJointCount], const HumanFactors& f, float ankleY) {
    Vec3 out[rig::kJointCount];
    for (int j = 0; j < rig::kJointCount; ++j)
        if (!finite(J[j].pos) || !std::isfinite(J[j].rot.w)) return false;
    out[0] = J[0].pos;
    for (int c = 1; c < rig::kJointCount; ++c) {
        const int p = rig::kLink[c].parent;
        const Vec3 local = rotate(conjugate(J[p].rot), J[c].pos - J[p].pos);
        out[c] = out[p] + rotate(J[p].rot, times(local, human_offset_factor(c, f)));
    }
    // his shoulders sit 2.6 units below his neck joint, a person's about 0.065 of the height below the neck's base
    // (kHumanNeck - kHumanShoulderJoint: the acromion 0.115 below the eyes, the joint 3 to 4 cm under it, ANSUR II): the
    // clavicles and arms lowered to there, measured on the rebuilt pose (a chain of factors left them 9 cm low)
    if (f.height > 0) {
        auto ball = [&](int c) {
            const Vec3 sc = times(J[c].scale, human_joint_scale(c, f));
            return out[c] + rotate(J[c].rot, times(rig::kClavicleToUpperArm, sc));
        };
        const float want = out[14].y - (kHumanNeck - kHumanShoulderJoint) * f.height;
        const float shift = want - 0.5f * (ball(5).y + ball(9).y);
        if (std::isfinite(shift))
            for (int j = 5; j <= 12; ++j) out[j].y += shift;  // (the clavicles 5, 9 and their arms 6-8, 10-12)
        // and across: his shoulder joints stood about 7 cm ahead of his neck (his bow pose's), a person's about 2: a
        // replay of a published full draw could not have the draw elbow both level with the arrow and in line with it
        Vec3 fwd = rotate(J[4].rot, Vec3{0, 1, 0});  // (the chest's +Y: forward)
        fwd = Vec3{fwd.x, 0, fwd.z};
        if (length(fwd) > 1e-3f && std::isfinite(f.shoulderShift)) {
            fwd = normalize(fwd);
            for (int j = 5; j <= 12; ++j) out[j] = out[j] + fwd * f.shoulderShift;
        }
    }
    const float lift = ankleY - 0.5f * (out[34].y + out[39].y);
    for (int j = 0; j < rig::kJointCount; ++j) {
        J[j].pos = out[j] + Vec3{0, std::isfinite(lift) ? lift : 0.0f, 0};
        J[j].scale = times(J[j].scale, human_joint_scale(j, f));
    }
    return true;
}

// ---- Stepping (body IK, docs/VR_BODY_IK.md "Stepping"): his drawn feet planted on the ground and stepping after his
// body as a person's do, at a person's cadence and step length for his speed and leg length.
// Published gait: walking at the usual pace, 1.31 m/s, 116.65 steps a minute (Tudor-Locke et al., Sports Medicine
// 2020, https://d-nb.info/1223247600/34), so 0.67 m a step; faster walking raises cadence and step length together
// (Fukuchi et al. 2019, a meta-analysis, https://pmc.ncbi.nlm.nih.gov/articles/PMC6595586/), here as the square root of
// the speed (both then grow alike); running, strides a minute 75.01 + 3.006 v from 1.64 to 4.68 m/s (wearable data,
// https://pubmed.ncbi.nlm.nih.gov/31079578/), 168 steps a minute at 3 m/s. Each foot swings 40 % of the gait cycle
// (two steps), the textbook walking split. A body of another leg length (Link's own, about 0.28 m, in normal view) by
// dynamic similarity (Froude): cadence scales with sqrt(g / leg), speed with sqrt(g leg); the published adults' leg
// (hip height) about 0.53 of 1.71 m
struct Gait { float cadence = 0, stepLength = 0, swing = 0; };  // steps a second, metres, seconds
// Walking (planted steps) is the adults' gait scaled to the legs by dynamic similarity, his own legs too: his own
// animation's measured gait is a run (246 to 264 steps a minute at 4 to 5 m/s, 0.71 of the scaled cadence, steps of 4
// legs with a flight between), and running now plays his own run (RunCycle). That run's factor taken for his walking
// made his walking steps too long for his legs: replayed, 15 to 19 % of his frames at 0.5 to 1.5 m/s had a foot over 5 %
// past his reach, 8 to 15 % with the scaled adults' gait. Steps up to 1.9 legs (the published runners' at 5 m/s, 1.67 m:
// 1.84 legs of 0.91 m)
struct GaitStyle { float cadence = 1.0f, maxStepLegs = 1.9f; };
constexpr GaitStyle kHumanGait{1.0f, 1.9f}, kLinkGait = kHumanGait;
// (the hips lowered as the feet spread, as a walker's do: Saunders' determinants of gait, the pelvis rising and falling
// about 4 to 5 cm a step. Holding the hips at standing height, a step of nearly straight legs could not reach its foot)
// how far his hips must come down for a foot at `foot` from a hip at `hip` with a leg of `leg`, kept within 98 % of it
inline float hip_drop_for(Vec3 hip, Vec3 foot, float leg) {
    const float reach = 0.98f * leg;
    const float across = std::sqrt((foot.x - hip.x) * (foot.x - hip.x) + (foot.z - hip.z) * (foot.z - hip.z));
    const float down = hip.y - foot.y;
    if (across >= reach) return down;
    return std::max(0.0f, down - std::sqrt(reach * reach - across * across));
}
inline Gait gait(float speed, float legMetres, GaitStyle style = kHumanGait) {
    constexpr float kAdultLeg = 0.53f * 1.71f;
    Gait g;
    if (!(speed > 0) || !(legMetres > 0.05f)) return g;
    const float k = std::sqrt(kAdultLeg / legMetres);
    const float v = speed * k;  // (the adult's speed for the same Froude number)
    const float walk = (116.65f / 60.0f) * std::sqrt(v / 1.31f);
    const float run = 2.0f * (75.01f + 3.006f * v) / 60.0f;
    const float w = std::clamp((v - 2.2f) / 0.6f, 0.0f, 1.0f);  // (walk to run between 2.2 and 2.8 m/s)
    g.cadence = style.cadence * k * (walk + (run - walk) * w);
    // (a step no longer than the style's most: faster than that, the cadence rises instead; short legs moved at your
    // speed would otherwise reach past their length and drag)
    if (speed / g.cadence > style.maxStepLegs * legMetres) g.cadence = speed / (style.maxStepLegs * legMetres);
    g.stepLength = speed / g.cadence;
    // (40 % of a cycle of two steps, but at most an adult's swing, about 0.4 s, for his legs: a foot's swing changes
    // little with speed, slower walking is longer on the ground. A whole 40 % at a slow pace, a foot swung for up to a
    // second while his body moved on, the other waiting its turn: in the recorded sessions his feet fell behind it)
    g.swing = std::min(0.8f / g.cadence, 0.4f * std::sqrt(legMetres / kAdultLeg));
    return g;
}
// One foot each side, planted where it was put down; it steps when its turn comes: when the place his body will want
// it (its place in his body now, half a step ahead along his travel) is more than its stride share from where it
// stands, or it is turned kStepAngle from his body's, one foot at a time. Moving, a foot leaves the ground 1.2 step
// lengths short of that place and lands there, a swing later: with the other foot's turn it travels a stride (two step
// lengths) a gait cycle, as a person's does at that cadence. Standing (under 0.15 m/s), small corrections at minStep
struct FootStepper {
    struct Foot {
        bool planted = false, stepping = false;
        float t = 0, dur = 0.3f;
        Vec3 pos, from;
        Quat rot, fromRot;
    };
    Foot feet[2];
    int steps = 0;  // (feet put down, for tests)
    // rest: where his body has each ankle now; travel: his body's velocity (units a second); unitsPerMetre; leg: hip to
    // ankle (units); minStep, lift (units). Writes each ankle's place and turn
    void update(float dt, const Vec3 rest[2], const Quat restRot[2], Vec3 travel, float unitsPerMetre, float leg,
                float minStep, float lift, Vec3 at[2], Quat atRot[2], GaitStyle style = kHumanGait) {
        constexpr float kStepAngle = 25.0f * 3.14159265f / 180.0f;
        travel.y = 0;
        const float speed = length(travel) / unitsPerMetre;
        const bool moving = speed > 0.15f;
        const Gait g = moving ? gait(speed, leg / unitsPerMetre, style) : Gait{};
        const float stepLen = g.stepLength * unitsPerMetre;
        const Vec3 dir = moving ? travel * (1.0f / length(travel)) : Vec3{};
        const float trigger = moving ? std::max(minStep, 1.2f * stepLen) : minStep;
        const float swing = moving ? g.swing : 0.3f;
        for (int sd = 0; sd < 2; ++sd) {
            Foot& f = feet[sd];
            if (!f.planted) f.planted = true, f.pos = rest[sd], f.rot = restRot[sd];
            const Vec3 goal = rest[sd] + dir * (0.5f * stepLen);
            const Vec3 off{goal.x - f.pos.x, 0, goal.z - f.pos.z};
            if (!f.stepping && !feet[1 - sd].stepping && (length(off) > trigger || angle_between(restRot[sd], f.rot) > kStepAngle))
                f.stepping = true, f.t = 0, f.dur = swing, f.from = f.pos, f.fromRot = f.rot;
            at[sd] = Vec3{f.pos.x, rest[sd].y, f.pos.z};
            atRot[sd] = f.rot;
            if (f.stepping) {
                f.t = std::min(1.0f, f.t + dt / f.dur);
                const float e = f.t * f.t * (3.0f - 2.0f * f.t);
                at[sd] = lerp(Vec3{f.from.x, rest[sd].y, f.from.z}, goal, e) + Vec3{0, lift * std::sin(3.14159265f * e), 0};
                atRot[sd] = normalize(slerp(f.fromRot, restRot[sd], e));
                if (f.t >= 1.0f) f.stepping = false, f.pos = goal, f.rot = restRot[sd], at[sd] = goal, atRot[sd] = restRot[sd], ++steps;
            }
        }
    }
};

// ---- Running (body IK, docs/VR_BODY_IK.md "Running"): faster than planted steps can follow, his legs run his own run.
// A planted-foot stepper with the hips at a fixed height cannot keep a runner's feet under him: a runner's hips rise and
// fall and both feet leave the ground between steps. Replayed over the recorded sessions, above about 2 m/s his feet were
// over 5 % past his legs' reach in 61 to 87 % of the frames. VRIK plays an animation for travel instead (its "animated
// locomotion"); here the animation is his own: his legs as the game's Move animation poses them, recorded live through a
// stride and played back along the distance he covers.
// The speed planted steps hold to: a person starts to run at a Froude number v^2 / (g leg) of about 0.5 (2 m/s for a
// 0.91 m leg; Link's 0.28 m legs 1.2 m/s)
inline float run_speed(float legMetres) { return std::sqrt(0.5f * 9.81f * std::max(legMetres, 0.05f)); }
struct RunCycle {
    static constexpr int kBins = 24;
    struct Pose { Vec3 ankle[2], knee[2]; Quat ankleRot[2]; };  // from each hip, in his frame (right, up, forward)
    bool valid = false;
    float length = 0;   // a stride, two steps (units of the recording)
    float speed = 0;    // m/s it was recorded at
    float leg = 0;      // his leg when recorded, hip to ankle stretched (units)
    Pose bins[kBins];
};
// Records his Move animation's legs at each step: fed his hips', knees' and ankles' places and the ankles' turns as
// animated, his position and heading. A stride complete (three crossings of his feet, along his facing, at a steady speed
// within 20 %) makes a cycle; walking (under 2.5 m/s at 100 units a metre) and running kept apart
struct RunRecorder {
    struct Sample { float s; RunCycle::Pose p; float lead; };
    Sample samples[64];
    int n = 0;
    float dist = 0, crossAt[3] = {0, 0, 0};
    int crossings = 0;
    float lastLead = 0, minSpeed = 1e9f, maxSpeed = 0;
    bool have = false;
    Vec3 lastPos;
    RunCycle cycle[2];  // [0] walking, [1] running
    void reset() { n = 0, crossings = 0, dist = 0, have = false, minSpeed = 1e9f, maxSpeed = 0; }
    // walking: his animation walks his legs this step (the game's Move, travelling); dt: the step's seconds
    void step(bool walking, Vec3 pos, float heading, const Vec3 hip[2], const Vec3 knee[2], const Vec3 ankle[2],
              const Quat ankleRot[2], float leg, float unitsPerMetre, float dt) {
        if (!walking || !finite(pos)) return reset();
        const Vec3 fwd = heading_dir(heading), right = heading_right(heading);
        auto local = [&](Vec3 v) { return Vec3{dot(v, right), v.y, dot(v, fwd)}; };
        const float move = have ? std::sqrt((pos.x - lastPos.x) * (pos.x - lastPos.x) + (pos.z - lastPos.z) * (pos.z - lastPos.z)) : 0;
        lastPos = pos;
        if (!have) { have = true; return; }
        if (!(move > 0.5f) || move > 40.0f) return reset();
        const float speed = move / dt / unitsPerMetre;
        minSpeed = std::min(minSpeed, speed), maxSpeed = std::max(maxSpeed, speed);
        if (maxSpeed > 1.2f * minSpeed + 0.2f) { const Vec3 keep = lastPos; reset(); have = true; lastPos = keep; return; }
        dist += move;
        RunCycle::Pose p;
        const Quat unturn = yaw_quat(-heading);
        for (int k = 0; k < 2; ++k) {
            p.ankle[k] = local(ankle[k] - hip[k]), p.knee[k] = local(knee[k] - hip[k]);
            p.ankleRot[k] = normalize(unturn * ankleRot[k]);
        }
        const float lead = p.ankle[0].z - p.ankle[1].z;  // (one foot ahead of the other: its sign flips each step)
        if (n == 64) { for (int i = 1; i < 64; ++i) samples[i - 1] = samples[i]; --n; }
        samples[n++] = {dist, p, lead};
        if (n > 1 && (lead > 0) != (lastLead > 0)) {
            // the crossing, between the last two samples
            const Sample& a = samples[n - 2];
            const float t = a.lead / (a.lead - lead);
            crossAt[0] = crossAt[1], crossAt[1] = crossAt[2], crossAt[2] = a.s + (dist - a.s) * t;
            if (++crossings >= 3 && lastLead < 0) {  // (a whole stride: from one left-foot-forward crossing to the next)
                const float s0 = crossAt[0], s1 = crossAt[2], L = s1 - s0;
                RunCycle& c = cycle[speed >= 2.5f ? 1 : 0];
                RunCycle out;
                out.length = L, out.speed = 0.5f * (minSpeed + maxSpeed), out.leg = leg, out.valid = L > 1.0f;
                for (int b = 0; b < RunCycle::kBins && out.valid; ++b) {
                    const float s = s0 + L * (b + 0.5f) / RunCycle::kBins;
                    int i = 0;
                    while (i + 1 < n && samples[i + 1].s < s) ++i;
                    if (i + 1 >= n || samples[i].s > s) { out.valid = false; break; }
                    const Sample &x = samples[i], &y = samples[i + 1];
                    const float u = std::clamp((s - x.s) / std::max(y.s - x.s, 1e-4f), 0.0f, 1.0f);
                    for (int k = 0; k < 2; ++k) {
                        out.bins[b].ankle[k] = lerp(x.p.ankle[k], y.p.ankle[k], u);
                        out.bins[b].knee[k] = lerp(x.p.knee[k], y.p.knee[k], u);
                        out.bins[b].ankleRot[k] = normalize(slerp(x.p.ankleRot[k], y.p.ankleRot[k], u));
                    }
                }
                if (out.valid) c = out;
            }
        }
        lastLead = lead;
    }
};
// His legs' pose at phase `phase` (0..1 of a stride) of a cycle, from his hips, for a leg `legScale` times as long as
// the recording's. Facing and movement apart (docs/VR_BODY_IK.md "Moving backwards"): the stride runs along `strideYaw`
// (his travel; for a backward cycle the way opposite it, the cycle's own forward), its swing stretched `along` times
// with speed (run_along); his knees and feet turn with his hips, `facingYaw`, never with his movement
inline void run_pose(const RunCycle& c, float phase, float legScale, float strideYaw, float facingYaw, float along,
                     const Vec3 hip[2], Vec3 ankle[2], Vec3 kneeDir[2], Quat ankleRot[2]) {
    phase -= std::floor(phase);
    const float f = phase * RunCycle::kBins - 0.5f;
    const int i0 = (int(std::floor(f)) + RunCycle::kBins) % RunCycle::kBins, i1 = (i0 + 1) % RunCycle::kBins;
    const float u = f - std::floor(f);
    const Vec3 fwd = heading_dir(facingYaw), right = heading_right(facingYaw), stride = heading_dir(strideYaw);
    const Quat turn = yaw_quat(facingYaw);
    for (int k = 0; k < 2; ++k) {
        const Vec3 a = lerp(c.bins[i0].ankle[k], c.bins[i1].ankle[k], u) * legScale;
        const Vec3 kn = lerp(c.bins[i0].knee[k], c.bins[i1].knee[k], u);
        ankle[k] = hip[k] + right * a.x + Vec3{0, a.y, 0} + stride * (a.z * along);
        // the way the knee bends: its place off the cycle's own hip-to-ankle line, turned with his hips. (Its place from
        // the hip swings with the thigh, along the cycle's stride; against a stride running sideways that swing was left
        // over in it and bent the knee backwards, 29 % of the fast sideways steps of the owner's run, 2026-12-17. Along
        // the cycle's own stride the two are the same)
        const Vec3 line = normalize(a, Vec3{0, -1, 0});
        const Vec3 bend = kn - line * dot(kn, line);
        kneeDir[k] = right * bend.x + Vec3{0, bend.y, 0} + fwd * bend.z;
        ankleRot[k] = normalize(turn * slerp(c.bins[i0].ankleRot[k], c.bins[i1].ankleRot[k], u));
    }
}
// A cycle's foot swing: how far each ankle goes along his facing over the loop, both feet's mean (units of the cycle)
inline float cycle_span(const RunCycle& c) {
    float sum = 0;
    for (int k = 0; k < 2; ++k) {
        float lo = 1e9f, hi = -1e9f;
        for (const RunCycle::Pose& p : c.bins) lo = std::min(lo, p.ankle[k].z), hi = std::max(hi, p.ankle[k].z);
        sum += hi - lo;
    }
    return 0.5f * sum;
}
// A cycle's stride at `speed` (m/s) against its own: a runner's step lengthens as v^0.87 (2 x (75.01 + 3.006 v) steps a
// minute), as the forward run always did
inline float run_stride_factor(const RunCycle& c, float speed) {
    return c.speed > 0 ? std::pow(std::clamp(speed / c.speed, 0.3f, 2.0f), 0.87f) : 1.0f;
}
// How far its swing is stretched along his travel at `speed`: with the stride when that is longer than the cycle's own,
// at most as far as every ankle stays within 98 % of the leg's reach from its hip; never shorter than the cycle's own
// (shrunk with a shorter stride, to 0.35 at 1.5 m/s in a headset run, his feet hardly moved and slid more than his
// forward run had before)
inline float run_along(const RunCycle& c, float legScale, float speed) {
    float most = 2.0f;
    const float reach = 0.98f * c.leg * legScale;
    for (const RunCycle::Pose& p : c.bins)
        for (int k = 0; k < 2; ++k) {
            const Vec3 a = p.ankle[k] * legScale;
            const float side = a.x * a.x + a.y * a.y;
            if (std::fabs(a.z) > 0.5f && side < reach * reach) most = std::min(most, std::sqrt(reach * reach - side) / std::fabs(a.z));
        }
    return std::clamp(run_stride_factor(c, speed), 1.0f, std::max(most, 1.0f));
}

}  // namespace vr::body
