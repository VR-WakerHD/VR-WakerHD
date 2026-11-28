// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The handheld GamePad drawn into the eyes' pictures (docs/VR_HANDHELD_GAMEPAD.md, vr/vr_handheld.h): a 3D device in
// the tracking space, its screen the game's own GamePad picture sampled where the game drew it (no copy). One small
// pass per eye into the headset's swapchain image after the eye picture is in it (vr_vulkan.cpp record_eyes). The pass
// has a depth of its own: the touching hand's shape (Link's open hand, vr_handheld.h View::proxy) is drawn into it
// first, depth only, so the device is hidden where that hand is nearer the eye than the screen and drawn over
// everything else of the picture (his holding hand, behind it). With Link's hands in their own layer (low frame
// rates: docs/VR_HANDS_LAYER_PLAN.md) the device is drawn into that layer too, over his holding hand, with the same
// hole for his touching one. Render thread only.
#pragma once
#include "backend.h"
#include "vr/openxr_session.h"
#include "vr/vr_handheld.h"

namespace gfxvk::vr_handheld_draw {

// whether the device can be drawn into images of this format here (dynamic rendering, the screen sampleable)
bool available(const Surface* screen, VkFormat target);
// the device `device` as seen by `eye` (its pose and the field of view the picture was drawn with) over the part
// `rect` of `target` (a swapchain image in COLOR_ATTACHMENT_OPTIMAL, left so); `screen` the GamePad's picture, its
// part `shown` (from the top left; 0: all). False: nothing recorded
// `device` as drawn (vr::handheld::as_drawn). `hole`: the touching hand's shape kept in front of the device (false: the
// whole device drawn, as under Link's hands' layer, which has the hole)
bool draw(VkCommandBuffer cmd, VkImage target, VkFormat format, VkExtent2D rect, const vr::xr::EyeView& eye,
          const vr::handheld::View& device, Surface* screen, VkExtent2D shown, bool hole = true);
// the same into a part of a larger image (the desktop window, docs/VR_HANDHELD_GAMEPAD.md): `extent` the whole
// image, `viewport` where the eye's picture is in it, `scissor` what may be drawn, `targetView` the image's own view
// (one is made and kept per image without it)
bool draw_in(VkCommandBuffer cmd, VkImage target, VkFormat format, VkExtent2D extent, const VkViewport& viewport,
             const VkRect2D& scissor, const vr::xr::EyeView& eye, const vr::handheld::View& device, Surface* screen,
             VkExtent2D shown, VkImageView targetView = VK_NULL_HANDLE, bool hole = true);
// (diagnostics, every 10 s in the log) the passes since the last call: drawn, with the touching hand's hole, the hole
// wanted but its shape not ready, and the recording's time on the render thread
struct Stats {
    uint32_t passes = 0, holes = 0, notReady = 0;
    double recordUs = 0;
};
Stats take_stats();
// the swapchain images' views, before the session's images go
void forget_views();
// made ahead (docs/VR_HANDHELD_GAMEPAD.md "Made ahead"): the shaders, the mesh, the pipeline for the eyes' `format`, the
// touching hand's depth pipeline and the face's picture, on worker threads, so the first pull-out doesn't freeze the
// render thread. want_prewarm (any thread, the game's: the handheld GamePad is in use) asks for it; prewarm (render
// thread, every frame: cheap) starts it once asked, once
void want_prewarm();
void prewarm(VkFormat format);
// (the renderer's smoke test, WWHD_VK_HANDHELD_SMOKE=1) the device's shaders compiled and its pipeline made for an
// 8-bit target, its face painted: 0 when all of it worked (no headset needed)
int smoke();

}  // namespace gfxvk::vr_handheld_draw
