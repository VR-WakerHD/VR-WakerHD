// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The headset's picture layers drawn into the desktop window (2026-11-29, the owner: chest item text, NPC text boxes, the
// menu screen, the Wind Waker's notes and the item wheel missing from the VR View). In the headset these are OpenXR
// layers the compositor lays over the eyes' pictures: the game's UI layer, the GamePad panel, the item wheel. The
// window composes the eyes' pictures itself (present.cpp), so it never had them. This draws a layer's picture as an eye
// sees it (vr_vulkan.cpp handheld_into_window). Render thread only; its pipeline is made on a worker thread.
#pragma once
#include "backend.h"
#include "vr/openxr_session.h"

namespace gfxvk::vr_window_layers {

// a layer: its picture and where it is (tracking space; the picture faces +Z, +X right, +Y up; metres)
struct Layer {
    VkImageView view = VK_NULL_HANDLE;  // in SHADER_READ_ONLY_OPTIMAL
    bool linear = false;                // its samples are linear (an sRGB view), else display-encoded
    bool opaque = false;                // its alpha is not used, else premultiplied
    vr::Pose pose;
    float width = 0, height = 0;
    float u1 = 1, v1 = 1;               // the part of the picture shown, from its top left
    float radius = 0;                   // over 0: bent as a cylinder layer of this radius (metres)
};

// (before the parts) the item wheel's picture (`side` square, RGBA or BGRA bytes) into an image of its own; its view,
// null when it could not be made
VkImageView wheel_picture(VkCommandBuffer cmd, const std::vector<uint8_t>& pixels, uint32_t side, bool bgra);
// the layers in order, as vr_laser_draw::draw_in (vr_laser_draw.h). False: nothing recorded
bool draw_in(VkCommandBuffer cmd, VkImage target, VkImageView targetView, VkFormat format, VkExtent2D extent,
             const VkViewport& viewport, const VkRect2D& scissor, const vr::xr::EyeView& eye, const Layer* layers, int count);

}  // namespace gfxvk::vr_window_layers
