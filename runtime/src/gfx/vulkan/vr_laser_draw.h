// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The aiming laser's and the Cyclos Hands' rays drawn into a picture (2026-11-26, the owner: "the god hands appear on vr
// view port now but the rays they cast don't appear on vr view port"). In the headset the rays are OpenXR quad layers
// (vr/vr_laser.h: the beam, its dot, the ring round Link, parts of one small picture), laid over the eyes' pictures by
// the compositor; the desktop window composes the eyes' pictures itself (present.cpp), so it never had them. This draws
// the same quads, from the same picture, into a part of the window's picture as an eye saw them (vr_vulkan.cpp
// handheld_into_window). Render thread only; never makes a pipeline there (a worker does, nothing drawn until it is).
#pragma once
#include "backend.h"
#include "vr/openxr_session.h"

namespace gfxvk::vr_laser_draw {

// one quad as the compositor gets it: its centre and turn (tracking space; the picture faces +Z, +X right, +Y up),
// its size (metres), the part of the laser's picture it shows (pixels, from the top left)
struct Quad {
    vr::Pose pose;
    float width = 0, height = 0;
    int x = 0, y = 0, w = 0, h = 0;
};

// the quads `quads` as `eye` sees them, into a part of `target` (in COLOR_ATTACHMENT_OPTIMAL, left so): `extent` the
// whole image, `viewport` where the eye's picture is in it, `scissor` what may be drawn, `targetView` the image's own
// view. Blended over the picture (the laser's picture is premultiplied). False: nothing recorded (the shaders, the
// pipeline or the picture not ready yet: they are being made off the render thread)
bool draw_in(VkCommandBuffer cmd, VkImage target, VkImageView targetView, VkFormat format, VkExtent2D extent,
             const VkViewport& viewport, const VkRect2D& scissor, const vr::xr::EyeView& eye, const Quad* quads, int count);

}  // namespace gfxvk::vr_laser_draw
