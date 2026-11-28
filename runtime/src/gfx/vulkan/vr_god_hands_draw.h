// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// God Hands drawn into the eyes' pictures (docs/VR_GOD_HANDS_PLAN.md, vr/vr_god_hands.h): two translucent hands copied
// from Link's, a layer over the picture in the tracking space (after the world and the handheld GamePad), blended by
// their opacity with a soft rim. One small pass per eye (vr_vulkan.cpp record_eyes). Render thread only.
#pragma once
#include "backend.h"
#include "vr/openxr_session.h"
#include "vr/vr_god_hands.h"

namespace gfxvk::vr_god_hands_draw {

// the hands `v` as seen by `eye` over the part `rect` of `target` (a swapchain image in COLOR_ATTACHMENT_OPTIMAL, left
// so). False: nothing recorded (not ready: the hand shapes are still being read, or the device can't)
// `hands`: which (bit 0 the left, bit 1 the right): with the handheld GamePad out, the hand holding it is drawn before
// the device and the other after it (the device in front of its holding hand, behind its touching one)
bool draw(VkCommandBuffer cmd, VkImage target, VkFormat format, VkExtent2D rect, const vr::xr::EyeView& eye,
          const vr::god_hands::View& v, unsigned hands = 3);
// the same into a part of a larger image (the desktop window: docs/VR_GOD_HANDS_PLAN.md "In the desktop window"):
// `extent` the whole image, `viewport` where the eye's picture is in it, `scissor` what may be drawn, `targetView` the
// image's own view (one is made and kept per image without it). `workerOnly`: a pipeline not made yet for `format` is
// made on a worker thread, nothing drawn meanwhile (never on the render thread)
bool draw_in(VkCommandBuffer cmd, VkImage target, VkFormat format, VkExtent2D extent, const VkViewport& viewport,
             const VkRect2D& scissor, const vr::xr::EyeView& eye, const vr::god_hands::View& v, unsigned hands = 3,
             VkImageView targetView = VK_NULL_HANDLE, bool workerOnly = true);
// (inside a pass being recorded: the handheld GamePad's, vr_handheld_draw.cpp) Link's hand shape for `side` (-1 left,
// +1 right; `fist`: the fist, else the open hand) into that pass's depth only (no colour), at `mvp` (model units to clip space; z the
// pass's: nearer larger). Its colour format `format`, depth `depth`. False: not drawn (the shapes not read yet:
// prewarm starts them)
bool depth_shape(VkCommandBuffer cmd, VkFormat format, VkFormat depth, const float mvp[16], bool fist, int side);
// (render thread) depth_shape's pipeline for `format` / `depth` made on a worker thread ahead of the handheld GamePad's
// first pull-out (vr_handheld_draw.cpp prewarm); once
// the God Hands' own pipeline for the eyes' format, made on a worker thread once a session (their first turn-on in the
// Free Roam Camera never waits for it: 1.9 s on the render thread, the owner's freeze 2026-11-24); call on the render
// thread, any number of times
void prewarm_pipeline(VkFormat format);
void prewarm_depth(VkFormat format, VkFormat depth);
// the swapchain images' views, before the session's images go
void forget_views();
// the hands' shaders compiled on a worker thread ahead of their first draw (the vertex shader holds the four hand shapes
// as constants, about a second to compile: on the render thread at the first turn-on it froze the headset, the owner,
// 2026-11-22). Any thread, any number of times: started once; the hands are drawn once it is done
void prewarm();
bool prepared();  // (the shaders compiled: the hands can be drawn)

}  // namespace gfxvk::vr_god_hands_draw
