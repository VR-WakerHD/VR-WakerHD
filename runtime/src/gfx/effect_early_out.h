// SPDX-License-Identifier: MPL-2.0
// (VR fork, docs/VR_SCREEN_EFFECTS.md, "Switched-off effects' passes") Two full-screen passes of effects switched off in
// the headset return at once, with the result they would have worked out. As the AO pass's early return (shaders.cpp):
// the draw sets a uniform (draw.cpp), the translated shader tests it. Only on the code expected, else left as it is.
#pragma once
#include <bit>
#include <cstdint>
#include <cstring>
#include <string>

namespace gfx::early_out {

// The sun shadow mask (ProgramKind::SunShadowMask) writes (1, shadow + fade, B, 1): fade = clamp((distance - [18].x) *
// [18].z), B a term of the surface's angle to the sun, which the materials add to their light also where no shadow falls
// (so the pass cannot be a plain clear). With [18].x = kLitFrom and [18].z = 1 the fade is 1 at every distance: lit, with
// or without the early return, which comes once B is known and leaves out the cascades' matrices and shadow map reads.
constexpr float kLitFrom = -1.0e30f;
constexpr size_t kLitRow = 18 * 16;

inline size_t find_once(const std::string& src, const std::string& text) {
    const size_t at = src.find(text);
    return at != std::string::npos && src.find(text, at + 1) == std::string::npos ? at : std::string::npos;
}

inline bool sun_mask(std::string& src) {
    const std::string angle = "R2i.w = floatBitsToInt(exp2(intBitsToFloat(PV0iy)));";
    const std::string value = "vec4(intBitsToFloat(R4i.x), intBitsToFloat(R4i.y), intBitsToFloat(R4i.z), intBitsToFloat(R4i.x))";
    const size_t at = find_once(src, angle);
    const bool finite = find_once(src, "passPixelColor0 = wwhd_finite(" + value + ");") != std::string::npos;
    if (at == std::string::npos || (!finite && find_once(src, "passPixelColor0 = " + value + ";") == std::string::npos) ||
        find_once(src, "R4i.x = floatBitsToInt(1.0);") == std::string::npos ||
        find_once(src, "PS1i = floatBitsToInt(-(intBitsToFloat(R2i.z)) + -(intBitsToFloat(uf_remappedPS[18].x)));") == std::string::npos ||
        find_once(src, "R1i.y = floatBitsToInt(mul_nonIEEE1(intBitsToFloat(PS1i), intBitsToFloat(uf_remappedPS[18].z)));") == std::string::npos ||
        find_once(src, "R4i.y = floatBitsToInt(intBitsToFloat(R123i.y) + intBitsToFloat(R1i.y));") == std::string::npos ||
        find_once(src, "R4i.z = floatBitsToInt(mul_nonIEEE1(intBitsToFloat(R2i.w), intBitsToFloat(uf_remappedPS[5].y)));") == std::string::npos)
        return false;
    const std::string lit = "vec4(1.0, 1.0, mul_nonIEEE1(intBitsToFloat(R2i.w), intBitsToFloat(uf_remappedPS[5].y)), 1.0)";
    src.insert(at + angle.size(), "\nif (uf_remappedPS[18].x == " + std::to_string(std::bit_cast<int32_t>(kLitFrom)) +
                                      ") { passPixelColor0 = " + (finite ? "wwhd_finite(" + lit + ")" : lit) + "; return; }\n");
    return true;
}
// the mask's uniforms (remapped) for no shadow anywhere; false: not the size expected, left as they are
inline bool sun_mask_uniforms(unsigned char* remapped, size_t size) {
    if (size < kLitRow + 16) return false;
    const float one = 1.0f;
    std::memcpy(remapped + kLitRow, &kLitFrom, sizeof kLitFrom);
    std::memcpy(remapped + kLitRow + 8, &one, sizeof one);
    return true;
}

// The bloom extract (PS 44F91200): its last step multiplies all four channels by the intensity, remapped[2].z
// (render::scale_bloom_uniforms: 0 with the bloom off), so with 0 it writes black whatever it read (a 0 of the game's own too)
inline bool bloom_extract(std::string& src) {
    const size_t entry = src.find("void main()");
    const size_t open = entry == std::string::npos ? entry : src.find('{', entry);
    if (open == std::string::npos ||
        find_once(src, "PV1fx = PV0fy * intBitsToFloat(uf_remappedPS[2].z);") == std::string::npos ||
        find_once(src, "R1f.x = R127f.x * PV1fx;") == std::string::npos ||
        find_once(src, "R1f.y = R127f.y * PV1fx;") == std::string::npos ||
        find_once(src, "R1f.z = R127f.w * PV1fx;") == std::string::npos ||
        find_once(src, "R1f.w = R126f.w * PV1fx;") == std::string::npos ||
        src.find("vec4(R1f.x, R1f.y, R1f.z, R1f.w)") == std::string::npos)
        return false;
    src.insert(open + 1, "\nif (intBitsToFloat(uf_remappedPS[2].z) == 0.0) { passPixelColor0 = vec4(0.0); return; }\n");
    return true;
}
}  // namespace gfx::early_out
