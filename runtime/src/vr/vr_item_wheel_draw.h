// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The VR item wheel's picture (docs/VR_ITEM_WHEEL.md): what the game thread shows (vr_game.cpp set_wheel) and the
// picture the render thread puts in its quad layer (vr_vulkan.cpp). The picture is drawn on the CPU whole only when its
// contents change (the page, the inventory); the highlight's animation and the middle's text draw only their own parts
// again (a whole picture takes milliseconds: too long to draw per frame).
#pragma once
#include <cstdint>
#include <vector>

#include "vr_item_wheel.h"
#include "vr_math.h"

namespace vr {

struct WheelView {
    bool visible = false;
    Pose pose;              // tracking space; the picture faces +Z (towards the head)
    float size = 0.3f;      // metres (its side)
    uint64_t version = 0;   // changes with the contents: the pages, the page shown, the icons (drawn again whole)
    std::vector<WheelPageItems> pages;
    std::vector<int> icons;  // per item number (256): the icon frame of BtnItemIcon_00, -1 none
    int page = 0;
    int index = 0;           // the chosen item on the page (-1 none: chosen by hand, the hand over no item)
    // per item on the page, its highlight 0..1 (the chosen one rises to 1, the one left falls back: an animation)
    std::vector<float> grow;
    float flash = 0;         // 0..1: the choice just taken (the chosen item lit up while the wheel closes)
    bool pointing = false;   // chosen by hand (the hints say so)
    bool byTrigger = false;  // opened by the trigger: let go of it to take the item (else the grip)
    int button = 0;          // the button the choice goes on (0 X, 1 Y, 2 R)
};

// game thread: what the wheel shows now
void set_wheel_view(const WheelView& v);
// render thread: the wheel as last set (false: not shown)
bool wheel_view(WheelView& out);
// render thread: the picture for `v` (kWheelPixels square, RGBA8 with premultiplied alpha, rows top-down), drawn again
// whole only when v.version changed, in part when the highlight or the middle's text did; `bgra` swaps red and blue (a
// BGRA swapchain)
const std::vector<uint8_t>& wheel_pixels(const WheelView& v, bool bgra);

}  // namespace vr
