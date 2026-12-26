// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// Near-Object Head Correction (docs/VR_NEAR_HEAD_CORRECTION.md), its decisions: a Quest 3 or 3S at 30 fps shows each
// game picture on three or four refreshes. The headset turns the picture to the head on each, but a turning head also
// moves the eyes sideways, which it leaves out: far things stay smooth, near ones step at 30 a second. For the last
// refresh of a picture's slot a version of it is drawn with near things where the eyes will be by then (vr_genframe
// near_draw), shown when that refresh is sent the picture again anyway. It never sends a frame itself.
// Pure: near_head_test checks it.
#pragma once
namespace vr::near_head {

// vr.nearHeadCorrection: off; basic ("grid" in files saved before the menu had it; the picture moved by a coarse grid, one read a pixel); full (each pixel searched)
enum class Mode : int { Off = 0, Grid = 1, Full = 2 };
inline const char* mode_key(Mode m) { return m == Mode::Full ? "full" : m == Mode::Grid ? "basic" : "off"; }

// whether a frame sent again `after` refreshes past the picture's own shows the version drawn for refresh `made` (0: none
// drawn): from that refresh on. Before it the picture as drawn, which is nearer to right there
inline bool shows_shift(double after, int made) { return made > 0 && after > double(made) - 0.5; }

// whether the eyes move enough to be worth it: metres from where the picture was drawn to the version's eyes.
// 0.8 mm is about 2 pixels at 0.4 m; a head held still stays under it and costs nothing
struct Moving {
    static constexpr float kOn = 0.0008f, kOff = 0.0004f, kMost = 0.15f;  // (kMost: a tracking jump, not a movement)
    bool on = false;
    bool update(float metres) {
        if (!(metres >= 0) || metres > kMost) return on = false;
        return on = metres > (on ? kOff : kOn);
    }
};

}  // namespace vr::near_head
