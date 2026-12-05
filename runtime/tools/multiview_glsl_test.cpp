// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The multiview variant's GLSL (runtime/src/gfx/vulkan/multiview_glsl.h) in each of its three ways of picking a view's
// half (ViewIndex: array, nonuniform, select), on shaders laid out as the translator writes them, with a skinned
// character's kind of reads (an element of a guest uniform block at a computed index, nested, a uint index), compiled
// by glslang as the game compiles them (Vulkan 1.1, SPIR-V 1.3). (2026-12-01, a Steam Frame tester: skinned characters
// smeared sideways with multiview draws on, Turnip; select and nonuniform are the fixes to try there)
#include "gfx/vulkan/multiview_glsl.cpp"  // (the renderer's sources build with the Cemu shim; this one needs nothing)
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <glslang/SPIRV/GlslangToSpv.h>
#include <cstdio>
#include <string>
#include <vector>

using namespace gfxvk::vk::multiview;

static int failures = 0;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); \
            failures++;                                                  \
        }                                                                \
    } while (0)

static bool has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

// glslang as shader_compiler.cpp runs it; empty on failure (the log printed)
static std::vector<uint32_t> compile(const std::string& source, bool vertex) {
    const EShLanguage stage = vertex ? EShLangVertex : EShLangFragment;
    glslang::TShader shader(stage);
    const char* text = source.c_str();
    shader.setStrings(&text, 1);
    shader.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    const EShMessages messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules);
    if (!shader.parse(GetDefaultResources(), 450, false, messages)) {
        std::fprintf(stderr, "compile: %s\n----\n%s\n----\n", shader.getInfoLog(), source.c_str());
        return {};
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(messages)) {
        std::fprintf(stderr, "link: %s\n", program.getInfoLog());
        return {};
    }
    std::vector<uint32_t> words;
    glslang::SpvOptions options;
    options.disableOptimizer = true;
    glslang::GlslangToSpv(*program.getIntermediate(stage), words, &options);
    return words;
}

// a skinned vertex shader's shape: the palette in a guest block read at computed indexes (nested, and a uint one), the
// support block's array and vector members
static const char* kVertex = R"(#version 430
#extension GL_ARB_separate_shader_objects : enable
#define ATTR_LAYOUT(__location) layout(location = __location)
#define UNIFORM_BUFFER_LAYOUT(__glLocation, __vkSet, __vkLocation) layout(set = __vkSet, binding = __vkLocation, std140)
layout(set = 0, binding = 0) uniform ufBlock
{
uniform ivec4 uf_remappedVS[30];
uniform vec4 uf_windowSpaceToClipSpaceTransform;
};
UNIFORM_BUFFER_LAYOUT(1, 0, 1) uniform uniformBlockVS1
{
vec4 uf_blockVS1[4096];
};
UNIFORM_BUFFER_LAYOUT(2, 0, 2) uniform uniformBlockVS2
{
vec4 uf_blockVS2[256];
};
ATTR_LAYOUT(0) in uvec4 attrDataSem0;
ATTR_LAYOUT(1) in uvec4 attrDataSem1;
out gl_PerVertex
{
	vec4 gl_Position;
};
void main()
{
vec4 R0f = intBitsToFloat(ivec4(attrDataSem0));
int ARi = int(attrDataSem1.x) * 3;
uint ARu = attrDataSem1.y;
vec4 R1f = vec4(dot(R0f, uf_blockVS1[ARi + 0]), dot(R0f, uf_blockVS1[ARi + 1]), dot(R0f, uf_blockVS1 [ARi + 2]), 1.0);
R1f += uf_blockVS1[int(uf_blockVS1[2].x)] + uf_blockVS2[ARu] + uf_blockVS2[1];
R1f.xy += intBitsToFloat(uf_remappedVS[1].xy) * uf_windowSpaceToClipSpaceTransform.xy;
gl_Position = R1f;
}
)";

// a pixel shader sampling an eye's own render target and reading an eye-shifted block
static const char* kPixel = R"(#version 430
#define UNIFORM_BUFFER_LAYOUT(__glLocation, __vkSet, __vkLocation) layout(set = __vkSet, binding = __vkLocation, std140)
#define TEXTURE_LAYOUT(__glLocation, __vkSet, __vkLocation) layout(set = __vkSet, binding = __vkLocation)
UNIFORM_BUFFER_LAYOUT(3, 1, 3) uniform uniformBlockPS3
{
vec4 uf_blockPS3[16];
};
TEXTURE_LAYOUT(0, 1, 4) uniform sampler2D textureUnitPS0;
layout(location = 0) in vec4 passParameterSem2;
layout(location = 0) out vec4 passPixelColor0;
void main()
{
passPixelColor0 = texture(textureUnitPS0, passParameterSem2.xy) * uf_blockPS3[int(passParameterSem2.z)];
}
)";

int main() {
    glslang::InitializeProcess();
    // the shaders as they are compile (the test's own check)
    CHECK(!compile(kVertex, true).empty());
    CHECK(!compile(kPixel, false).empty());
    for (ViewIndex m : {ViewIndex::Array, ViewIndex::NonUniform, ViewIndex::Select}) {
        const char* name = m == ViewIndex::Array ? "array" : m == ViewIndex::NonUniform ? "nonuniform" : "select";
        Variant vs;
        vs.index = m;
        vs.vertex = true;
        vs.blocks = (1u << 1) | (1u << 2);
        vs.supportBlock = true;
        std::string out, why;
        CHECK(rewrite(kVertex, vs, out, &why));
        if (!why.empty()) std::fprintf(stderr, "%s vertex: %s\n", name, why.c_str());
        CHECK(!compile(out, true).empty());
        CHECK(has(out, "} uf_blockVS1_blk[2];") && has(out, "} ufBlock_mv[2];"));
        if (m == ViewIndex::Array) {
            CHECK(has(out, "#define uf_blockVS1 uf_blockVS1_blk[gl_ViewIndex].uf_blockVS1_mv"));
            CHECK(!has(out, "nonuniformEXT"));
        } else if (m == ViewIndex::NonUniform) {
            CHECK(has(out, "#extension GL_EXT_nonuniform_qualifier : require"));
            CHECK(has(out, "#define uf_blockVS1 uf_blockVS1_blk[nonuniformEXT(gl_ViewIndex)].uf_blockVS1_mv"));
            CHECK(has(out, "#define uf_remappedVS ufBlock_mv[nonuniformEXT(gl_ViewIndex)].uf_remappedVS_mv"));
        } else {
            // no uniform block array indexed by the view: every read chooses view 0's or view 1's element
            CHECK(!has(out, "[gl_ViewIndex]") && !has(out, "nonuniformEXT"));
            CHECK(has(out, "vec4 wwhd_uf_blockVS1(int i) { return gl_ViewIndex == 0 ? uf_blockVS1_blk[0].uf_blockVS1_mv[i] : "
                           "uf_blockVS1_blk[1].uf_blockVS1_mv[i]; }"));
            CHECK(has(out, "vec4 wwhd_uf_blockVS2(uint i)"));
            CHECK(has(out, "dot(R0f, wwhd_uf_blockVS1(ARi + 0))") && has(out, "dot(R0f, wwhd_uf_blockVS1(ARi + 2))"));
            CHECK(has(out, "wwhd_uf_blockVS1(int(wwhd_uf_blockVS1(2).x))"));  // (nested)
            CHECK(has(out, "wwhd_uf_blockVS2(ARu)") && has(out, "wwhd_uf_blockVS2(1)"));
            CHECK(has(out, "intBitsToFloat(wwhd_uf_remappedVS(1).xy)"));
            CHECK(has(out, "#define uf_windowSpaceToClipSpaceTransform (gl_ViewIndex == 0 ? ufBlock_mv[0]."
                           "uf_windowSpaceToClipSpaceTransform_mv : ufBlock_mv[1].uf_windowSpaceToClipSpaceTransform_mv)"));
        }
        Variant ps;
        ps.index = m;
        ps.blocks = 1u << 3;
        ps.textures = 1u << 0;
        why.clear();
        CHECK(rewrite(kPixel, ps, out, &why));
        if (!why.empty()) std::fprintf(stderr, "%s pixel: %s\n", name, why.c_str());
        CHECK(!compile(out, false).empty());
        // (select: the eye texture keeps the view's index, a sampler can't be chosen by ?:)
        CHECK(has(out, m == ViewIndex::NonUniform ? "#define textureUnitPS0 textureUnitPS0_mv[nonuniformEXT(gl_ViewIndex)]"
                                                  : "#define textureUnitPS0 textureUnitPS0_mv[gl_ViewIndex]"));
        if (m == ViewIndex::Select) CHECK(has(out, "* wwhd_uf_blockPS3(int(passParameterSem2.z))"));
    }
    // (2026-12-02) which draws are per eye on Turnip: a per-view array read at a computed index (the skinned shader's
    // palette), not one read only at fixed places (static geometry), nor a computed read of a block that isn't per view
    {
        Variant v;
        v.vertex = true;
        v.blocks = 1u << 1;
        CHECK(reads_at_computed_index(kVertex, v));        // uf_blockVS1[ARi + 0]
        v.blocks = 1u << 2;
        CHECK(reads_at_computed_index(kVertex, v));        // uf_blockVS2[ARu]
        std::string fixed = kVertex;                       // only whole-number reads of block 2: not computed
        fixed.replace(fixed.find("uf_blockVS2[ARu]"), 16, "uf_blockVS2[7u]");
        CHECK(!reads_at_computed_index(fixed, v));
        v.blocks = 0;
        v.supportBlock = true;
        CHECK(!reads_at_computed_index(kVertex, v));       // uf_remappedVS[1]: fixed
        std::string remapped = kVertex;
        remapped.replace(remapped.find("uf_remappedVS[1]"), 16, "uf_remappedVS[ARi]");
        CHECK(reads_at_computed_index(remapped, v));
        v.supportBlock = false;
        CHECK(!reads_at_computed_index(kVertex, v));       // nothing per view
        Variant p;
        p.blocks = 1u << 3;
        CHECK(reads_at_computed_index(kPixel, p));         // uf_blockPS3[int(...)]
        p.blocks = 0;
        p.textures = 1u;
        CHECK(!reads_at_computed_index(kPixel, p));        // an eye texture alone
    }
    // select refuses a block used other than by element (the twin then fails and its draws stay per eye)
    {
        std::string src = kVertex;
        src.replace(src.find("gl_Position = R1f;"), 18, "gl_Position = R1f + vec4(uf_blockVS2.length());");
        Variant v;
        v.index = ViewIndex::Select;
        v.vertex = true;
        v.blocks = 1u << 2;
        std::string out, why;
        CHECK(!rewrite(src, v, out, &why) && has(why, "uf_blockVS2"));
    }
    glslang::FinalizeProcess();
    if (failures) std::fprintf(stderr, "multiview_glsl_test: %d failure(s)\n", failures);
    else std::printf("multiview_glsl_test: ok\n");
    return failures ? 1 : 0;
}
