// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// Guest-memory rings the runtime itself writes before each draw that reads them (gx2_core.cpp: the joined quads' and
// meshes' vertices, their per-piece uniform blocks). (2026-12-04, the owner's PC log in a particle-heavy scene: the
// buffer cache armed their ranges (written-watch: a range seen again within kFirstSightFrames is armed) and our own copy
// into them on the next lap faulted and re-protected them: write-watch protecting calls 32 -> 90 a frame and faults 37 ->
// 110 over the session, the render thread 17 % in memcpy and 9 % in mprotect, 86 -> 68 fps.) Their bytes are new at
// every draw, so the buffer cache never caches or arms a range inside one (cached_guest_range: the uncached copy).
#pragma once
#include <atomic>
#include <cstdint>

namespace host_rings {
constexpr int kMax = 8;
struct Ring { std::atomic<uint32_t> start{0}, end{0}; };
inline Ring* rings() { static Ring r[kMax]; return r; }
inline std::atomic<int>& count() { static std::atomic<int> n{0}; return n; }
// once per ring, at its allocation (any thread)
inline void add(uint32_t start, uint32_t bytes) {
    const int i = count().fetch_add(1, std::memory_order_relaxed);
    if (i >= kMax || !start || !bytes) return;
    rings()[i].end.store(start + bytes, std::memory_order_relaxed);
    rings()[i].start.store(start, std::memory_order_release);
}
// a range overlapping one of them
inline bool overlaps(uint32_t addr, uint32_t size) {
    const int n = count().load(std::memory_order_acquire);
    const uint64_t a = addr, b = uint64_t(addr) + size;
    for (int i = 0; i < n && i < kMax; ++i) {
        const uint32_t s = rings()[i].start.load(std::memory_order_acquire);
        if (s && a < rings()[i].end.load(std::memory_order_relaxed) && b > s) return true;
    }
    return false;
}
}  // namespace host_rings
