// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The handheld GamePad rendered offline (docs/VR_HANDHELD_GAMEPAD.md "Its look"): the same mesh (vr_handheld.h
// build_mesh) and face picture (vr_handheld_skin.h paint_skin) the game draws in the headset, lit as the game's shader
// lights them (vr_handheld_draw.cpp), with a picture on its screen, by a small software rasterizer: to see the device
// without a headset.
//
// usage: handheld_render SCREEN.png OUT.rgba [WIDTH HEIGHT YAW_DEG PITCH_DEG] [--skin SKIN.rgba] [--plaque PLAQUE.png]
//   writes OUT.rgba (raw RGBA, WIDTH x HEIGHT, rows top-down); --skin also writes the face's picture
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "imstb_truetype.h"

#include "vr/vr_handheld_skin.h"

using namespace vr;
namespace hh = vr::handheld;

namespace {
std::vector<unsigned char> g_font;
stbtt_fontinfo g_info;
bool g_haveFont = false;

void load_font() {
    for (const char* path : {"C:/Windows/Fonts/segoeui.ttf", "C:/Windows/Fonts/arial.ttf",  // (the game's: vr_canvas.cpp)
                             "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf",
                             "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
                             "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                             "/usr/share/fonts/noto/NotoSans-Regular.ttf"}) {
        FILE* f = std::fopen(path, "rb");
        if (!f) continue;
        std::fseek(f, 0, SEEK_END);
        const long n = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        g_font.resize(size_t(n));
        const size_t got = std::fread(g_font.data(), 1, g_font.size(), f);
        std::fclose(f);
        if (got == g_font.size() && stbtt_InitFont(&g_info, g_font.data(), 0)) {
            g_haveFont = true;
            return;
        }
    }
}
// vr::canvas::text's method (vr_canvas.cpp), so the render's text is the headset's: the font's pixel height, centred on
// the font's own ascent and descent, a bold by spreading each glyph's coverage over a disc
void canvas_text(canvas::Canvas& c, const char* s, float cx, float cy, float height, canvas::Colour col, float bold) {
    if (!g_haveFont) return;
    const float scale = stbtt_ScaleForPixelHeight(&g_info, height);
    int ascent, descent, gap;
    stbtt_GetFontVMetrics(&g_info, &ascent, &descent, &gap);
    float w = 0;
    for (const char* p = s; *p; ++p) {
        int adv, lsb;
        stbtt_GetCodepointHMetrics(&g_info, *p, &adv, &lsb);
        w += float(adv) * scale;
    }
    const float baseline = cy + (float(ascent) + float(descent)) * scale * 0.5f;
    float x = cx - w * 0.5f;
    const int r = int(std::ceil(std::max(bold, 0.0f)));
    for (const char* p = s; *p; ++p) {
        int gw = 0, gh = 0, xo = 0, yo = 0;
        unsigned char* bmp = stbtt_GetCodepointBitmapSubpixel(&g_info, scale, scale, x - std::floor(x), 0, *p, &gw, &gh, &xo, &yo);
        if (bmp) {
            const int ox = int(std::floor(x)) + xo, oy = int(std::lround(baseline)) + yo;
            for (int y = -r; y < gh + r; ++y)
                for (int xx = -r; xx < gw + r; ++xx) {
                    float k = 0;
                    for (int dy = -r; dy <= r; ++dy)
                        for (int dx = -r; dx <= r; ++dx) {
                            const int sx = xx + dx, sy = y + dy;
                            if (sx < 0 || sy < 0 || sx >= gw || sy >= gh) continue;
                            const float dd = std::hypot(float(dx), float(dy));
                            if (dd > bold + 0.5f) continue;
                            k = std::max(k, float(bmp[sy * gw + sx]) / 255.0f * std::clamp(bold + 0.5f - dd, 0.0f, 1.0f));
                        }
                    c.blend(ox + xx, oy + y, col, k);
                }
            stbtt_FreeBitmap(bmp, nullptr);
        }
        int adv, lsb;
        stbtt_GetCodepointHMetrics(&g_info, *p, &adv, &lsb);
        x += float(adv) * scale;
    }
}
// the skin's text, as the game passes it (vr_handheld_draw.cpp skin_text)
void text(canvas::Canvas& c, const char* s, float cx, float cy, float height, canvas::Colour col) {
    canvas_text(c, s, cx, cy, height * 1.35f, col, std::max(0.0f, height * 0.06f));
}
// the sides' and back's wood: a faint grain (the game's shader: the same in GLSL)
float skin_detail_grain(const Vec3& p) {
    return 0.75f + 0.5f * hh::skin_detail::fbm(p.x * 400.0f + p.y * 30.0f, p.z * 4000.0f + p.y * 900.0f);
}
float srgb_to_linear(float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }
float linear_to_srgb(float v) {
    v = std::clamp(v, 0.0f, 1.0f);
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
}
struct Img {
    int w = 0, h = 0;
    std::vector<unsigned char> px;  // RGBA
    // bilinear, u, v 0..1 from the top left; RGBA 0..1 (colour still sRGB)
    void sample(float u, float v, float out[4]) const {
        const float x = std::clamp(u, 0.0f, 1.0f) * float(w) - 0.5f, y = std::clamp(v, 0.0f, 1.0f) * float(h) - 0.5f;
        const int x0 = std::clamp(int(std::floor(x)), 0, w - 1), y0 = std::clamp(int(std::floor(y)), 0, h - 1);
        const int x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
        const float fx = std::clamp(x - float(x0), 0.0f, 1.0f), fy = std::clamp(y - float(y0), 0.0f, 1.0f);
        for (int ch = 0; ch < 4; ++ch) {
            auto at = [&](int a, int b) { return float(px[(size_t(b) * w + a) * 4 + ch]) / 255.0f; };
            out[ch] = (at(x0, y0) * (1 - fx) + at(x1, y0) * fx) * (1 - fy) + (at(x0, y1) * (1 - fx) + at(x1, y1) * fx) * fy;
        }
    }
};
}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: handheld_render SCREEN.png OUT.rgba [WIDTH HEIGHT YAW PITCH] [--skin SKIN.rgba]\n");
        return 2;
    }
    const int W = argc > 3 ? std::atoi(argv[3]) : 1600, H = argc > 4 ? std::atoi(argv[4]) : 900;
    const float yaw = (argc > 5 ? float(std::atof(argv[5])) : 14.0f) * kPi / 180.0f;
    const float pitch = (argc > 6 ? float(std::atof(argv[6])) : -10.0f) * kPi / 180.0f;
    const char* skinOut = nullptr;
    const char* plaquePath = nullptr;
    for (int i = 1; i + 1 < argc; ++i) {
        if (!std::strcmp(argv[i], "--skin")) skinOut = argv[i + 1];
        if (!std::strcmp(argv[i], "--plaque")) plaquePath = argv[i + 1];
    }
    load_font();
    Img screen;
    {
        int n = 0;
        unsigned char* data = stbi_load(argv[1], &screen.w, &screen.h, &n, 4);
        if (!data) {
            std::fprintf(stderr, "cannot read %s\n", argv[1]);
            return 1;
        }
        screen.px.assign(data, data + size_t(screen.w) * screen.h * 4);
        stbi_image_free(data);
    }
    const hh::DeviceSize d;
    const hh::FaceLayout f;
    const hh::Mesh mesh = hh::build_mesh(d, f);
    hh::PlaqueImage plaque;
    if (plaquePath) {
        int n = 0;
        unsigned char* data = stbi_load(plaquePath, &plaque.width, &plaque.height, &n, 4);
        if (data) {
            plaque.rgba.assign(data, data + size_t(plaque.width) * plaque.height * 4);
            stbi_image_free(data);
        } else {
            std::fprintf(stderr, "cannot read %s: the plaque painted\n", plaquePath);
        }
    }
    const hh::Skin skin = hh::paint_skin(hh::kSkinWidth, text, d, f, plaque.width ? &plaque : nullptr);
    Img face{skin.width, skin.height, skin.rgba};
    if (skinOut) {
        FILE* o = std::fopen(skinOut, "wb");
        if (o) {
            std::fwrite(skin.rgba.data(), 1, skin.rgba.size(), o);
            std::fclose(o);
        }
        std::printf("skin %d %d\n", skin.width, skin.height);
    }
    // the camera: 0.40 m in front of the screen, looking at it; the device turned by yaw (about Y) and pitch (about X)
    const Quat dev = normalize(axis_angle({0, 1, 0}, yaw) * axis_angle({1, 0, 0}, pitch));
    const Vec3 cam{0, 0, 0.40f};
    const float fovy = 38.0f * kPi / 180.0f, fy = 1.0f / std::tan(fovy * 0.5f), fx = fy * float(H) / float(W);
    const Vec3 light = normalize(Vec3{0.3f, 1.0f, 0.5f});  // (the game's: from above, in the device's frame)
    std::vector<float> color(size_t(W) * H * 3), depth(size_t(W) * H, 1e9f);
    // the background: sky to sea, as in the mockup
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const float t = float(y) / float(H);
            float r, g, b;
            if (t < 0.45f) r = 0.42f + 0.25f * t, g = 0.62f + 0.2f * t, b = 0.86f;
            else r = 0.05f, g = 0.22f + 0.1f * (1 - t), b = 0.55f + 0.1f * (1 - t);
            float* p = &color[(size_t(y) * W + x) * 3];
            p[0] = srgb_to_linear(r), p[1] = srgb_to_linear(g), p[2] = srgb_to_linear(b);
        }
    auto project = [&](const Vec3& world, float& sx, float& sy, float& z) {
        const Vec3 v = world - cam;  // (the camera looks down -Z)
        z = -v.z;
        sx = (v.x * fx / z * 0.5f + 0.5f) * float(W);
        sy = (0.5f - v.y * fy / z * 0.5f) * float(H);
    };
    for (size_t i = 0; i + 2 < mesh.v.size(); i += 3) {
        const hh::MeshVertex* tv[3] = {&mesh.v[i], &mesh.v[i + 1], &mesh.v[i + 2]};
        Vec3 wp[3];
        float sx[3], sy[3], sz[3];
        for (int k = 0; k < 3; ++k) {
            wp[k] = rotate(dev, tv[k]->p);
            project(wp[k], sx[k], sy[k], sz[k]);
        }
        const Vec3 nWorld = rotate(dev, tv[0]->n);
        // back faces culled (the game's pass culls them too)
        const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
        if (area >= 0) continue;  // (y down: counter-clockwise from outside is negative here)
        const int x0 = std::max(0, int(std::floor(std::min({sx[0], sx[1], sx[2]})))), x1 = std::min(W - 1, int(std::ceil(std::max({sx[0], sx[1], sx[2]}))));
        const int y0 = std::max(0, int(std::floor(std::min({sy[0], sy[1], sy[2]})))), y1 = std::min(H - 1, int(std::ceil(std::max({sy[0], sy[1], sy[2]}))));
        const Vec3 nLocal = tv[0]->n;
        const int mat = tv[0]->material;
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const float px = float(x) + 0.5f, py = float(y) + 0.5f;
                float w0 = (sx[1] - px) * (sy[2] - py) - (sx[2] - px) * (sy[1] - py);
                float w1 = (sx[2] - px) * (sy[0] - py) - (sx[0] - px) * (sy[2] - py);
                float w2 = (sx[0] - px) * (sy[1] - py) - (sx[1] - px) * (sy[0] - py);
                if (w0 > 0 || w1 > 0 || w2 > 0) continue;
                w0 /= area, w1 /= area, w2 /= area;
                // perspective-correct: weights over depth
                const float iz = w0 / sz[0] + w1 / sz[1] + w2 / sz[2];
                const float z = 1.0f / iz;
                if (z >= depth[size_t(y) * W + x]) continue;
                depth[size_t(y) * W + x] = z;
                const float a0 = w0 / sz[0] * z, a1 = w1 / sz[1] * z, a2 = w2 / sz[2] * z;
                const Vec3 lp = tv[0]->p * a0 + tv[1]->p * a1 + tv[2]->p * a2;  // (the device's frame)
                float out[3];
                if (mat == hh::kScreen) {
                    float s[4];
                    const float u = tv[0]->u * a0 + tv[1]->u * a1 + tv[2]->u * a2, v = tv[0]->v * a0 + tv[1]->v * a1 + tv[2]->v * a2;
                    screen.sample(u, v, s);
                    for (int ch = 0; ch < 3; ++ch) out[ch] = srgb_to_linear(s[ch]);
                } else {
                    // as the game's fragment shader (vr_handheld_draw.cpp): faces out of the front show the face's
                    // picture; sides and back their material's colour; brass shines
                    float base[3], metal = 0;
                    if (nLocal.z > 0.5f) {
                        float s[4];
                        face.sample((lp.x + d.width * 0.5f) / d.width, (d.height * 0.5f - lp.y) / d.height, s);
                        for (int ch = 0; ch < 3; ++ch) base[ch] = srgb_to_linear(s[ch]);
                        metal = s[3];
                    } else if (mat == hh::kBrass) {
                        base[0] = 0.48f, base[1] = 0.32f, base[2] = 0.09f, metal = 1;
                    } else if (mat == hh::kButton) {
                        base[0] = base[1] = base[2] = 0.018f;
                    } else {
                        const float g = skin_detail_grain(lp);
                        base[0] = 0.070f * g, base[1] = 0.040f * g, base[2] = 0.021f * g;
                    }
                    const float diff = std::max(0.0f, dot(nLocal, light));
                    // (the shine as the game's shader takes it: the viewer in front of the screen, reflect(-L, N).z)
                    const Vec3 refl = nLocal * (2 * dot(nLocal, light)) - light;
                    const float spec = std::pow(std::max(0.0f, refl.z), 24.0f);
                    for (int ch = 0; ch < 3; ++ch)
                        out[ch] = base[ch] * (0.42f + 0.85f * diff) + metal * spec * (0.25f + base[ch] * 1.6f);
                }
                float* p = &color[(size_t(y) * W + x) * 3];
                p[0] = out[0], p[1] = out[1], p[2] = out[2];
            }
        (void)nWorld;
    }
    std::vector<unsigned char> img(size_t(W) * H * 4);
    for (size_t i = 0; i < size_t(W) * H; ++i) {
        for (int ch = 0; ch < 3; ++ch) img[i * 4 + ch] = (unsigned char)std::lround(linear_to_srgb(color[i * 3 + ch]) * 255.0f);
        img[i * 4 + 3] = 255;
    }
    FILE* o = std::fopen(argv[2], "wb");
    if (!o) return 1;
    std::fwrite(img.data(), 1, img.size(), o);
    std::fclose(o);
    std::printf("render %d %d (%zu vertices, font %s)\n", W, H, mesh.v.size(), g_haveFont ? "yes" : "no");
    return 0;
}
