// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// What a retry of the refresh rate asks for (vr_vulkan.cpp verify_refresh_rate), when the runtime accepted the request
// but the headset runs at another rate.
//
// (2026-11-28) Quest 3S logs: 90 or 120 Hz accepted and never taken, the same value asked for 11 times. Every switch seen
// followed a request for another value than the last one: 72 Hz asked for, then 90, and the headset went 72 -> 90. So on
// a Quest the retries go in pairs: first the rate the headset runs at, 2 s later the one chosen, which is then a change.
// Not known from Meta's documentation: that the runtime leaves out a repeated request is what the logs suggest.
#pragma once

namespace vr::refresh_retry {
constexpr int kTries = 10;
// `attempt` from 1 to kTries; pairs: a Quest. The last one always asks for the rate chosen
constexpr float rate(int attempt, bool pairs, float actual, float chosen) {
    return pairs && attempt % 2 == 1 && actual > 0 ? actual : chosen;
}
static_assert(rate(1, true, 72, 120) == 72 && rate(2, true, 72, 120) == 120);
static_assert(rate(9, true, 72, 90) == 72 && rate(kTries, true, 72, 90) == 90);
static_assert(rate(1, false, 72, 120) == 120 && rate(2, false, 72, 120) == 120);  // (a PC: as before)
static_assert(rate(1, true, 0, 90) == 90);                                         // (the rate not known)
}  // namespace vr::refresh_retry
