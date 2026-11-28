// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The handheld GamePad's face, painted (docs/VR_HANDHELD_GAMEPAD.md "Its look"): after the owner's mockups
// (examples/gamepad.webp, 2026-11-21; its update examples/TT_2.0.webp, 2026-11-23, "Tingle Tuner v.2.0", with fewer
// gears): dark wooden planks framed in brass trim with rivets and corner caps, the screen's dark band and brass bezel, a
// Triforce above it, the plaque, the D-pad's well and a speaker on the left, three brass gears, the X Y A B buttons and
// START / SELECT with their labels on the right. (The gears below the speaker and below the screen went with v.2.0.) Painted once on
// the CPU from shapes, in sRGB; the alpha channel marks brass (its shine, in the shader). The plaque holds Tingle's
// portrait (the project's own art, compiled in: vr_handheld_portrait.h) over the device's name. Header only, so the offline render tool (runtime/tools/handheld_render.cpp) paints
// the same face; text through a callback (the game's: vr::canvas::text; the tool's: its own stb_truetype)
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "vr_canvas.h"
#include "vr_handheld.h"
#include "vr_handheld_portrait.h"

namespace vr::handheld {

// text: one line centred on cx, its middle at cy, `height` pixels tall
using SkinText = void (*)(canvas::Canvas& c, const char* s, float cx, float cy, float height, canvas::Colour col);

// the picture's width in the game (5.6 pixels a millimetre at scale 1: finer than the headset shows it at arm's length)
constexpr int kSkinWidth = 1536;

// (optional) a picture for the whole plaque (handheld/plaque.png next to the executable): straight RGBA, rows top-down.
// Drawn in the plaque's place, its edges blended into the wood, in place of the painted plaque and its portrait
struct PlaqueImage {
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;
};
constexpr float kPlaqueImageWidth = 0.040f, kPlaqueImageY = 0.0445f, kPlaqueImageMaxHeight = 0.0440f;

struct Skin {
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;  // rows top-down: sRGB, alpha the brass mask
};

namespace skin_detail {
inline float hash2(int x, int y) {
    uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return float(h ^ (h >> 16)) / 4294967295.0f;
}
inline float vnoise(float x, float y) {
    const int xi = int(std::floor(x)), yi = int(std::floor(y));
    const float fx = x - float(xi), fy = y - float(yi);
    const float sx = fx * fx * (3 - 2 * fx), sy = fy * fy * (3 - 2 * fy);
    const float a = hash2(xi, yi), b = hash2(xi + 1, yi), c = hash2(xi, yi + 1), d = hash2(xi + 1, yi + 1);
    return (a + (b - a) * sx) + ((c + (d - c) * sx) - (a + (b - a) * sx)) * sy;
}
inline float fbm(float x, float y) { return 0.55f * vnoise(x, y) + 0.3f * vnoise(x * 2.1f, y * 2.1f) + 0.15f * vnoise(x * 4.3f, y * 4.3f); }
struct Col { float r, g, b; };
inline Col mix(Col a, Col b, float t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t}; }
inline Col rgb(int r, int g, int b) { return {float(r) / 255.0f, float(g) / 255.0f, float(b) / 255.0f}; }
// signed distances (negative inside), in the same units as the arguments
inline float sd_rrect(float x, float y, float cx, float cy, float hx, float hy, float r) {
    const float qx = std::fabs(x - cx) - (hx - r), qy = std::fabs(y - cy) - (hy - r);
    return std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - r;
}
inline float sd_circle(float x, float y, float cx, float cy, float r) { return std::hypot(x - cx, y - cy) - r; }
// a triangle (counter-clockwise or not): distance to its edges, negative inside
inline float sd_tri(float x, float y, const float* p) {
    float d = 1e9f, s = 1.0f;
    for (int i = 0; i < 3; ++i) {
        const float ax = p[2 * i], ay = p[2 * i + 1], bx = p[2 * ((i + 1) % 3)], by = p[2 * ((i + 1) % 3) + 1];
        const float ex = bx - ax, ey = by - ay, wx = x - ax, wy = y - ay;
        const float t = std::clamp((wx * ex + wy * ey) / (ex * ex + ey * ey), 0.0f, 1.0f);
        d = std::min(d, std::hypot(wx - ex * t, wy - ey * t));
    }
    // inside when on the same side of all three edges
    float c0 = 0;
    bool pos = true, neg = true;
    for (int i = 0; i < 3; ++i) {
        const float ax = p[2 * i], ay = p[2 * i + 1], bx = p[2 * ((i + 1) % 3)], by = p[2 * ((i + 1) % 3) + 1];
        c0 = (bx - ax) * (y - ay) - (by - ay) * (x - ax);
        pos &= c0 >= 0, neg &= c0 <= 0;
    }
    if (pos || neg) s = -1.0f;
    return s * d;
}
// a gear: teeth round a rim (r the tips' radius), a hub hole and four spoke openings
inline float sd_gear(float x, float y, float cx, float cy, float r, int teeth) {
    const float dx = x - cx, dy = y - cy, rr = std::hypot(dx, dy), a = std::atan2(dy, dx);
    const float k = 0.5f + 0.5f * std::cos(a * float(teeth));
    const float tooth = std::clamp((k - 0.35f) * 4.0f, 0.0f, 1.0f);       // (flat-topped teeth)
    const float outer = r * (0.80f + 0.20f * tooth);
    return rr - outer;
}
}  // namespace skin_detail

// the face's picture, `width` pixels across (its height in the slab's proportion)
inline Skin paint_skin(int width, SkinText text, const DeviceSize& d = DeviceSize{}, const FaceLayout& f = FaceLayout{},
                       const PlaqueImage* plaque = nullptr) {
    using namespace skin_detail;
    Skin out;
    const float W = d.width, H = d.height, k = float(width) / W;  // pixels per metre
    const int height = int(std::lround(H * k));
    out.width = width, out.height = height;
    canvas::Canvas c(width, height);
    std::vector<float> metal(size_t(width) * height, 0.0f);
    // device metres to pixels (x right, y up from the screen's centre; pixels from the top left)
    auto px = [&](float x) { return (x + W * 0.5f) * k; };
    auto py = [&](float y) { return (H * 0.5f - y) * k; };
    // fill a shape: sd(x, y) in pixels (negative inside), coloured by col(x, y) at each pixel (pixel coordinates)
    auto fill = [&](float x0, float y0, float x1, float y1, auto sd, auto col, float brass) {
        const int ix0 = std::max(0, int(std::floor(x0)) - 1), iy0 = std::max(0, int(std::floor(y0)) - 1);
        const int ix1 = std::min(width - 1, int(std::ceil(x1)) + 1), iy1 = std::min(height - 1, int(std::ceil(y1)) + 1);
        for (int y = iy0; y <= iy1; ++y)
            for (int x = ix0; x <= ix1; ++x) {
                const float fx = float(x) + 0.5f, fy = float(y) + 0.5f;
                const float dd = sd(fx, fy);
                const float cov = std::clamp(0.5f - dd, 0.0f, 1.0f);
                if (cov <= 0) continue;
                const Col cc = col(fx, fy, dd);
                c.blend(x, y, {cc.r, cc.g, cc.b, 1.0f}, cov);
                float& m = metal[size_t(y) * width + x];
                m = m * (1 - cov) + brass * cov;
            }
    };
    // brass: lit from the top left, darker at its edges, a faint grain
    auto brass = [&](float cy0, float cy1) {
        return [=](float fx, float fy, float dd) {
            const float t = std::clamp((fy - cy0) / std::max(1.0f, cy1 - cy0), 0.0f, 1.0f);
            Col col = mix(rgb(246, 210, 118), rgb(158, 110, 38), t);
            const float edge = std::clamp(-dd / (0.0009f * k), 0.0f, 1.0f);
            col = mix(rgb(96, 66, 26), col, 0.35f + 0.65f * edge);
            const float n = vnoise(fx * 0.35f, fy * 0.06f) - 0.5f;
            return Col{col.r + n * 0.05f, col.g + n * 0.045f, col.b + n * 0.03f};
        };
    };
    auto solid = [](Col col) { return [=](float, float, float) { return col; }; };
    auto shaded = [&](Col top, Col bottom, float cy0, float cy1) {
        return [=](float, float fy, float) { return mix(top, bottom, std::clamp((fy - cy0) / std::max(1.0f, cy1 - cy0), 0.0f, 1.0f)); };
    };
    auto rivet = [&](float x, float y, float r) {
        const float cx = px(x), cy = py(y), rp = r * k;
        fill(cx - rp, cy - rp, cx + rp, cy + rp, [=](float a, float b) { return sd_circle(a, b, cx, cy, rp); },
             [=](float a, float b, float) {
                 const float l = std::clamp(1.0f - std::hypot(a - (cx - rp * 0.35f), b - (cy - rp * 0.35f)) / (rp * 1.3f), 0.0f, 1.0f);
                 return mix(rgb(110, 78, 32), rgb(250, 222, 150), l);
             }, 1.0f);
    };
    auto gear = [&](float x, float y, float r, int teeth) {
        const float cx = px(x), cy = py(y), rp = r * k;
        fill(cx - rp, cy - rp, cx + rp, cy + rp, [=](float a, float b) { return sd_gear(a, b, cx, cy, rp, teeth); }, brass(cy - rp, cy + rp), 1.0f);
        // the hub and the spoke openings: dark wood showing through
        const float hub = rp * 0.22f;
        fill(cx - hub, cy - hub, cx + hub, cy + hub, [=](float a, float b) { return sd_circle(a, b, cx, cy, hub); },
             solid(rgb(30, 20, 13)), 0.0f);
        for (int i = 0; i < 4; ++i) {
            const float ang = float(i) * kPi * 0.5f + kPi * 0.25f;
            const float ox = cx + std::cos(ang) * rp * 0.48f, oy = cy + std::sin(ang) * rp * 0.48f, hr = rp * 0.15f;
            fill(ox - hr, oy - hr, ox + hr, oy + hr, [=](float a, float b) { return sd_circle(a, b, ox, oy, hr); },
                 solid(rgb(36, 24, 15)), 0.0f);
        }
        rivet(x, y, r * 0.12f);
    };
    // ---- the wood: horizontal planks, each its own tone, grain along it, dark seams and butt joints
    {
        const int planks = 5;
        for (int y = 0; y < height; ++y) {
            const float fy = float(y) / float(height) * float(planks);
            const int plank = std::min(planks - 1, int(fy));
            const float inPlank = fy - float(plank);
            const float tone = hash2(plank, 7) * 0.5f;
            const float joint = 0.25f + 0.5f * hash2(plank, 11);  // (a butt joint across the plank)
            for (int x = 0; x < width; ++x) {
                const float fx = float(x) / float(width);
                const float g = fbm(fx * 6.0f + float(plank) * 13.1f, float(y) * 0.045f);
                const float streak = std::pow(std::fabs(std::sin((float(y) * 0.11f + g * 9.0f))), 6.0f);
                Col col = mix(rgb(66, 42, 26), rgb(86, 56, 34), tone);
                col = mix(col, rgb(38, 23, 14), 0.70f * streak);
                col = mix(col, rgb(112, 74, 44), 0.35f * std::max(0.0f, g - 0.52f) * 3.0f);
                // fine grain lines
                const float fine = vnoise(fx * 900.0f, float(y) * 0.9f + g * 30.0f);
                col = mix(col, rgb(44, 28, 17), 0.25f * std::max(0.0f, fine - 0.6f) * 2.5f);
                // the seams between planks (top and bottom of each), and the joint
                const float seam = std::min(inPlank, 1.0f - inPlank) * float(height) / float(planks);
                if (seam < 1.6f) col = mix(rgb(26, 16, 10), col, std::clamp(seam / 1.6f, 0.0f, 1.0f));
                if (std::fabs(fx - joint) * float(width) < 1.2f) col = mix(col, rgb(30, 19, 12), 0.8f);
                float* p = &c.px[(size_t(y) * width + x) * 4];
                p[0] = col.r, p[1] = col.g, p[2] = col.b, p[3] = 1.0f;
            }
        }
    }
    // ---- the brass trim round the face's edge, and the corner caps with their rivets
    {
        const float hx = W * 0.5f * k, hy = H * 0.5f * k, cx = width * 0.5f, cy = height * 0.5f, r = d.corner * k, t = f.trim * k;
        fill(0, 0, float(width), float(height),
             [=](float a, float b) { const float s = sd_rrect(a, b, cx, cy, hx, hy, r); return std::max(s, -(s + t)); },
             brass(0, float(height)), 1.0f);
        const float cap = 0.022f, capW = 0.0075f;
        for (int sx : {-1, 1})
            for (int sy : {-1, 1}) {
                const float ex = float(sx) * (W * 0.5f - capW * 0.5f - 0.0006f), ey = float(sy) * (H * 0.5f - capW * 0.5f - 0.0006f);
                const float ax = float(sx) * (W * 0.5f - cap * 0.5f), ay = float(sy) * (H * 0.5f - cap * 0.5f);
                // an L: one bar along the side, one along the top or bottom, joined at the corner
                fill(px(std::min(ex, ax) - cap), py(std::max(ey, ay) + cap), px(std::max(ex, ax) + cap), py(std::min(ey, ay) - cap),
                     [=](float a, float b) {
                         const float v = sd_rrect(a, b, px(ex), py(ay), capW * 0.5f * k, cap * 0.5f * k, 0.0015f * k);
                         const float h = sd_rrect(a, b, px(ax), py(ey), cap * 0.5f * k, capW * 0.5f * k, 0.0015f * k);
                         return std::min(v, h);
                     },
                     brass(py(ey) - capW * k, py(ey) + capW * k), 1.0f);
                rivet(ex, ay + float(sy) * (cap * 0.25f), 0.0011f);
                rivet(ax + float(sx) * (cap * 0.25f) * -1.0f + float(sx) * cap * 0.5f, ey, 0.0011f);
            }
        // rivets along the top and bottom edges, between the caps
        for (int i = 1; i <= 6; ++i) {
            const float x = -W * 0.5f + 0.025f + float(i) * (W - 0.05f) / 7.0f;
            if (std::fabs(x) < 0.02f) continue;  // (the Triforce there)
            rivet(x, H * 0.5f - f.trim - 0.0026f, 0.0009f);
            rivet(x, -H * 0.5f + f.trim + 0.0026f, 0.0009f);
        }
    }
    // ---- the screen's dark band and the brass bezel (the bars stand on it: build_mesh), its corner brackets and rivets
    {
        const float sx = d.screenWidth * 0.5f + f.border, sy = d.screenHeight * 0.5f + f.border;
        const float bx = bezel_half_width(d, f), by = bezel_half_height(d, f);
        fill(px(-sx), py(sy), px(sx), py(-sy), [=](float a, float b) { return sd_rrect(a, b, px(0), py(0), sx * k, sy * k, 0.0025f * k); },
             shaded(rgb(14, 11, 9), rgb(30, 24, 19), py(sy), py(-sy)), 0.0f);
        fill(px(-bx), py(by), px(bx), py(-by),
             [=](float a, float b) {
                 const float o = sd_rrect(a, b, px(0), py(0), bx * k, by * k, 0.003f * k);
                 const float i = sd_rrect(a, b, px(0), py(0), sx * k, sy * k, 0.0025f * k);
                 return std::max(o, -i);
             },
             brass(py(by), py(-by)), 1.0f);
        for (int ix : {-1, 1})
            for (int iy : {-1, 1}) rivet(float(ix) * (bx - f.bezel * 0.5f), float(iy) * (by - f.bezel * 0.5f), 0.0013f);
    }
    // ---- the Triforce above the screen
    {
        const float s = f.triforceSize, cx = 0, cy = f.triforceY;
        const float h = s * 0.866f;
        const float tris[3][6] = {
            {cx - s * 0.25f, cy, cx + s * 0.25f, cy, cx, cy + h * 0.5f},                      // top
            {cx - s * 0.5f, cy - h * 0.5f, cx, cy - h * 0.5f, cx - s * 0.25f, cy},           // bottom left
            {cx, cy - h * 0.5f, cx + s * 0.5f, cy - h * 0.5f, cx + s * 0.25f, cy}};          // bottom right
        for (const auto& t : tris) {
            float q[6];
            for (int i = 0; i < 3; ++i) q[2 * i] = px(t[2 * i]), q[2 * i + 1] = py(t[2 * i + 1]);
            const float x0 = std::min({q[0], q[2], q[4]}), x1 = std::max({q[0], q[2], q[4]});
            const float y0 = std::min({q[1], q[3], q[5]}), y1 = std::max({q[1], q[3], q[5]});
            fill(x0, y0, x1, y1, [=](float a, float b) { return sd_tri(a, b, q) + 0.6f; }, solid(rgb(70, 46, 14)), 0.4f);  // (its outline)
            fill(x0, y0, x1, y1, [=](float a, float b) { return sd_tri(a, b, q) + 1.8f; }, brass(y0, y1), 1.0f);
        }
    }
    // ---- the left column: the plaque, the D-pad's well, the speaker
    {
        const float x = -f.columnX;
        const bool ownPlaque = plaque && plaque->width > 0 && plaque->height > 0 &&
                               plaque->rgba.size() >= size_t(plaque->width) * plaque->height * 4;
        if (ownPlaque) {
            // the owner's picture, fitted in the plaque's place, its outer tenth faded into the wood
            const float pw = kPlaqueImageWidth, ph = std::min(kPlaqueImageMaxHeight, pw * float(plaque->height) / float(plaque->width));
            const float x0 = px(x - pw * 0.5f), x1 = px(x + pw * 0.5f), y0 = py(kPlaqueImageY + ph * 0.5f), y1 = py(kPlaqueImageY - ph * 0.5f);
            for (int yy = std::max(0, int(y0)); yy < std::min(height, int(std::ceil(y1))); ++yy)
                for (int xx = std::max(0, int(x0)); xx < std::min(width, int(std::ceil(x1))); ++xx) {
                    const float u = (float(xx) + 0.5f - x0) / (x1 - x0), v = (float(yy) + 0.5f - y0) / (y1 - y0);
                    if (u < 0 || u > 1 || v < 0 || v > 1) continue;
                    const float edge = std::min({u, 1 - u, v, 1 - v});
                    const float fade = std::clamp(edge / 0.10f, 0.0f, 1.0f);
                    const float sx = u * float(plaque->width) - 0.5f, sy = v * float(plaque->height) - 0.5f;
                    const int ix = std::clamp(int(std::floor(sx)), 0, plaque->width - 1), iy = std::clamp(int(std::floor(sy)), 0, plaque->height - 1);
                    const int jx = std::min(ix + 1, plaque->width - 1), jy = std::min(iy + 1, plaque->height - 1);
                    const float fx = std::clamp(sx - float(ix), 0.0f, 1.0f), fy = std::clamp(sy - float(iy), 0.0f, 1.0f);
                    float col[4];
                    for (int ch = 0; ch < 4; ++ch) {
                        auto t = [&](int a, int b) { return float(plaque->rgba[(size_t(b) * plaque->width + a) * 4 + ch]) / 255.0f; };
                        col[ch] = (t(ix, iy) * (1 - fx) + t(jx, iy) * fx) * (1 - fy) + (t(ix, jy) * (1 - fx) + t(jx, jy) * fx) * fy;
                    }
                    c.blend(xx, yy, {col[0], col[1], col[2], 1.0f}, col[3] * fade * fade * (3 - 2 * fade));
                    float& m = metal[size_t(yy) * width + xx];
                    m *= 1.0f - fade;  // (its own brass is in the picture: no extra shine)
                }
        }
        // the plaque: a brass frame, a dark panel, Tingle's portrait and the device's name below it
        const float hx = f.plaqueWidth * 0.5f, hy = f.plaqueHeight * 0.5f, y = f.plaqueY;
        if (!ownPlaque) {
        fill(px(x - hx), py(y + hy), px(x + hx), py(y - hy), [=](float a, float b) { return sd_rrect(a, b, px(x), py(y), hx * k, hy * k, 0.003f * k); },
             brass(py(y + hy), py(y - hy)), 1.0f);
        const float in = 0.0016f;
        fill(px(x - hx), py(y + hy), px(x + hx), py(y - hy),
             [=](float a, float b) { return sd_rrect(a, b, px(x), py(y), (hx - in) * k, (hy - in) * k, 0.0022f * k); },
             shaded(rgb(48, 32, 20), rgb(28, 18, 11), py(y + hy), py(y - hy)), 0.0f);
        {  // the portrait (its edge already faded out): bilinear, over the panel; not brass
            const int n = kPortraitSize;
            const float side = 0.0230f, pcx = px(x), pcy = py(y + hy * 0.36f), half = side * 0.5f * k;
            for (int yy = std::max(0, int(pcy - half)); yy < std::min(height, int(std::ceil(pcy + half))); ++yy)
                for (int xx = std::max(0, int(pcx - half)); xx < std::min(width, int(std::ceil(pcx + half))); ++xx) {
                    const float u = (float(xx) + 0.5f - (pcx - half)) / (2 * half), v = (float(yy) + 0.5f - (pcy - half)) / (2 * half);
                    if (u < 0 || u > 1 || v < 0 || v > 1) continue;
                    const float sx = u * float(n) - 0.5f, sy = v * float(n) - 0.5f;
                    const int ix = std::clamp(int(std::floor(sx)), 0, n - 1), iy = std::clamp(int(std::floor(sy)), 0, n - 1);
                    const int jx = std::min(ix + 1, n - 1), jy = std::min(iy + 1, n - 1);
                    const float fx = std::clamp(sx - float(ix), 0.0f, 1.0f), fy = std::clamp(sy - float(iy), 0.0f, 1.0f);
                    float col[4];
                    for (int ch = 0; ch < 4; ++ch) {
                        auto t = [&](int a, int b) { return float(kPortraitRGBA[(size_t(b) * n + a) * 4 + ch]) / 255.0f; };
                        col[ch] = (t(ix, iy) * (1 - fx) + t(jx, iy) * fx) * (1 - fy) + (t(ix, jy) * (1 - fx) + t(jx, jy) * fx) * fy;
                    }
                    c.blend(xx, yy, {col[0], col[1], col[2], 1.0f}, col[3]);
                    metal[size_t(yy) * width + xx] *= 1.0f - col[3];
                }
        }
        if (text) {
            text(c, "TINGLE", px(x), py(y - hy * 0.28f), 0.0068f * k, {0.93f, 0.85f, 0.62f, 1.0f});
            text(c, "TUNER v.2.0", px(x), py(y - hy * 0.68f), 0.0050f * k, {0.93f, 0.85f, 0.62f, 1.0f});
        }
        }  // (the painted plaque)
        // the D-pad's well (the D-pad stands in it: build_mesh), with a thin brass ring; the pad's top painted
        const float dy = f.dpadY, wr = f.dpadSize * 0.5f + 0.0034f;
        fill(px(x) - wr * k, py(dy) - wr * k, px(x) + wr * k, py(dy) + wr * k, [=](float a, float b) { return sd_circle(a, b, px(x), py(dy), wr * k); },
             brass(py(dy) - wr * k, py(dy) + wr * k), 1.0f);
        fill(px(x) - wr * k, py(dy) - wr * k, px(x) + wr * k, py(dy) + wr * k,
             [=](float a, float b) { return sd_circle(a, b, px(x), py(dy), (wr - 0.0011f) * k); }, solid(rgb(22, 15, 10)), 0.0f);
        const float L = f.dpadSize * 0.5f, A = f.dpadArm * 0.5f;
        auto cross = [=](float a, float b) {
            return std::min(sd_rrect(a, b, px(x), py(dy), L * k, A * k, A * 0.25f * k), sd_rrect(a, b, px(x), py(dy), A * k, L * k, A * 0.25f * k));
        };
        fill(px(x - L), py(dy + L), px(x + L), py(dy - L), cross, shaded(rgb(58, 58, 62), rgb(30, 30, 34), py(dy + L), py(dy - L)), 0.0f);
        // its arrows and the centre's dimple
        for (int i = 0; i < 4; ++i) {
            const float ang = float(i) * kPi * 0.5f, r0 = L * 0.62f, s = A * 0.42f;
            const float ax = x + std::cos(ang) * r0, ay = dy + std::sin(ang) * r0;
            const float tip[6] = {px(ax + std::cos(ang) * s), py(ay + std::sin(ang) * s),
                                  px(ax + std::cos(ang + 2.1f) * s * 0.8f), py(ay + std::sin(ang + 2.1f) * s * 0.8f),
                                  px(ax + std::cos(ang - 2.1f) * s * 0.8f), py(ay + std::sin(ang - 2.1f) * s * 0.8f)};
            const float x0 = std::min({tip[0], tip[2], tip[4]}), x1 = std::max({tip[0], tip[2], tip[4]});
            const float y0 = std::min({tip[1], tip[3], tip[5]}), y1 = std::max({tip[1], tip[3], tip[5]});
            fill(x0, y0, x1, y1, [=](float a, float b) { return sd_tri(a, b, tip); }, solid(rgb(92, 92, 98)), 0.0f);
        }
        fill(px(x) - A * 0.4f * k, py(dy) - A * 0.4f * k, px(x) + A * 0.4f * k, py(dy) + A * 0.4f * k,
             [=](float a, float b) { return sd_circle(a, b, px(x), py(dy), A * 0.38f * k); }, solid(rgb(24, 24, 27)), 0.0f);
        // the speaker: a brass ring, a dark grille, holes on a hexagonal grid
        const float sy = f.speakerY, sr = f.speakerRadius;
        fill(px(x - sr), py(sy + sr), px(x + sr), py(sy - sr), [=](float a, float b) { return sd_circle(a, b, px(x), py(sy), sr * k); },
             brass(py(sy + sr), py(sy - sr)), 1.0f);
        fill(px(x - sr), py(sy + sr), px(x + sr), py(sy - sr), [=](float a, float b) { return sd_circle(a, b, px(x), py(sy), (sr - 0.0013f) * k); },
             solid(rgb(52, 40, 30)), 0.0f);
        const float hole = 0.00068f, pitch = 0.0019f;
        for (int row = -6; row <= 6; ++row)
            for (int col = -6; col <= 6; ++col) {
                const float hx2 = x + (float(col) + (row & 1 ? 0.5f : 0.0f)) * pitch, hy2 = sy + float(row) * pitch * 0.866f;
                if (std::hypot(hx2 - x, hy2 - sy) > sr - 0.0025f) continue;
                fill(px(hx2) - hole * k, py(hy2) - hole * k, px(hx2) + hole * k, py(hy2) + hole * k,
                     [=](float a, float b) { return sd_circle(a, b, px(hx2), py(hy2), hole * k); }, solid(rgb(6, 4, 3)), 0.0f);
            }
    }
    // ---- the right column: gears at the top, the X Y A B buttons' wells and tops, START and SELECT with labels
    {
        gear(0.1110f, 0.0560f, 0.0105f, 14);
        gear(0.1285f, 0.0420f, 0.0066f, 10);
        gear(0.0965f, 0.0405f, 0.0048f, 8);
        const float bxc = f.columnX, byc = f.buttonsY, sp = f.buttonSpacing, br = f.buttonRadius;
        const float pos[4][2] = {{bxc, byc + sp}, {bxc - sp, byc}, {bxc + sp, byc}, {bxc, byc - sp}};
        const char* const names[4] = {"X", "Y", "A", "B"};
        for (int i = 0; i < 4; ++i) {
            const float x = pos[i][0], y = pos[i][1], ring = br + 0.0012f;
            fill(px(x - ring), py(y + ring), px(x + ring), py(y - ring), [=](float a, float b) { return sd_circle(a, b, px(x), py(y), ring * k); },
                 brass(py(y + ring), py(y - ring)), 1.0f);
            fill(px(x - br), py(y + br), px(x + br), py(y - br), [=](float a, float b) { return sd_circle(a, b, px(x), py(y), br * k); },
                 shaded(rgb(70, 70, 76), rgb(34, 34, 38), py(y + br), py(y - br)), 0.0f);
            if (text) text(c, names[i], px(x), py(y), 0.0056f * k, {0.88f, 0.86f, 0.80f, 1.0f});
        }
        const char* const labels[2] = {"START", "SELECT"};
        const float ys[2] = {f.startY, f.selectY};
        for (int i = 0; i < 2; ++i) {
            const float x = f.startX, y = ys[i], r = f.smallRadius, ring = r + 0.0010f;
            fill(px(x - ring), py(y + ring), px(x + ring), py(y - ring), [=](float a, float b) { return sd_circle(a, b, px(x), py(y), ring * k); },
                 brass(py(y + ring), py(y - ring)), 1.0f);
            fill(px(x - r), py(y + r), px(x + r), py(y - r), [=](float a, float b) { return sd_circle(a, b, px(x), py(y), r * k); },
                 shaded(rgb(62, 62, 68), rgb(30, 30, 34), py(y + r), py(y - r)), 0.0f);
            if (text) text(c, labels[i], px(x + r + 0.0115f), py(y), 0.0044f * k, {0.88f, 0.84f, 0.74f, 1.0f});
        }
    }
    // ---- to bytes: sRGB as painted, the brass mask in alpha
    out.rgba.resize(size_t(width) * height * 4);
    for (size_t i = 0; i < size_t(width) * height; ++i) {
        const float* p = &c.px[i * 4];
        const float a = p[3] > 1e-4f ? p[3] : 1.0f;  // (opaque: premultiplied by 1)
        for (int ch = 0; ch < 3; ++ch) out.rgba[i * 4 + ch] = uint8_t(std::lround(std::clamp(p[ch] / a, 0.0f, 1.0f) * 255.0f));
        out.rgba[i * 4 + 3] = uint8_t(std::lround(std::clamp(metal[i], 0.0f, 1.0f) * 255.0f));
    }
    return out;
}

}  // namespace vr::handheld
