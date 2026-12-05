// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The VR item wheel's picture (vr_item_wheel_draw.h). Drawn on the CPU: the game's own item icons (read from the
// player's 2D pack, item_icons::game_icons, on a worker thread the first time), the ring, the highlight, and the
// captions in a system font (stb_truetype, the copy bundled with Dear ImGui; the overlay's fonts). The picture is drawn
// whole only when the page or the inventory changes; the highlight's animation and the middle's text draw again only
// their own rectangles (the base under them kept: a whole picture takes milliseconds, a rectangle a fraction of one).
#include "vr_item_wheel_draw.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "mods/item_icons.h"
#include "runtime.h"
#include "vr_async_picture.h"
#include "vr_canvas.h"

namespace vr {
namespace {
using canvas::Canvas;
using canvas::Colour;
using canvas::text;
using canvas::text_width;
using canvas::wrap;

std::mutex g_viewMu;
WheelView g_view;

const char* button_name(int b) { return b == 0 ? "X" : b == 1 ? "Y" : b == 2 ? "R" : "?"; }

const Colour kGold{0.96f, 0.80f, 0.36f, 1.0f}, kWhite{1, 1, 1, 1}, kGrey{0.72f, 0.75f, 0.80f, 1.0f};
constexpr int kGrowSteps = 4;   // the highlight's animation drawn in this many steps (each one draws its item again)
constexpr int kFlashSteps = 3;  // and the choice's light
constexpr float kGlow = 9.0f;   // pixels: the soft gold glow around the chosen item

Colour mix(Colour a, Colour b, float t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}

// what is drawn where: the page's items and the middle's text (their own rectangles, drawn again on their own)
struct Layout {
    float mid = 0;
    WheelLayout ring;
    int n = 0;
    const WheelPageItems* page = nullptr;
    int pageIndex = 0, pageCount = 0;
};
struct Rect { int x0, y0, x1, y1; };
bool overlap(const Rect& a, const Rect& b) { return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1; }

Layout layout_of(const WheelView& v, int side) {
    Layout l;
    l.mid = float(side) * 0.5f;
    l.pageCount = int(v.pages.size());
    if (l.pageCount) {
        l.pageIndex = std::clamp(v.page, 0, l.pageCount - 1);
        l.page = &v.pages[l.pageIndex];
        l.n = int(l.page->entries.size());
    }
    l.ring = wheel_layout(float(side), l.n);
    return l;
}
void item_centre(const Layout& l, int i, float& x, float& y) {
    ring_position(i, l.n, l.ring.centres, x, y);
    x += l.mid, y += l.mid;
}
// an item's rectangle: its largest highlight, its glow and its button badge
Rect item_rect(const Layout& l, int i) {
    float x, y;
    item_centre(l, i, x, y);
    const float r = l.ring.icon * kWheelChosenScale;
    const float half = std::max(r + kGlow, r * 0.72f + 18.0f) + 4.0f;
    return {int(std::floor(x - half)), int(std::floor(y - half)), int(std::ceil(x + half)), int(std::ceil(y + half))};
}
// the middle's text: the free circle inside the icons
float centre_scale(const Layout& l) { return std::clamp(std::max(80.0f, l.ring.centres - l.ring.icon) / 190.0f, 0.55f, 1.0f); }
Rect centre_rect(const Layout& l) {
    const float inner = std::max(80.0f, l.ring.centres - l.ring.icon);
    const float half = std::max(inner, 125.0f * centre_scale(l)) + 4.0f;
    return {int(l.mid - half), int(l.mid - half), int(std::ceil(l.mid + half)), int(std::ceil(l.mid + half))};
}

// the parts that never change with the selection: the disc, the gold ring, the page's name (or "No items")
void draw_base(const WheelView& v, const Layout& l, Canvas& c) {
    c.disc(l.mid, l.mid, l.ring.ring + 2, {0.04f, 0.06f, 0.10f, 0.80f});
    c.ring(l.mid, l.mid, l.ring.ring, 5, {kGold.r, kGold.g, kGold.b, 0.85f});
    if (!l.page) {
        text(c, "No items", l.mid, l.mid, 40, kGrey);
        return;
    }
    (void)v;
    text(c, page_name(l.page->page), l.mid, (l.mid - l.ring.ring) * 0.5f, 34, kGold);
}
// one item at its highlight g (0..1: larger, warmer, a gold ring and glow) and the choice's light f (0..1)
void draw_item(const WheelView& v, const Layout& l, const std::vector<std::vector<uint8_t>>& icons, Canvas& c, int i,
               float g, float f) {
    const WheelEntry& e = l.page->entries[i];
    float x, y;
    item_centre(l, i, x, y);
    const float slot = l.ring.icon;
    const float r = slot * (1.0f + (kWheelChosenScale - 1.0f) * g);
    if (g > 0) {
        c.ring(x, y, r + kGlow * 0.5f, kGlow, {kGold.r, kGold.g, kGold.b, 0.30f * g});  // the glow
        if (f > 0) c.ring(x, y, r + kGlow * 0.5f, kGlow, {1, 1, 1, 0.6f * f});
    }
    Colour fill = mix(Colour{0.14f, 0.17f, 0.24f, 0.92f}, Colour{0.30f, 0.24f, 0.10f, 0.95f}, g);
    if (f > 0) fill = mix(fill, Colour{0.62f, 0.52f, 0.24f, 0.97f}, f);
    c.disc(x, y, r, fill);
    if (g > 0) c.ring(x, y, r, 5, {kGold.r, kGold.g, kGold.b, g});
    if (f > 0) c.ring(x, y, r, 5, {1, 1, 1, f});
    const int frame = e.item < v.icons.size() ? v.icons[e.item] : -1;
    const float fade = e.empty ? 0.4f : 1.0f;
    if (frame >= 0 && frame < int(icons.size()) && !icons[frame].empty()) {
        c.icon(icons[frame], item_icons::kIconSize, item_icons::kIconSize, x, y, r * 1.7f, fade);
    } else {  // no icon in the game's tables (the sails): the name in the circle
        const float h = std::max(16.0f, r * 0.36f);
        const std::vector<std::string> lines = wrap(item_name(e.item), r * 1.8f, h);
        float ty = y - 0.5f * h * float(lines.size() - 1);
        for (const std::string& line : lines) text(c, line, x, ty, h, {kWhite.r, kWhite.g, kWhite.b, fade}), ty += h;
    }
    if (e.button >= 0) {  // the button it is on now
        const float b = std::clamp(r * 0.28f, 12.0f, 18.0f);
        c.disc(x + r * 0.72f, y + r * 0.72f, b, {0.08f, 0.10f, 0.16f, 0.95f});
        text(c, button_name(e.button), x + r * 0.72f, y + r * 0.72f, b * 1.45f, kGold);
    }
}
// the middle: the chosen item's name, its count, what it needs and how to take it; with none chosen (by hand, the hand
// over no item) where to reach; and the page's number
void draw_centre(const WheelView& v, const Layout& l, Canvas& c) {
    if (!l.page || l.n == 0) return;
    const float k = centre_scale(l);
    const float inner = std::max(80.0f, l.ring.centres - l.ring.icon);
    const float mid = l.mid;
    float y;
    if (v.index >= 0 && v.index < l.n) {
        const WheelEntry& e = l.page->entries[v.index];
        const std::vector<std::string> lines = wrap(item_name(e.item), inner * 1.6f, 38 * k);
        y = mid - 60 * k - 22.0f * k * float(lines.size() - 1);
        for (const std::string& line : lines) {
            text(c, line, mid, y, 38 * k, kWhite);
            y += 44 * k;
        }
        char line[64] = "";
        if (e.count >= 0) std::snprintf(line, sizeof line, e.empty ? "x %d (empty)" : "x %d", e.count);
        if (*line) text(c, line, mid, y + 2, 30 * k, e.empty ? kGrey : kGold), y += 38 * k;
        if (!e.detail.empty()) text(c, e.detail, mid, y + 2, 24 * k, kGrey), y += 32 * k;
        y = std::max(y + 10 * k, mid + 40 * k);
        const char* how = v.byTrigger ? "Release Trigger to Equip"
                          : v.pointing ? "Let Go of Grip to Equip"
                                       : "Pull Hand Forward to Grab Item";
        text(c, how, mid, y, 24 * k, kGrey);
    } else {
        text(c, "Reach for an Item", mid, mid - 30 * k, 34 * k, kWhite);
        y = mid + 40 * k;
        text(c, v.byTrigger ? "Release Here to Cancel" : "Let Go Here to Cancel", mid, y, 24 * k, kGrey);
    }
    if (l.pageCount > 1) {
        char pageLine[64];
        std::snprintf(pageLine, sizeof pageLine, "Page %d/%d", l.pageIndex + 1, l.pageCount);
        text(c, pageLine, mid, y + 34 * k, 26 * k, kGold);
    }
}

// an item's drawn state: its highlight's step and its light's step
int item_state(const WheelView& v, int i) {
    const float g = i < int(v.grow.size()) ? std::clamp(v.grow[i], 0.0f, 1.0f) : (i == v.index ? 1.0f : 0.0f);
    const int f = i == v.index ? int(std::lround(std::clamp(v.flash, 0.0f, 1.0f) * kFlashSteps)) : 0;
    return int(std::lround(g * kGrowSteps)) + (kGrowSteps + 1) * f;
}
int centre_state(const WheelView& v) { return (v.index + 2) * 4 + (v.pointing ? 2 : 0) + (v.byTrigger ? 1 : 0); }

struct Drawn {
    std::unique_ptr<Canvas> base, cur;  // without the items and the middle's text; everything
    std::vector<int> items;             // item_state as drawn
    int centre = -1;
    uint64_t version = ~0ull;
    bool bgra = false;
    int icons = -1;
    std::vector<uint8_t> pixels;
};
Drawn g_drawn;

// the rectangle `r` drawn again: the base there, then every item and the middle's text that reach into it
void redraw(const WheelView& v, const Layout& l, const std::vector<std::vector<uint8_t>>& icons, const Rect& r) {
    Canvas& c = *g_drawn.cur;
    const Canvas& b = *g_drawn.base;
    const int x0 = std::max(r.x0, 0), y0 = std::max(r.y0, 0), x1 = std::min(r.x1, c.w), y1 = std::min(r.y1, c.h);
    if (x0 >= x1 || y0 >= y1) return;
    for (int y = y0; y < y1; ++y)
        std::copy_n(&b.px[(size_t(y) * b.w + x0) * 4], size_t(x1 - x0) * 4, &c.px[(size_t(y) * c.w + x0) * 4]);
    c.clip(x0, y0, x1, y1);
    for (int i = 0; i < l.n; ++i) {
        if (!overlap(item_rect(l, i), r)) continue;
        const int s = g_drawn.items[i];
        draw_item(v, l, icons, c, i, float(s % (kGrowSteps + 1)) / kGrowSteps, float(s / (kGrowSteps + 1)) / kFlashSteps);
    }
    if (overlap(centre_rect(l), r)) draw_centre(v, l, c);
    c.unclip();
}

void draw(const WheelView& v, const std::vector<std::vector<uint8_t>>& icons, bool full) {
    const int side = int(kWheelPixels);
    const Layout l = layout_of(v, side);
    if (full || !g_drawn.base || int(g_drawn.items.size()) != l.n) {
        g_drawn.base = std::make_unique<Canvas>(side);
        draw_base(v, l, *g_drawn.base);
        g_drawn.cur = std::make_unique<Canvas>(*g_drawn.base);
        g_drawn.items.assign(size_t(l.n), 0);
        for (int i = 0; i < l.n; ++i) g_drawn.items[i] = item_state(v, i);
        g_drawn.centre = centre_state(v);
        if (l.page) {
            redraw(v, l, icons, {0, 0, side, side});
        }
        canvas::to_pixels(*g_drawn.cur, g_drawn.bgra, g_drawn.pixels);
        return;
    }
    std::vector<Rect> dirty;
    for (int i = 0; i < l.n; ++i) {
        const int s = item_state(v, i);
        if (s == g_drawn.items[i]) continue;
        g_drawn.items[i] = s;
        dirty.push_back(item_rect(l, i));
    }
    const int cs = centre_state(v);
    if (cs != g_drawn.centre) {
        g_drawn.centre = cs;
        dirty.push_back(centre_rect(l));
    }
    for (const Rect& r : dirty) {
        redraw(v, l, icons, r);
        canvas::to_pixels(*g_drawn.cur, g_drawn.bgra, g_drawn.pixels, r.x0, r.y0, r.x1, r.y1);
    }
}

}  // namespace

void set_wheel_view(const WheelView& v) {
    std::lock_guard<std::mutex> lock(g_viewMu);
    g_view = v;
}
bool wheel_view(WheelView& out) {
    std::lock_guard<std::mutex> lock(g_viewMu);
    if (!g_view.visible) return false;
    out = g_view;
    return true;
}

namespace {
struct Want {
    WheelView v;
    bool bgra = false;
};
// (the picture's thread only: g_drawn is its own)
const std::vector<uint8_t>& draw_wheel(const Want& w) {
    const WheelView& v = w.v;
    const bool bgra = w.bgra;
    const int iconState = canvas::with_icons(nullptr, nullptr);
    const bool full = v.version != g_drawn.version || bgra != g_drawn.bgra || iconState != g_drawn.icons ||
                      g_drawn.pixels.empty();
    g_drawn.version = v.version;
    g_drawn.bgra = bgra;
    g_drawn.icons = iconState;
    struct Ctx { const WheelView* v; bool full; } ctx{&v, full};
    canvas::with_icons([](const std::vector<std::vector<uint8_t>>& icons, void* p) {
        auto* x = static_cast<Ctx*>(p);
        draw(*x->v, icons, x->full);
    }, &ctx);
    return g_drawn.pixels;
}
// the same picture (its place and size do not change it)
bool same_picture(const WheelView& a, const WheelView& b) {
    return a.version == b.version && a.page == b.page && a.index == b.index && a.grow == b.grow && a.flash == b.flash &&
           a.pointing == b.pointing && a.byTrigger == b.byTrigger && a.button == b.button;
}
}  // namespace

// (render thread) the last finished picture; another asked for when it would differ (vr_async_picture.h). Just opened (not
// asked for in the last 0.1 s) the old contents are not shown: nothing (empty) until the wheel's own are drawn
const std::vector<uint8_t>& wheel_pixels(const WheelView& v, bool bgra) {
    using clock = std::chrono::steady_clock;
    static auto* picture = new AsyncPicture<Want>(draw_wheel);
    static const std::vector<uint8_t> none;
    static Want asked;
    static bool any = false, opening = true;
    static int icons = -1;
    static clock::time_point askedAt{}, lastCall{};
    const auto now = clock::now();
    if (now - lastCall > std::chrono::milliseconds(100)) opening = true;
    lastCall = now;
    const int iconState = canvas::icon_state();
    // (again every 5 s too: the icons not there yet are asked for by a drawing)
    if (!any || bgra != asked.bgra || iconState != icons || !same_picture(v, asked.v) || now - askedAt > std::chrono::seconds(5)) {
        asked = {v, bgra};
        any = true;
        icons = iconState;
        askedAt = now;
        picture->want(asked);
    }
    const std::vector<uint8_t>& p = picture->picture();
    const Want& f = picture->shown_for();
    if (p.empty() || f.bgra != bgra) return none;
    if (opening && f.v.version != v.version) return none;
    opening = false;
    return p;
}

}  // namespace vr
