// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// Near-Object Head Correction's shaders (vr_genframe.cpp near_draw): an eye's finished picture as seen from the eye a
// little to the side, its direction the same. One surface at distance z (metres) in the picture is, in the new one, at
// z + o.z, and a pixel t of the new picture shows the picture's pixel source(t, z): exact, no search, once z is known.
#pragma once

#include <cstdint>
#include <initializer_list>

namespace gfxvk::vr_near {

// o: the new eye in the old one's space (metres, +x right, +y up, -z forward), w: opaque (1: alpha written 1);
// tan: the field of view (left, right, up, down); proj: the projection's p[10], p[11] (metres), depth 0..1;
// from: the picture's part of the colour image (uv offset, uv scale)
#define VR_NEAR_COMMON R"glsl(#version 450
layout(set=0,binding=0) uniform sampler2D colorImg;
layout(set=0,binding=1) uniform sampler2D depthImg;
layout(push_constant) uniform P { vec4 o; vec4 tan; vec4 proj; vec4 from; } p;
float metres(float d) { return p.proj.y / min((p.proj.z > 0.5 ? d : d * 2.0 - 1.0) + p.proj.x, -1e-6); }
vec2 source(vec2 t, float z) {
 z = max(z, 0.05);
 vec3 at = vec3(mix(p.tan.x, p.tan.y, t.x), mix(p.tan.z, p.tan.w, t.y), -1.0) * max(z + p.o.z, 0.02) + p.o.xyz;
 vec2 s = at.xy / max(-at.z, 0.02);
 return vec2((s.x - p.tan.x) / (p.tan.y - p.tan.x), (s.y - p.tan.z) / (p.tan.w - p.tan.z));
}
)glsl"
#define VR_NEAR_COLOR R"glsl(
vec4 picture(vec2 q) {
 vec2 half1 = 0.5 / (vec2(textureSize(colorImg, 0)) * p.from.zw);
 vec4 c = textureLod(colorImg, p.from.xy + clamp(q, half1, 1.0 - half1) * p.from.zw, 0.0);
 return vec4(c.rgb, p.o.w > 0.5 ? 1.0 : c.a);
}
)glsl"

// (the cheaper version) a grid over the whole picture, each point's source by the nearest thing round it, the pixels
// between by interpolation: nothing torn or left empty, what lies beside a near thing stretched a little instead.
// (2026-12-24, the same picture for less) each point worked out once, its cells by an index buffer (grid_indices), not six
// times. Tried and left out: his hands' layer's empty cells not drawn (docs/VR_NEAR_HEAD_CORRECTION.md, "Its cost")
inline constexpr int kGrid = 64;
inline constexpr const char* kGridVertex = VR_NEAR_COMMON R"glsl(
layout(location=0) out vec2 q;
const int N = 64;
vec2 point(ivec2 g) {
 vec2 t = vec2(g) / float(N);
 ivec2 size = textureSize(depthImg, 0);
 float z = 1e6;
 for (int y = -1; y <= 1; y++)
  for (int x = -1; x <= 1; x++)
   z = min(z, metres(texelFetch(depthImg, clamp(ivec2((t + vec2(x, y) * (0.6 / float(N))) * vec2(size)), ivec2(0), size - 1), 0).r));
 return source(t, z);
}
void main() {
 ivec2 g = ivec2(gl_VertexIndex % (N + 1), gl_VertexIndex / (N + 1));
 q = point(g);
 gl_Position = vec4(vec2(g) / float(N) * 2.0 - 1.0, 0.0, 1.0);
}
)glsl";
// the cells' corners among the (kGrid + 1)^2 points, two triangles a cell
inline void grid_indices(uint16_t* out) {
    for (int y = 0; y < kGrid; ++y)
        for (int x = 0; x < kGrid; ++x) {
            const int a = y * (kGrid + 1) + x, b = a + 1, c = a + kGrid + 1, d = c + 1;
            for (int i : {a, b, c, c, b, d}) *out++ = uint16_t(i);
        }
}
inline constexpr int kGridIndices = kGrid * kGrid * 6;
inline constexpr const char* kGridFragment = VR_NEAR_COMMON VR_NEAR_COLOR R"glsl(
layout(location=0) in vec2 q;
layout(location=0) out vec4 result;
void main() { result = picture(q); }
)glsl";

// (the full version) each pixel's own surface: tried from three near distances and its own, the nearest that lands here
// taken; where none does (what a near thing uncovered), the background beside it
inline constexpr const char* kFullVertex = R"glsl(#version 450
layout(location=0) out vec2 t;
void main() {
 vec2 c = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
 t = c;
 gl_Position = vec4(c * 2.0 - 1.0, 0.0, 1.0);
}
)glsl";
inline constexpr const char* kFullFragment = VR_NEAR_COMMON VR_NEAR_COLOR R"glsl(
layout(location=0) in vec2 t;
layout(location=0) out vec4 result;
// the nearest of the four depths round a point: an outline moves with the thing it outlines
float at(vec2 q) {
 ivec2 size = textureSize(depthImg, 0), hi = size - 1, b = ivec2(floor(q * vec2(size) - 0.5));
 return min(min(metres(texelFetch(depthImg, clamp(b, ivec2(0), hi), 0).r), metres(texelFetch(depthImg, clamp(b + ivec2(1, 0), ivec2(0), hi), 0).r)),
            min(metres(texelFetch(depthImg, clamp(b + ivec2(0, 1), ivec2(0), hi), 0).r), metres(texelFetch(depthImg, clamp(b + ivec2(1, 1), ivec2(0), hi), 0).r)));
}
void main() {
 vec2 px = vec2(textureSize(colorImg, 0)) * p.from.zw;
 float own = at(t);
 vec2 reach = source(t, 0.5) - t;
 if (min(own, at(t + reach)) > 4.0 && at(t + reach * 0.5) > 4.0) { result = picture(source(t, own)); return; }
 float start[4] = float[4](0.35, 0.8, 2.5, own);
 float nearest = 1e6, farthest = 0.0;
 bool got = false;
 for (int k = 0; k < 4; k++) {
  vec2 q = source(t, start[k]);
  float z = at(q);
  q = source(t, z);
  float z2 = at(q);
  farthest = max(farthest, max(z, z2));
  vec2 miss = (source(t, z2) - q) * px;
  if (dot(miss, miss) < 1.0 && z2 < nearest) { nearest = z2; got = true; }
 }
 vec2 q = source(t, got ? nearest : farthest);
 if (!got && dot(reach, reach) > 0.0) {
  vec2 along = normalize(reach * px) / px;
  for (int k = 1; k <= 5; k++) {
   float r = float(k * k);
   if (at(q + along * r) > farthest * 0.7) { q += along * (r + 1.0); break; }
   if (at(q - along * r) > farthest * 0.7) { q -= along * (r + 1.0); break; }
  }
 }
 result = picture(q);
}
)glsl";
#undef VR_NEAR_COMMON
#undef VR_NEAR_COLOR

}  // namespace gfxvk::vr_near
