// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The VR aiming laser: vr_laser.h.
#include "vr_laser.h"

#include <algorithm>
#include <mutex>

namespace vr {
namespace {

std::mutex g_viewMu;
LaserView g_view, g_view2;
std::vector<uint8_t> g_pixels[2];  // [bgra]

// one premultiplied pixel: colour (0..1) at alpha a
void put(std::vector<uint8_t>& px, int x, int y, float r, float g, float b, float a, bool bgra) {
    a = std::clamp(a, 0.0f, 1.0f);
    uint8_t* p = &px[(size_t(y) * kLaserWidth + size_t(x)) * 4];
    const uint8_t R = uint8_t(std::lround(std::clamp(r * a, 0.0f, 1.0f) * 255.0f));
    const uint8_t G = uint8_t(std::lround(std::clamp(g * a, 0.0f, 1.0f) * 255.0f));
    const uint8_t B = uint8_t(std::lround(std::clamp(b * a, 0.0f, 1.0f) * 255.0f));
    p[0] = bgra ? B : R;
    p[1] = G;
    p[2] = bgra ? R : B;
    p[3] = uint8_t(std::lround(a * 255.0f));
}

// light: a colour added to what's behind (premultiplied: the colour above its alpha), `cover` how much it hides
void light(std::vector<uint8_t>& px, int x, int y, float r, float g, float b, float glow, float cover, bool bgra) {
    uint8_t* p = &px[(size_t(y) * kLaserWidth + size_t(x)) * 4];
    const uint8_t R = uint8_t(std::lround(std::clamp(r * glow, 0.0f, 1.0f) * 255.0f));
    const uint8_t G = uint8_t(std::lround(std::clamp(g * glow, 0.0f, 1.0f) * 255.0f));
    const uint8_t B = uint8_t(std::lround(std::clamp(b * glow, 0.0f, 1.0f) * 255.0f));
    p[0] = bgra ? B : R;
    p[1] = G;
    p[2] = bgra ? R : B;
    p[3] = uint8_t(std::lround(std::clamp(cover, 0.0f, 1.0f) * 255.0f));
}

void draw(std::vector<uint8_t>& px, bool bgra) {
    px.assign(size_t(kLaserWidth) * kLaserHeight * 4, 0);
    // the beam: red across its width, brightest along its middle, the same all along
    for (int y = 0; y < kLaserBeamRect.h; ++y)
        for (int x = 0; x < kLaserBeamRect.w; ++x) {
            const float u = (x + 0.5f) / float(kLaserBeamRect.w) * 2.0f - 1.0f;  // -1 .. 1 across
            const float a = std::exp(-u * u * 6.0f) * 0.9f;
            const float core = std::exp(-u * u * 40.0f);
            put(px, kLaserBeamRect.x + x, kLaserBeamRect.y + y, 1.0f, 0.15f + 0.6f * core, 0.1f + 0.5f * core, a, bgra);
        }
    // the dots: round, soft-edged; the valid one bright red with a white core, the invalid one smaller and dim
    auto dot = [&](const LaserRect& r, float radius, float coreRadius, float alpha) {
        for (int y = 0; y < r.h; ++y)
            for (int x = 0; x < r.w; ++x) {
                const float dx = x + 0.5f - r.w * 0.5f, dy = y + 0.5f - r.h * 0.5f;
                const float d = std::sqrt(dx * dx + dy * dy);
                const float a = std::clamp(radius - d, 0.0f, 1.0f) * alpha;
                if (a <= 0) continue;
                const float w = coreRadius > 0 ? std::clamp(coreRadius - d, 0.0f, 1.0f) : 0.0f;
                put(px, r.x + x, r.y + y, 1.0f, 0.1f + 0.9f * w, 0.1f + 0.9f * w, a, bgra);
            }
    };
    dot(kLaserValidRect, 15.0f, 6.0f, 1.0f);
    dot(kLaserInvalidRect, 9.0f, 0.0f, 0.55f);
    // the God Hands' ray: a shaft of magical light, soft blue (the owner's spec, 2026-11-25), see-through, soft at its
    // edges, with fine brighter streaks along it and a paler middle
    for (int y = 0; y < kGlowBeamRect.h; ++y)
        for (int x = 0; x < kGlowBeamRect.w; ++x) {
            const float u = (x + 0.5f) / float(kGlowBeamRect.w) * 2.0f - 1.0f;
            const float body = std::exp(-u * u * 2.2f);                       // the shaft: broad, fading to its edges
            const float core = std::exp(-u * u * 18.0f);                      // its brighter middle
            const float streaks = 0.5f + 0.5f * std::cos(u * 23.0f) * std::cos(u * 9.0f + 1.3f);  // fine light streaks
            // (light added to the picture, as a sunbeam is: bright, hiding little of what's behind)
            const float glow = std::clamp(body * (0.30f + 0.25f * streaks) + core * 0.45f, 0.0f, 1.0f);
            light(px, kGlowBeamRect.x + x, kGlowBeamRect.y + y, 0.30f + 0.55f * core, 0.62f + 0.33f * core, 1.0f, glow, glow * 0.15f, bgra);
        }
    auto glowDot = [&](const LaserRect& r, float radius, float alpha) {
        for (int y = 0; y < r.h; ++y)
            for (int x = 0; x < r.w; ++x) {
                const float dx = x + 0.5f - r.w * 0.5f, dy = y + 0.5f - r.h * 0.5f;
                const float d = std::sqrt(dx * dx + dy * dy) / radius;
                if (d >= 1.0f) continue;
                const float a = (1.0f - d) * (1.0f - d) * alpha;  // (a soft halo)
                const float core = std::exp(-d * d * 12.0f);
                put(px, r.x + x, r.y + y, 0.35f + 0.65f * core, 0.68f + 0.32f * core, 1.0f, a, bgra);
            }
    };
    glowDot(kGlowValidRect, 16.0f, 1.0f);
    glowDot(kGlowInvalidRect, 9.0f, 0.5f);
    // the halo: the sunbeam's light round a selected character (asked for, 2026-11-22: "the halo ... looks the same ray
    // cast style"): soft blue since 2026-11-25 (was warm white-gold), a glowing ring with fine rays of light out from it, clear in the middle (the
    // character seen through it)
    for (int y = 0; y < kGlowRingRect.h; ++y)
        for (int x = 0; x < kGlowRingRect.w; ++x) {
            const float dx = x + 0.5f - kGlowRingRect.w * 0.5f, dy = y + 0.5f - kGlowRingRect.h * 0.5f;
            const float d = std::sqrt(dx * dx + dy * dy) / 16.0f;  // 0 middle .. 1 edge
            if (d >= 1.0f) continue;
            const float ang = std::atan2(dy, dx);
            const float ring = std::exp(-(d - 0.62f) * (d - 0.62f) * 60.0f);                 // the glow round him
            const float rays = std::pow(0.5f + 0.5f * std::cos(ang * 12.0f), 6.0f) *         // rays of light outward
                               std::clamp((d - 0.55f) * 3.0f, 0.0f, 1.0f) * (1.0f - d);
            // (light: a soft aura added round him, no painted ring: "doesn't look like light", 2026-11-22)
            const float aura = std::exp(-(d - 0.6f) * (d - 0.6f) * 14.0f) * (1.0f - d * d);
            const float glow = std::clamp(aura * 0.55f + ring * 0.25f + rays * 0.35f, 0.0f, 1.0f);
            if (glow < 0.01f) continue;
            light(px, kGlowRingRect.x + x, kGlowRingRect.y + y, 0.30f + 0.50f * ring, 0.62f + 0.30f * ring, 1.0f, glow, glow * 0.1f, bgra);
        }
}

}  // namespace

void set_laser(const LaserView& v) {
    std::lock_guard<std::mutex> lock(g_viewMu);
    const uint64_t serial = g_view.serial + 1;
    g_view = v;
    g_view.serial = serial;
}
bool laser_view(LaserView& out) {
    std::lock_guard<std::mutex> lock(g_viewMu);
    if (!g_view.visible) return false;
    out = g_view;
    return true;
}
void set_laser2(const LaserView& v) {
    std::lock_guard<std::mutex> lock(g_viewMu);
    g_view2 = v;
}
bool laser2_view(LaserView& out) {
    std::lock_guard<std::mutex> lock(g_viewMu);
    if (!g_view2.visible) return false;
    out = g_view2;
    return true;
}
const std::vector<uint8_t>& laser_pixels(bool bgra) {
    auto& px = g_pixels[bgra ? 1 : 0];
    if (px.empty()) draw(px, bgra);
    return px;
}

}  // namespace vr
