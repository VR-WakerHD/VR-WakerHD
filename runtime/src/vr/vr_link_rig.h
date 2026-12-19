// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// Link's skeleton as measured (docs/VR_BODY_IK.md, "Link's skeleton"): the joint hierarchy of his body model and each
// bone's rest length, in game units. Every proportion the body IK uses comes from here, not from an adult human's.
// The numbers were read from his model's skeleton (the cl model in Link.bfres, Wii U layout) on 2026-12-16; at run
// time link_rig_check compares them with his live joints once per Link, so a model that differs shows in the log.
#pragma once
#include <cmath>
#include <cstdint>
#include "vr_math.h"

namespace vr::rig {

struct RigJoint {
    const char* name;
    int8_t parent;   // -1: the root
    float length;    // rest length of the bone from the parent to this joint (units); 0: at the parent's place
};

constexpr int kJointCount = 42;
constexpr RigJoint kLink[kJointCount] = {
    {"link_root", -1, 0},          // 0
    {"center", 0, 0},              // 1: parent of the spine (2) and the waist (29): upper and lower body apart
    {"body_chn", 1, 0},            // 2: bent by the game's aim (mBodyAngle)
    {"stomach_jnt", 2, 0},         // 3
    {"chest_jnt", 3, 11.750f},     // 4
    {"Lshoulder_jnt", 4, 19.654f}, // 5: left clavicle (its pivot on the body's centre line)
    {"LarmA_jnt", 5, 14.838f},     // 6: left upper arm (the clavicle bone ends here)
    {"LarmB_jnt", 6, 17.029f},     // 7: left forearm (the upper arm's length)
    {"cl_LhandA", 7, 18.325f},     // 8: left hand (the forearm's length)
    {"Rshoulder_jnt", 4, 19.654f}, // 9
    {"RarmA_jnt", 9, 14.838f},     // 10
    {"RarmB_jnt", 10, 17.029f},    // 11
    {"cl_RhandA", 11, 18.325f},    // 12
    {"cl_podA", 4, 23.371f},       // 13: the back's attach point (sword, shield)
    {"neck_jnt", 4, 22.263f},      // 14
    {"head_jnt", 14, 4.008f},      // 15
    {"Lmomi_jnt", 15, 24.049f},    // 16: sideburns
    {"Rmomi_jnt", 15, 24.049f},    // 17
    {"chin_jnt", 15, 8.143f},      // 18
    {"cl_eye", 15, 0},             // 19
    {"cl_hana", 15, 0},            // 20
    {"cl_mayu", 15, 0},            // 21
    {"hair1A_jnt", 15, 33.673f},   // 22
    {"hair1B_jnt", 22, 10.635f},   // 23
    {"hair2A_jnt", 15, 33.603f},   // 24
    {"hair2B_jnt", 24, 9.071f},    // 25
    {"hatA_jnt", 15, 27.443f},     // 26
    {"hatB_jnt", 26, 16.000f},     // 27
    {"hatC_jnt", 27, 18.750f},     // 28
    {"waist_chn", 1, 0},           // 29
    {"waist_jnt", 29, 0},          // 30
    {"Lclotch_jnt", 30, 10.419f},  // 31: left pelvis
    {"LlegA_jnt", 31, 8.250f},     // 32: left thigh (the hip joint)
    {"LlegB_jnt", 32, 14.002f},    // 33: left shin (the thigh's length)
    {"Lfoot_jnt", 33, 14.270f},    // 34: left ankle (the shin's length)
    {"Ltoe_jnt", 34, 5.701f},      // 35
    {"Rclotch_jnt", 30, 10.419f},  // 36
    {"RlegA_jnt", 36, 8.250f},     // 37
    {"RlegB_jnt", 37, 14.002f},    // 38
    {"Rfoot_jnt", 38, 14.270f},    // 39
    {"Rtoe_jnt", 39, 5.701f},      // 40
    {"cl_back", 0, 0},             // 41
};

// whether joint j is `root` or below it in the hierarchy
constexpr bool in_subtree(int j, int root) {
    for (int k = j; k >= 0 && k < kJointCount; k = kLink[k].parent)
        if (k == root) return true;
    return false;
}

// the upper arm's root in its clavicle's frame (LarmA_jnt / RarmA_jnt's local translation, both sides)
constexpr Vec3 kClavicleToUpperArm{14.838f, 0.019f, 0.0f};

// Link's proportions (units), from the table
constexpr float kUpperArm = 17.029f, kForearm = 18.325f, kThigh = 14.002f, kShin = 14.270f;
constexpr float kShoulderToWrist = kUpperArm + kForearm;  // 35.354 (vr_game.cpp kLinkArmUnits 35.3)
constexpr float kShoulderWidth = 2.0f * 14.838f;          // ball to ball across the clavicle pivots (29.68)
constexpr float kHipWidth = 18.0f;                        // hip joint to hip joint
constexpr float kHipHeight = 31.5f;                       // hip joint above the soles, rest pose
constexpr float kShoulderHeight = 76.41f;                 // shoulder ball above the soles, rest pose

struct RigCheck {
    int checked = 0;      // bones compared
    int off = 0;          // bones more than kTolerance from the table
    int worst = -1;       // the joint of the worst
    float worstLive = 0;  // its live length
};
constexpr float kTolerance = 0.05f;  // of the table's length (the animations move joints, they do not stretch bones)

// compares the live bone lengths with the table. pos(j) gives joint j's live position (units); n the live joint count
template <typename Pos>
RigCheck check(int n, Pos pos) {
    RigCheck r;
    if (n < kJointCount) return r;
    float worstRatio = 0;
    for (int j = 0; j < kJointCount; ++j) {
        const RigJoint& b = kLink[j];
        if (b.parent < 0 || b.length < 1.0f) continue;
        const auto d = pos(j) - pos(b.parent);
        const float live = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
        if (!std::isfinite(live)) continue;
        ++r.checked;
        const float ratio = std::fabs(live - b.length) / b.length;
        if (ratio > kTolerance) ++r.off;
        if (ratio > worstRatio) worstRatio = ratio, r.worst = j, r.worstLive = live;
    }
    return r;
}

}  // namespace vr::rig
