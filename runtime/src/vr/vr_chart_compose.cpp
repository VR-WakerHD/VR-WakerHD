// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// VR's copy of a treasure chart: the picture composed from the game's 2D pack (vr_chart_copy.h compose_picture). Pure:
// no game memory, only mods/game_layouts (testable with the game's pack alone).
#include "vr_chart_copy.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "mods/game_layouts.h"

namespace vr::chart_copy {
namespace {

using game_layouts::Image;
using game_layouts::Pane;

// a picture of TreMap_00 with its material applied, enlarged by `factor` (game_layouts::upscale) for drawing large
bool picture(const std::string& texture, const std::string& material, uint32_t factor, Image& out, std::string& error) {
    std::string spec = "TreMap_00/" + texture;
    if (!material.empty()) spec += "#" + material;
    if (factor > 1) spec += "@" + std::to_string(factor);
    return game_layouts::texture(spec, out, error);
}

// `img` drawn into the picture over the rectangle centred at cx, cy (pixels) of w x h, blended by its alpha times `alpha`
// and tinted by `tint` (the pane's vertex colours' average, 0..1), sampled bilinearly
void blit(std::vector<uint8_t>& dst, const Image& img, float cx, float cy, float w, float h, float alpha, const float tint[3]) {
    if (!img.width || !img.height || img.rgba.size() < size_t(img.width) * img.height * 4 || !(w > 0) || !(h > 0)) return;
    const int x0 = std::max(0, int(std::floor(cx - w * 0.5f))), x1 = std::min(int(kWidth), int(std::ceil(cx + w * 0.5f)));
    const int y0 = std::max(0, int(std::floor(cy - h * 0.5f))), y1 = std::min(int(kHeight), int(std::ceil(cy + h * 0.5f)));
    const float iw = float(img.width), ih = float(img.height);
    for (int y = y0; y < y1; ++y) {
        const float v = ((float(y) + 0.5f) - (cy - h * 0.5f)) / h * ih - 0.5f;
        if (v < -0.5f || v > ih - 0.5f) continue;
        const int vy0 = std::clamp(int(std::floor(v)), 0, int(img.height) - 1), vy1 = std::min(vy0 + 1, int(img.height) - 1);
        const float fy = std::clamp(v - std::floor(v), 0.0f, 1.0f);
        for (int x = x0; x < x1; ++x) {
            const float u = ((float(x) + 0.5f) - (cx - w * 0.5f)) / w * iw - 0.5f;
            if (u < -0.5f || u > iw - 0.5f) continue;
            const int ux0 = std::clamp(int(std::floor(u)), 0, int(img.width) - 1), ux1 = std::min(ux0 + 1, int(img.width) - 1);
            const float fx = std::clamp(u - std::floor(u), 0.0f, 1.0f);
            float c[4];
            for (int k = 0; k < 4; ++k) {
                auto at = [&](int xx, int yy) { return float(img.rgba[(size_t(yy) * img.width + xx) * 4 + k]); };
                const float top = at(ux0, vy0) * (1 - fx) + at(ux1, vy0) * fx, bottom = at(ux0, vy1) * (1 - fx) + at(ux1, vy1) * fx;
                c[k] = top * (1 - fy) + bottom * fy;
            }
            const float a = std::clamp(c[3] / 255.0f * alpha, 0.0f, 1.0f);
            if (a <= 0.0f) continue;
            uint8_t* d = &dst[(size_t(y) * kWidth + x) * 4];
            for (int k = 0; k < 3; ++k) d[k] = uint8_t(std::clamp(c[k] * tint[k] * a + float(d[k]) * (1.0f - a), 0.0f, 255.0f));
            d[3] = 255;
        }
    }
}

void tint_of(const Pane& p, float out[3]) {
    for (int k = 0; k < 3; ++k) {
        float s = 0;
        for (const auto& c : p.colours) s += float(k == 0 ? c.r : k == 1 ? c.g : c.b);
        out[k] = s / (4.0f * 255.0f);
    }
}

}  // namespace

int compose_picture(int square, const Live& live, std::vector<uint8_t>& rgba, std::string& errors) {
    rgba.assign(size_t(kWidth) * kHeight * 4, 0);
    for (size_t i = 0; i < rgba.size(); i += 4) rgba[i] = 14, rgba[i + 1] = 22, rgba[i + 2] = 34, rgba[i + 3] = 255;
    if (square < 1 || square > 49) {
        errors += " no sea square;";
        return 0;
    }
    // the chart's 200 x 200 layout units into a square of kSide pixels in the middle
    constexpr float kSide = 820.0f, kUnit = kSide / 200.0f;
    const float mx = float(kWidth) * 0.5f, my = float(kHeight) * 0.5f;
    int drawn = 0;
    auto draw_pane = [&](const char* name, const std::string& textureOverride, float x, float y, float alphaScale,
                         uint32_t factor) {
        Pane p;
        if (!game_layouts::pane(std::string("TreMap_00/") + name, p)) {
            errors += std::string(" ") + name + ": no pane;";
            return;
        }
        const std::string tex = textureOverride.empty() ? p.texture : textureOverride;
        if (tex.empty()) {
            errors += std::string(" ") + name + ": no texture;";
            return;
        }
        Image img;
        std::string error;
        if (!picture(tex, p.material, factor, img, error)) {
            errors += std::string(" ") + name + ": " + error + ";";
            return;
        }
        float tint[3];
        tint_of(p, tint);
        blit(rgba, img, mx + x * kUnit, my - y * kUnit, p.width * kUnit, p.height * kUnit, float(p.alpha) / 255.0f * alphaScale, tint);
        ++drawn;
    };
    draw_pane("P_TreMapBase_00", "", 0, 0, 1.0f, 2);
    const float layers = std::clamp(live.layers, 0.0f, 1.0f);
    if (layers > 0.0f) {
        char tex[24], pane[24];
        for (int n = 0; n < 4; ++n) {
            std::snprintf(tex, sizeof tex, "r%02x_col_%d^t", square, n);
            std::snprintf(pane, sizeof pane, "P_DummyTreMap_%02d", n);
            draw_pane(pane, tex, 0, 0, layers, 2);
        }
    }
    if (live.mark) {
        draw_pane("P_TreasureMark_00", "", live.markX, live.markY, 1.0f, 2);
        draw_pane("P_TreasureMarkColor_00", "", live.markX, live.markY, 1.0f, 2);
    }
    return drawn;
}

}  // namespace vr::chart_copy
