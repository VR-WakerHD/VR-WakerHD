// SPDX-License-Identifier: MPL-2.0
// The draws per frame by draw list (draw_census.h).
#include "draw_census.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "guest_addr.h"
#include "runtime.h"

namespace draw_census {
namespace {
constexpr uint32_t kFirst = 0x5D40, kSlots = 64;  // gameInfo + 0x5D40 .. + 0x5E3F: the draw lists' pointers
// (the render thread's own)
uint32_t g_open = 0;            // the marker's word now (0: no list)
uint64_t g_count[kSlots + 2];   // per slot; [kSlots] another J3D buffer; [kSlots + 1] outside any list
uint64_t g_weather = 0;         // of those outside any list: the weather's quads (OP_WEATHER_QUADS)
uint64_t g_frames = 0;
auto g_since = std::chrono::steady_clock::now();
// (the game's thread) the callers of the draws outside any list
struct Caller {
    uint32_t at[3];
    bool dl;
    bool operator<(const Caller& o) const {
        return dl != o.dl ? dl < o.dl : std::lexicographical_compare(at, at + 3, o.at, o.at + 3);
    }
};
std::mutex g_guestMu;  // (the game may call GX2 from more than one of its threads)
int g_guestOpen = 0;
std::map<Caller, uint64_t> g_callers;
uint64_t g_guestFrames = 0, g_guestInside = 0, g_guestOutside = 0;
auto g_guestSince = std::chrono::steady_clock::now();
bool guest_word(uint32_t a) { return a >= mem::kMem2Start && a <= mem::kMem2End - 8 && !(a & 3); }
// (2026-11-25, the owner: "do we have anything on for the quest 3 or 3s for debugging or logging right now that will
// causes performance to drop? we need to turn that all off") the callers' census takes a lock at every draw the game
// makes and walks the stack and a map at each one outside its lists (1,100 to 1,900 a frame in the slow spots): off
// unless asked for, WWHD_DRAW_CALLERS=1. The census by list (a count on the render thread) stays
bool callers_on() {
    static const bool on = [] {
        const char* e = getenv("WWHD_DRAW_CALLERS");
        return e && *e == '1';
    }();
    return on;
}
}  // namespace

void guest_list(bool open) {
    if (!callers_on()) return;
    std::lock_guard<std::mutex> lock(g_guestMu);
    if (open) ++g_guestOpen;
    else if (g_guestOpen) --g_guestOpen;
}
std::atomic<uint64_t> g_gameCalls{0};
uint64_t game_calls() { return g_gameCalls.load(std::memory_order_relaxed); }
void guest_draw(bool displayList, uint32_t lr, uint32_t sp) {
    g_gameCalls.fetch_add(1, std::memory_order_relaxed);
    if (!callers_on()) return;
    std::lock_guard<std::mutex> lock(g_guestMu);
    if (g_guestOpen) {
        ++g_guestInside;
        return;
    }
    ++g_guestOutside;
    Caller k{{lr, 0, 0}, displayList};
    // up the back chain: each frame's first word the caller's frame, its second word there the return address
    uint32_t frame = guest_word(sp) ? ld32(sp) : 0;
    for (int i = 1; i < 3 && guest_word(frame); ++i) {
        k.at[i] = ld32(frame + 4);
        frame = ld32(frame);
    }
    if (g_callers.size() < 4096 || g_callers.count(k)) ++g_callers[k];
}
void guest_swap() {
    if (!callers_on()) return;
    std::lock_guard<std::mutex> lock(g_guestMu);
    ++g_guestFrames;
    const auto now = std::chrono::steady_clock::now();
    if (now - g_guestSince < std::chrono::seconds(10)) return;
    g_guestSince = now;
    if (g_guestFrames && g_guestOutside) {
        std::vector<std::pair<uint64_t, Caller>> order;
        for (const auto& [k, n] : g_callers) order.push_back({n, k});
        std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        const double f = double(g_guestFrames);
        std::string parts;
        char buf[160];
        for (size_t i = 0; i < order.size() && i < 12; ++i) {
            const Caller& k = order[i].second;
            std::snprintf(buf, sizeof buf, "; %.1f %s from %08X <- %08X <- %08X", double(order[i].first) / f,
                          k.dl ? "display list calls" : "draws", k.at[0], k.at[1], k.at[2]);
            parts += buf;
        }
        LOG("[draws] (10 s) the game's own calls a frame: %.0f in its lists, %.0f outside them (direct draws and display "
            "list calls), by caller%s", double(g_guestInside) / f, double(g_guestOutside) / f, parts.c_str());
    }
    g_callers.clear();
    g_guestFrames = g_guestInside = g_guestOutside = 0;
}

const char* slot_name(uint32_t offset) {
    switch (offset) {
    case 0x5D4C: return "the sky (opaque)";
    case 0x5D50: return "the sky (translucent)";
    case 0x5D54: return "P0 (Link's masking shapes, near the camera)";
    case 0x5D58: return "P1: Link and what he draws with him (opaque)";
    case 0x5D60: return "P1: Link and what he draws with him (translucent)";
    case 0x5D70: return "the islands and rooms (BG, opaque)";
    case 0x5D74: return "the islands and rooms (BG, translucent)";
    case 0x5DA0: return "the islands' invisible models (BG model 1)";
    default: return nullptr;
    }
}

uint32_t list_word(uint32_t buffer) {
    if (!buffer) return kOther;
    const uint32_t info = GD(0x1046F0B0);
    for (uint32_t i = 0; i < kSlots; ++i)
        if (ld32(info + kFirst + 4 * i) == buffer) return kList | (kFirst + 4 * i);
    return kOther;
}

void marker(uint32_t word) { g_open = word; }

void draw(bool weather) {
    if (g_open == kOther) ++g_count[kSlots];
    else if (g_open & kList) {
        const uint32_t i = ((g_open & 0xFFFF) - kFirst) / 4;
        ++g_count[i < kSlots ? i : kSlots];
    } else {
        ++g_count[kSlots + 1];
        if (weather) ++g_weather;
    }
}

void swap() {
    ++g_frames;
    const auto now = std::chrono::steady_clock::now();
    if (now - g_since < std::chrono::seconds(10)) return;
    g_since = now;
    if (g_frames) {
        uint64_t total = 0;
        std::vector<std::pair<uint64_t, uint32_t>> order;
        for (uint32_t i = 0; i < kSlots + 2; ++i) {
            total += g_count[i];
            if (g_count[i]) order.push_back({g_count[i], i});
        }
        std::sort(order.rbegin(), order.rend());
        const double f = double(g_frames);
        std::string parts;
        char buf[160];
        for (const auto& [count, i] : order) {
            if (i < kSlots) {
                const uint32_t off = kFirst + 4 * i;
                const char* name = slot_name(off);
                if (name) std::snprintf(buf, sizeof buf, "; %.0f %s", double(count) / f, name);
                else std::snprintf(buf, sizeof buf, "; %.0f list +0x%04X", double(count) / f, off);
            } else if (i == kSlots) {
                std::snprintf(buf, sizeof buf, "; %.0f another J3D buffer", double(count) / f);
            } else {
                std::snprintf(buf, sizeof buf, "; %.0f outside the game's lists (the sea, effects, 2D; %.0f of them the "
                              "weather's quads)", double(count) / f, double(g_weather) / f);
            }
            parts += buf;
        }
        LOG("[draws] (10 s) %.0f draws a frame as the game issues them, over %llu frames%s", double(total) / f,
            (unsigned long long)g_frames, parts.c_str());
    }
    std::fill(std::begin(g_count), std::end(g_count), 0);
    g_weather = 0;
    g_frames = 0;
}

}  // namespace draw_census
