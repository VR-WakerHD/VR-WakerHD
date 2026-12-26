// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// A Quest 3's or 3S's sharper picture (2026-12-24, docs/VR_UPSCALING.md "Textures for the enlarged picture";
// docs/VR_FOVEATION.md "The narrower view"): the eyes are drawn small and enlarged. Pure: picture_detail_test checks it.
#pragma once
#include <algorithm>
#include <cmath>

namespace vr::picture_detail {

// How much finer a texture level to read, in sixteenths of a level (0..16): the GPU picks a level for the pixels drawn,
// the player sees them enlarged from `drawn` to `shown` pixels, log2(shown / drawn) levels too soft. One level at most
constexpr int kStep = 16;
inline int texture_steps(float drawn, float shown) {
    if (!(drawn > 0) || !(shown > drawn)) return 0;
    return std::clamp(int(std::lround(std::log2(shown / drawn) * kStep)), 0, kStep);
}
inline float texture_bias(int steps) { return -float(std::clamp(steps, 0, kStep)) / kStep; }

// How far out a point of the picture is, as a share of the way from the middle to the edge of the headset's WHOLE field
// (the foveation rings' measure), the picture covering `fovScale` of it: x, y -1..1 over the picture
inline float field_distance(float x, float y, float fovScale) {
    return std::sqrt(x * x + y * y) * (fovScale > 0 && fovScale < 1 ? fovScale : 1.0f);
}

}  // namespace vr::picture_detail
