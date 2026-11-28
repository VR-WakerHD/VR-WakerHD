// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The handheld GamePad's view, from the game thread to the render thread (vr_handheld.h)
#include "vr_handheld.h"

#include <chrono>
#include <cstring>
#include <mutex>

namespace vr::handheld {
namespace {
std::mutex g_mu;
View g_view;
struct DrawnHand {
    bool valid = false;
    float m[16] = {};
    int model = 0;  // (-1 his left arm's joint, 1 his right's)
    std::chrono::steady_clock::time_point at{};
};
DrawnHand g_hands[2];
}  // namespace

void set_drawn_hand(int side, const float m[16], int model) {
    std::lock_guard<std::mutex> lock(g_mu);
    DrawnHand& h = g_hands[side > 0 ? 1 : 0];
    std::memcpy(h.m, m, sizeof h.m);
    h.model = model ? (model > 0 ? 1 : -1) : (side > 0 ? 1 : -1);
    h.valid = true;
    h.at = std::chrono::steady_clock::now();
}
bool drawn_hand(int side, float m[16], float maxAge, int* model) {
    std::lock_guard<std::mutex> lock(g_mu);
    const DrawnHand& h = g_hands[side > 0 ? 1 : 0];
    if (!h.valid || std::chrono::duration<float>(std::chrono::steady_clock::now() - h.at).count() > maxAge) return false;
    std::memcpy(m, h.m, sizeof h.m);
    if (model) *model = h.model;
    return true;
}

void set_view(const View& v) {
    std::lock_guard<std::mutex> lock(g_mu);
    g_view = v;
}
bool view(View& out) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_view.visible) return false;
    out = g_view;
    return true;
}

}  // namespace vr::handheld
