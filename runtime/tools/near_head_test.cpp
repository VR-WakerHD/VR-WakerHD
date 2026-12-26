// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// Near-Object Head Correction's decisions (runtime/src/vr/vr_near_head.h): which refreshes show the shifted
// picture, and when the head moves enough.
#include "vr/vr_near_head.h"

#include <cmath>
#include <cstdio>

using namespace vr::near_head;
static int failures = 0;
#define CHECK(c) \
    do { \
        if (!(c)) std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c), ++failures; \
    } while (0)

int main() {
    // 90 Hz (made for refresh 2) and 120 Hz (3): the refreshes before it show the picture as drawn; a late frame's go on with it
    CHECK(!shows_shift(0, 2) && !shows_shift(0.98, 2) && !shows_shift(1.02, 2));
    CHECK(shows_shift(1.98, 2) && shows_shift(2.02, 2) && shows_shift(3, 2));
    CHECK(!shows_shift(2, 3) && shows_shift(3, 3));
    CHECK(!shows_shift(2, 0) && !shows_shift(-1, 2) && !shows_shift(NAN, 2));  // (none drawn; no time)

    Moving m;
    CHECK(!m.update(0.0005f));                       // held still
    CHECK(m.update(0.0009f) && m.update(0.0005f));   // moving, and not flickering off just under the mark
    CHECK(!m.update(0.0003f));
    CHECK(!m.update(0.5f) && !m.update(NAN));        // a tracking jump, no pose
    CHECK(!m.update(0.0005f));

    if (!failures) std::puts("near_head_test: all passed");
    return failures != 0;
}
