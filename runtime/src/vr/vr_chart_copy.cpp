// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// VR's copy of a treasure chart on the handheld GamePad: vr_chart_copy.h.
#include "vr_chart_copy.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

#include "guest_addr.h"
#include "runtime.h"

namespace vr::chart_copy {
namespace {

bool object(uint32_t p, uint32_t size) { return (p & 3) == 0 && p >= mem::kMem2Start && p <= mem::kMem2End - size; }

// the scene's coordinator (+0x218), as the game's own chart code reads it (0269B330, 02698A94)
uint32_t coordinator() {
    const uint32_t scene = ld32(GD(0x101F8344));
    return object(scene, 0x21C) ? ld32(scene + 0x218) : 0;
}

std::mutex g_mu;
Picture g_picture;                       // the last picture finished
std::atomic<uint64_t> g_generation{0};   // its generation
std::atomic<uint64_t> g_requested{0};    // the newest request (a worker finishing an older one drops it)

// (worker thread) the chart of `square` composed (compose_picture, vr_chart_compose.cpp) and kept for the renderer
void compose_now(uint64_t request, int index, int square, Live live) {
    const auto t0 = std::chrono::steady_clock::now();
    Picture pic;
    std::string errors;
    const int drawn = compose_picture(square, live, pic.rgba, errors);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (request != g_requested.load()) return;  // (a newer chart asked for meanwhile)
    {
        std::lock_guard<std::mutex> lk(g_mu);
        pic.generation = g_generation.load() + 1;
        pic.request = request;
        g_picture = std::move(pic);
        g_generation.store(g_picture.generation, std::memory_order_release);
    }
    LOG("[vr] chart copy: chart %d (sea square %d) composed from the game's pictures in %.0f ms: %d parts%s%s%s", index, square, ms,
        drawn, live.mark ? ", the treasure mark" : ", no treasure mark shown by the game", live.layers > 0 ? "" : ", no drawing layers shown",
        errors.empty() ? "" : (std::string("; not drawn:") + errors).c_str());
}

}  // namespace

int selected_chart() {
    const uint32_t coord = coordinator();
    const uint32_t map = object(coord, 0x2C) ? ld32(coord + 0x28) : 0;
    if (!object(map, 0xB0) || ld32(map + 4) != GD(0x100FB8B8)) return -1;  // (the map screen's type, gamepad_ui_state.cpp)
    const int32_t index = int32_t(ld32(map + 0xAC));
    return index >= 0 && index < 61 ? index : -1;
}

bool chart_square(int index, int& square, int& kind) {
    const uint32_t coord = coordinator();
    if (index < 0 || index >= 61 || !object(coord, 0x180)) return false;
    const uint32_t table = ld32(coord + 0x17C);
    const int32_t count = int32_t(ld32(coord + 0x174));
    if (!table || count <= 0 || count > 256 || !object(table, uint32_t(count) * 4)) return false;
    for (int32_t i = 0; i < count; ++i) {
        const uint32_t e = ld32(table + uint32_t(i) * 4);
        if (!object(e, 4)) continue;
        if (int8_t(ld8(e + 2)) == index + 1) {
            square = int8_t(ld8(e)), kind = ld8(e + 3);
            return true;
        }
    }
    return false;
}

bool compose(int index, int square, const aspect::ChartLive& live) {
    if (square < 1 || square > 49) return false;
    const uint64_t request = g_requested.fetch_add(1) + 1;
    std::thread(compose_now, request, index, square, Live{live.markX, live.markY, live.mark, live.layers}).detach();
    return true;
}

bool latest(Picture& out, uint64_t have) {
    if (g_generation.load(std::memory_order_acquire) <= have) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_picture.generation <= have || g_picture.rgba.size() != size_t(kWidth) * kHeight * 4) return false;
    out = g_picture;
    return true;
}

uint64_t ready_generation() { return g_generation.load(std::memory_order_acquire); }
uint64_t requested() { return g_requested.load(std::memory_order_acquire); }

}  // namespace vr::chart_copy
