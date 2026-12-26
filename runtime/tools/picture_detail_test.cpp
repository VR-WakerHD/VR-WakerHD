// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// A Quest 3's sharper picture (runtime/src/vr/vr_picture_detail.h): the texture level for the enlarged picture, and how
// much of a narrowed picture the foveation rings cover.
#include "vr/vr_picture_detail.h"

#include <cstdio>

using namespace vr::picture_detail;
static int failures = 0;
#define CHECK(c) \
    do { \
        if (!(c)) std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c), ++failures; \
    } while (0)

// the percentage of a picture in blocks from `ring` out, as foveation.cpp's map counts it
static int blocks(unsigned width, unsigned height, unsigned texel, float ring, float fov) {
    const unsigned w = (width + texel - 1) / texel, h = (height + texel - 1) / texel;
    unsigned n = 0;
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x)
            n += field_distance((x + 0.5f) * texel / width * 2 - 1, (y + 0.5f) * texel / height * 2 - 1, fov) >= ring;
    return int(n * 100 / (w * h));
}

int main() {
    CHECK(texture_steps(630, 1260) == 16 && texture_bias(16) == -1.0f);  // 50 %: a level
    CHECK(texture_steps(882, 1260) == 8 && texture_bias(8) == -0.5f);    // 70 %, the default: half a level
    CHECK(texture_steps(1260, 1260) == 0 && texture_bias(0) == 0.0f);    // not enlarged: as the game has it
    CHECK(texture_steps(2000, 1260) == 0 && texture_steps(0, 1260) == 0 && texture_steps(NAN, 1260) == 0);
    CHECK(texture_steps(100, 1260) == 16);                               // (never more than one)

    CHECK(blocks(630, 660, 8, 0.80f, 1.0f) == 50);  // (a Quest 3S log's "50% of it shaded in blocks")
    const int low = blocks(630, 660, 8, 0.80f, 0.75f);
    CHECK(low >= 12 && low <= 16);
    CHECK(blocks(882, 924, 8, 0.62f, 0.75f) < blocks(882, 924, 8, 0.62f, 1.0f));
    CHECK(field_distance(0.6f, 0.8f, 1.0f) == field_distance(0.6f, 0.8f, 0.0f));  // (no scale known: the whole field)
    if (!failures) std::printf("picture_detail_test: all passed (low: %d%% of a 75%% view in blocks, 50%% before)\n", low);
    return failures != 0;
}
