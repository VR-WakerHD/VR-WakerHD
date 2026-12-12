// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The handheld GamePad's pass: vr_handheld_draw.h. The mesh (vr_handheld.h build_mesh, about a thousand vertices) is
// written into the vertex shader as constants once, so the pass needs no buffers: one draw per part, the parts far to
// near with back faces culled (each part is convex), lit by one light from above. The screen samples the GamePad
// picture as the panel's blit copies it (its values as they are); the body's colours are linear, encoded for a
// non-sRGB target. A fingertip near the screen shows as a soft glow under it, stronger on contact.
#ifdef WWHD_VR  // (the whole file: a VR build's renderer part)
#include "vr_handheld_draw.h"
#include "vr_mesh_buffer.h"
#include "vr_god_hands_draw.h"
#include "stereo.h"
#include "aspect.h"
#include "vr/vr.h"
#include "vr/vr_canvas.h"
#include "vr/vr_handheld_skin.h"
#include "vr/vr_chart_copy.h"
#include "mods/guest_png.h"
#include "platform/host.h"

#include "pass.h"
#include "pipeline_trace.h"
#include "shaders.h"
#include "runtime.h"
#include "../../exception_report.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <thread>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>

namespace gfxvk::vr_handheld_draw {
namespace {

struct Params {
    float mvp[16];
    float light[4];   // xyz: towards the light in the device's frame
    float touch[4];   // u, v, state (0 none, 1 hover, 2 touching), how near (0..1)
    float flags[4];   // srgb target, screen on (2: with the overlay's close button), aligned (going back in), face
    float uvs[4];     // the picture's part: u, v scale, then its offset (the overlay's crop of the UI layer)
};
static_assert(sizeof(Params) == 128, "push constants: 128 bytes at most everywhere");

// (2026-11-21, the owner's mockup, examples/gamepad.webp) faces out of the front show the face's picture (skinTex:
// vr_handheld_skin.h, its alpha the brass), the sides and back their material's colour (the wood with a faint grain),
// brass shines; the viewer taken as in front of the screen for the shine (the push constants are full). The same
// lighting as runtime/tools/handheld_render.cpp, the offline render. flags.w: the face's picture is there
std::string fragment_source() {
    const vr::handheld::DeviceSize d;
    char head[256];
    std::snprintf(head, sizeof head, "#version 450\nconst float SW = %.6f, SH = %.6f;\nconst float XU = %.6f, XV = %.6f, XR = %.6f;\n",
                  double(d.width), double(d.height), double(vr::handheld::kCloseU), double(vr::handheld::kCloseV),
                  double(vr::handheld::kCloseR));
    return std::string(head) + R"glsl(
layout(location=0) in vec3 n;
layout(location=1) in vec2 uv;
layout(location=2) flat in int mat;
layout(location=3) in vec3 lp;
layout(location=0) out vec4 outColor;
layout(set=0,binding=0) uniform sampler2D screenTex;
layout(set=0,binding=1) uniform sampler2D skinTex;
layout(push_constant) uniform P { mat4 mvp; vec4 light; vec4 touch; vec4 flags; vec4 uvs; } pc;
float h2(vec2 p) { return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453); }
float vn(vec2 p) {
 vec2 i = floor(p), f = fract(p), u = f * f * (3.0 - 2.0 * f);
 return mix(mix(h2(i), h2(i + vec2(1, 0)), u.x), mix(h2(i + vec2(0, 1)), h2(i + vec2(1, 1)), u.x), u.y);
}
void main() {
 vec3 col;
 if (mat == 1) {
  col = pc.flags.y > 0.5 ? texture(screenTex, pc.uvs.zw + uv * pc.uvs.xy).rgb : vec3(0.008, 0.01, 0.012);
  // (2026-12-08) the overlay's close button (vr_handheld.h kCloseU/V/R): a dark red disc with a white ring and a white X
  if (pc.flags.y > 1.5) {
   vec2 q = (uv - vec2(XU, XV)) * vec2(854.0 / 480.0, 1.0);
   float r = length(q);
   col = mix(col, vec3(0.32, 0.02, 0.02), 0.92 * smoothstep(XR, XR - 0.004, r));
   col = mix(col, vec3(1.0), 0.85 * smoothstep(0.005, 0.0, abs(r - XR + 0.004)));
   vec2 a = abs(q);
   float x = (1.0 - smoothstep(0.006, 0.010, abs(a.x - a.y) * 0.7071)) * step(max(a.x, a.y), XR * 0.5);
   col = mix(col, vec3(1.0), x);
  }
  // the pointer under the fingertip (its distance in screen heights), red (the headset, 2026-11-22: "i can't see the
  // pointer on the touch screen make it red so its clearer"; it was a faint light-blue glow added to the picture):
  // hovering, a red ring that closes in and fills as the finger nears; touching, a solid red dot with a white core
  // and a dark edge, over the picture
  if (pc.touch.z > 0.5) {
   vec2 d = (uv - pc.touch.xy) * vec2(854.0 / 480.0, 1.0);
   float r = length(d);
   const vec3 red = vec3(1.0, 0.06, 0.03);
   if (pc.touch.z > 1.5) {
    float spot = smoothstep(0.024, 0.020, r);
    float edge = smoothstep(0.030, 0.026, r) - spot;
    col = mix(col, vec3(0.0), 0.6 * edge);
    col = mix(col, red, spot);
    col = mix(col, vec3(1.0, 0.85, 0.8), smoothstep(0.008, 0.005, r));
   } else {
    float w = pc.touch.w;                       // (0 far, 1 at the screen)
    float ringR = mix(0.060, 0.026, w);
    float ring = smoothstep(0.006, 0.0, abs(r - ringR));
    float fill = smoothstep(ringR, ringR - 0.004, r) * (0.15 + 0.35 * w);
    col = mix(col, red, clamp(ring * (0.55 + 0.45 * w) + fill, 0.0, 1.0));
    col = mix(col, red, smoothstep(0.007, 0.004, r));  // (the point itself)
   }
  }
 } else {
  vec3 N = normalize(n), L = normalize(pc.light.xyz);
  float diff = max(dot(N, L), 0.0);
  vec3 base;
  float metal = 0.0;
  if (N.z > 0.5 && pc.flags.w > 0.5) {
   vec4 sk = texture(skinTex, vec2((lp.x + SW * 0.5) / SW, (SH * 0.5 - lp.y) / SH));
   base = sk.rgb;
   metal = sk.a;
  } else if (mat == 3) {
   base = vec3(0.48, 0.32, 0.09);
   metal = 1.0;
  } else if (mat == 2) {
   base = vec3(0.018);
  } else {
   vec2 q = vec2(lp.x * 400.0 + lp.y * 30.0, lp.z * 4000.0 + lp.y * 900.0);
   float g = 0.75 + 0.5 * (0.55 * vn(q) + 0.3 * vn(q * 2.1) + 0.15 * vn(q * 4.3));
   base = vec3(0.070, 0.040, 0.021) * g;
  }
  vec3 R = reflect(-L, N);
  float spec = pow(max(R.z, 0.0), 24.0);
  col = base * (0.42 + 0.85 * diff) + metal * spec * (0.25 + base * 1.6);
  if (pc.flags.z > 0.5) col += vec3(0.02, 0.05, 0.08);
  if (pc.flags.x < 0.5) col = pow(max(col, vec3(0.0)), vec3(1.0 / 2.2));
 }
 outColor = vec4(col, 1.0);
}
)glsl";
}

// the vertex shader, with the mesh written in as constants (vr_handheld.h build_mesh at scale 1)
std::string vertex_source() {
    if (vr_mesh_buffer::wanted())  // (a Quest: from the vertex buffer, vertex_data)
        return "#version 450\nlayout(push_constant) uniform P { mat4 mvp; vec4 light; vec4 touch; vec4 flags; vec4 uvs; } pc;\n"
               "layout(location=0) in vec4 a;\nlayout(location=1) in vec4 b;\n"
               "layout(location=0) out vec3 n;\nlayout(location=1) out vec2 uv;\nlayout(location=2) flat out int mat;\n"
               "layout(location=3) out vec3 lp;\n"
               "void main() {\n n = b.xyz;\n uv = vec2(mod(b.w, 2.0), floor(b.w * 0.5));\n mat = int(a.w + 0.5);\n lp = a.xyz;\n"
               " gl_Position = pc.mvp * vec4(a.xyz, 1.0);\n}\n";
    const vr::handheld::Mesh m = vr::handheld::build_mesh();
    const size_t n = m.v.size();
    std::string s = "#version 450\nlayout(push_constant) uniform P { mat4 mvp; vec4 light; vec4 touch; vec4 flags; vec4 uvs; } pc;\n";
    s += "layout(location=0) out vec3 n;\nlayout(location=1) out vec2 uv;\nlayout(location=2) flat out int mat;\n"
         "layout(location=3) out vec3 lp;\n";
    char buf[160];
    std::snprintf(buf, sizeof buf, "const vec4 A[%zu] = vec4[%zu](", n, n);
    s += buf;
    for (size_t i = 0; i < n; ++i) {
        const auto& v = m.v[i];
        std::snprintf(buf, sizeof buf, "%svec4(%.6f,%.6f,%.6f,%d.0)", i ? "," : "", double(v.p.x), double(v.p.y), double(v.p.z), v.material);
        s += buf;
    }
    std::snprintf(buf, sizeof buf, ");\nconst vec4 B[%zu] = vec4[%zu](", n, n);
    s += buf;
    for (size_t i = 0; i < n; ++i) {
        const auto& v = m.v[i];
        std::snprintf(buf, sizeof buf, "%svec4(%.5f,%.5f,%.5f,%.1f)", i ? "," : "", double(v.n.x), double(v.n.y), double(v.n.z),
                      double(v.u + 2.0f * v.v));
        s += buf;
    }
    s += ");\nvoid main() {\n vec4 a = A[gl_VertexIndex], b = B[gl_VertexIndex];\n n = b.xyz;\n"
         " uv = vec2(mod(b.w, 2.0), floor(b.w * 0.5));\n mat = int(a.w + 0.5);\n lp = a.xyz;\n"
         " gl_Position = pc.mvp * vec4(a.xyz, 1.0);\n}\n";
    return s;
}

// (a Quest) the same mesh for the vertex buffer, 8 floats a vertex: point and material, normal and the picture's corner
// (u + 2 v, whole numbers, rounded as the constants were written)
std::vector<float> vertex_data() {
    const vr::handheld::Mesh m = vr::handheld::build_mesh();
    std::vector<float> out;
    out.reserve(m.v.size() * 8);
    for (const auto& v : m.v)
        out.insert(out.end(), {float(v.p.x), float(v.p.y), float(v.p.z), float(v.material), float(v.n.x), float(v.n.y),
                               float(v.n.z), std::round((v.u + 2.0f * v.v) * 10.0f) / 10.0f});
    return out;
}

// the pass's depth (the touching hand's shape): one image, as large as the largest part drawn into, cleared each pass
constexpr VkFormat kDepthFormat = VK_FORMAT_D16_UNORM;  // (required as a depth attachment everywhere; 0.2 mm at 30 cm)
constexpr float kNear = 0.02f;  // (m) the projection's near end: nearer is clipped
VkImage g_depthImage = VK_NULL_HANDLE;
VkDeviceMemory g_depthMemory = VK_NULL_HANDLE;
VkImageView g_depthView = VK_NULL_HANDLE;
uint32_t g_depthW = 0, g_depthH = 0;
Stats g_stats;
VkDescriptorSetLayout g_setLayout = VK_NULL_HANDLE;
VkPipelineLayout g_layout = VK_NULL_HANDLE;
VkSampler g_sampler = VK_NULL_HANDLE;
std::unordered_map<uint32_t, VkPipeline> g_pipelines;  // by target format
std::unordered_map<VkImage, VkImageView> g_views;     // the swapchain images' views
bool g_failed = false;                                // a shader or pipeline failed once: not drawn from then on
vr::handheld::Mesh g_mesh;                            // (the parts' ranges and centres)

// ---- made ahead (prewarm, docs/VR_HANDHELD_GAMEPAD.md "Made ahead"): the shaders compiled from their GLSL (the vertex
// shader holds the whole mesh as constants), the mesh built, the pipeline made and the face painted, on worker threads
// as soon as VR runs with the handheld GamePad, so its first pull-out finds them ready. (2026-11-23, the owner: "a short
// freeze when i first pulled it out": all of it ran on the render thread in the first pass, 906 us a pass on average in
// that 10 s window against 6 us after)
std::mutex g_pipeMu;                      // g_pipelines, g_mesh and the words (the worker writes them)
std::vector<uint32_t> g_vsWords, g_fsWords;
VkBuffer g_vertices = VK_NULL_HANDLE;     // (a Quest) the mesh, made with the words
std::atomic<int> g_warm{0};               // 0 not asked, 1 the worker making them, 2 done (or failed: made when needed)
std::atomic<bool> g_warmWanted{false};    // (game thread) the handheld GamePad is in use: make them

bool compile_words() {
    if (!g_vsWords.empty() && !g_fsWords.empty()) return true;
    std::string e1, e2;
    auto vs = vk::compile_glsl(vertex_source().c_str(), true, &e1);
    auto fs = vs.empty() ? std::vector<uint32_t>{} : vk::compile_glsl(fragment_source().c_str(), false, &e2);
    if (vs.empty() || fs.empty() || !e1.empty() || !e2.empty()) {
        LOG("[vr handheld] shader failed to compile: %s", (e1.empty() ? e2 : e1).c_str());
        return false;
    }
    if (vr_mesh_buffer::wanted() && !g_vertices && !(g_vertices = vr_mesh_buffer::make(vertex_data(), "handheld GamePad")))
        return false;
    g_vsWords = std::move(vs), g_fsWords = std::move(fs);
    return true;
}

VkShaderModule module(const std::vector<uint32_t>& words) {
    if (words.empty()) return VK_NULL_HANDLE;
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = words.size() * 4;
    ci.pCode = words.data();
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(R.device, &ci, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    return m;
}

bool ensure_layout() {
    if (g_layout) return true;
    VkDescriptorSetLayoutBinding b[2]{};
    for (int i = 0; i < 2; ++i) {  // (0 the screen's picture, 1 the face's)
        b[i].binding = uint32_t(i);
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = 2;
    dl.pBindings = b;
    if (vkCreateDescriptorSetLayout(R.device, &dl, nullptr, &g_setLayout) != VK_SUCCESS) return false;
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Params)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &g_setLayout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(R.device, &pl, nullptr, &g_layout) != VK_SUCCESS) return false;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0;
    return vkCreateSampler(R.device, &si, nullptr, &g_sampler) == VK_SUCCESS;
}

// the winding seen as front: the mesh is counter-clockwise from outside in a y-up view, and the projection below
// draws it upright (world up at the picture's top), so it stays counter-clockwise on the picture, which is what
// Vulkan's VK_FRONT_FACE_COUNTER_CLOCKWISE means (its area sign is taken in framebuffer coordinates, y down).
// (2026-11-21, a tester's video and report: "the side with all the buttons and designs are on the back", the menu
// never seen on it. It was clockwise since the device was made: the faces towards the eye were culled and the ones
// facing away drawn, so the device showed its inside, the back's brown and the bezel's edges, and the screen only from
// behind. Proved on the GPU: the renderer smoke's facing check, front and back pixels read back.)
// WWHD_VR_HANDHELD_CULL=cw / none: the old winding / no culling (test aids)
VkCullModeFlags cull_mode(VkFrontFace& front) {
    static const int mode = [] {
        const char* e = std::getenv("WWHD_VR_HANDHELD_CULL");
        const int m = e && !std::strcmp(e, "cw") ? 1 : e && !std::strcmp(e, "none") ? 2 : 0;
        if (m) LOG("[vr handheld] WWHD_VR_HANDHELD_CULL=%s", e);
        return m;
    }();
    front = mode == 1 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    return mode == 2 ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
}

// (any thread, under g_pipeMu: vkCreateGraphicsPipelines and the pipeline cache are thread-safe) the pipeline for `format`,
// not kept yet; `worker`: off the render thread (the stutter trace is the render thread's)
VkPipeline make_pipeline(VkFormat format, bool worker) {
    if (!compile_words()) return VK_NULL_HANDLE;
    VkShaderModule vs = module(g_vsWords), fs = vs ? module(g_fsWords) : VK_NULL_HANDLE;
    VkPipeline result = VK_NULL_HANDLE;
    if (vs && fs) {
        VkPipelineShaderStageCreateInfo stages[2]{};
        for (int i = 0; i < 2; ++i) {
            stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
            stages[i].module = i ? fs : vs;
            stages[i].pName = "main";
        }
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vr_mesh_buffer::Input input;
        if (g_vertices) input.fill(vi, 4);
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = cull_mode(rs.frontFace);
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend{};
        blend.colorWriteMask = 15;
        VkPipelineColorBlendStateCreateInfo bs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        bs.attachmentCount = 1;
        bs.pAttachments = &blend;
        // the pass's depth: the touching hand's shape in it (nearer larger, cleared to 0, the far end); the device drawn
        // only where it is nearer than that hand. Not written: its parts keep their far-to-near order
        VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        dss.depthTestEnable = VK_TRUE;
        dss.depthWriteEnable = VK_FALSE;
        dss.depthCompareOp = VK_COMPARE_OP_GREATER;
        VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 2;
        ds.pDynamicStates = states;
        VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &format;
        rendering.depthAttachmentFormat = kDepthFormat;
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        pipeline_targets(ci, rendering);
        ci.stageCount = 2;
        ci.pStages = stages;
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vp;
        ci.pRasterizationState = &rs;
        ci.pMultisampleState = &ms;
        ci.pDepthStencilState = &dss;
        ci.pColorBlendState = &bs;
        ci.pDynamicState = &ds;
        ci.layout = g_layout;
        const VkResult r = worker ? vkCreateGraphicsPipelines(R.device, R.pipelineCache, 1, &ci, nullptr, &result)
                                  : stutter::create_graphics(R.frame, "vr_handheld_pipeline", R.device, R.pipelineCache, 1,
                                                             &ci, nullptr, &result);
        if (r != VK_SUCCESS) result = VK_NULL_HANDLE;
    }
    if (vs) vkDestroyShaderModule(R.device, vs, nullptr);
    if (fs) vkDestroyShaderModule(R.device, fs, nullptr);
    if (!result) {
        LOG("[vr handheld] pipeline not made (format %u): the handheld GamePad is not drawn", unsigned(format));
        return VK_NULL_HANDLE;
    }
    if (g_mesh.v.empty()) g_mesh = vr::handheld::build_mesh();
    LOG("[vr handheld] pipeline made (format %u, %zu vertices%s)", unsigned(format), g_mesh.v.size(),
        worker ? ", on a worker thread ahead of the first pull-out" : "");
    return result;
}
// (render thread) the pipeline for `format`: made ahead, or made here (a format not made ahead: the desktop window's).
// Null while the worker is still making them: the device isn't drawn that frame, nothing waits
VkPipeline pipeline(VkFormat format) {
    if (g_warm.load() == 1) {
        std::unique_lock<std::mutex> lock(g_pipeMu, std::try_to_lock);
        if (!lock.owns_lock()) return VK_NULL_HANDLE;
        if (auto it = g_pipelines.find(uint32_t(format)); it != g_pipelines.end()) return it->second;
        return VK_NULL_HANDLE;
    }
    std::lock_guard<std::mutex> lock(g_pipeMu);
    if (auto it = g_pipelines.find(uint32_t(format)); it != g_pipelines.end()) return it->second;
    VkPipeline result = make_pipeline(format, false);
    if (!result) {
        g_failed = true;
        return VK_NULL_HANDLE;
    }
    g_pipelines.emplace(uint32_t(format), result);
    return result;
}

VkImageView view_of(VkImage image, VkFormat format) {
    VkImageView& view = g_views[image];
    if (!view) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(R.device, &vi, nullptr, &view) != VK_SUCCESS) view = VK_NULL_HANDLE;
    }
    return view;
}

bool srgb(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

// ---- the face's picture (vr_handheld_skin.h, the owner's mockup): painted once on a thread of its own (not the render
// thread's work), then uploaded once by the render thread into an image of its own (sRGB: sampled as linear). Until it
// is there the device draws in its materials' colours
std::atomic<int> g_skinState{0};  // 0 not started, 1 painting, 2 painted, 3 uploaded, 4 failed
vr::handheld::Skin g_skinPixels;  // (written by the painting thread before state 2; read by the render thread after)
VkImage g_skinImage = VK_NULL_HANDLE;
VkDeviceMemory g_skinMemory = VK_NULL_HANDLE;
VkImageView g_skinView = VK_NULL_HANDLE;
// the face's text in the game's system font (vr::canvas::text: its pixel height, a light bold); the offline render
// draws it the same way
void skin_text(vr::canvas::Canvas& c, const char* s, float cx, float cy, float h, vr::canvas::Colour col) {
    vr::canvas::text(c, s, cx, cy, h * 1.35f, col, vr::canvas::Face::Ui, std::max(0.0f, h * 0.06f));
}
void start_skin() {
    int expect = 0;
    if (!g_skinState.compare_exchange_strong(expect, 1)) return;
    std::thread([] {
        vr_mesh_buffer::name_worker("VR tablet face");
        const auto t0 = std::chrono::steady_clock::now();
        // (optional) the owner's plaque picture next to the executable (kept out of the repository: vr_handheld_skin.h)
        vr::handheld::PlaqueImage plaque;
        const std::string plaquePath = host::exe_dir() + "/handheld/plaque.png";
        if (std::ifstream file(plaquePath, std::ios::binary); file) {
            try {
                std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
                const auto png = guestmods::hud::decode_png(bytes);
                plaque.width = int(png.width), plaque.height = int(png.height), plaque.rgba = png.rgba;
                LOG("[vr handheld] the plaque's picture: handheld/plaque.png (%dx%d)", plaque.width, plaque.height);
            } catch (...) {
                LOG("[vr handheld] handheld/plaque.png could not be read: the plaque painted");
            }
        }
        g_skinPixels = vr::handheld::paint_skin(vr::handheld::kSkinWidth, skin_text, {}, {}, plaque.width ? &plaque : nullptr);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        LOG("[vr handheld] face painted (%dx%d, the font %s) in %.0f ms on its own thread", g_skinPixels.width,
            g_skinPixels.height, vr::canvas::have_font() ? "found" : "missing: no text", ms);
        g_skinState.store(2, std::memory_order_release);
    }).detach();
}
// (2026-12-09, View::overlay) VR's copy of the treasure chart (vr/vr_chart_copy.h) in an image of its own, the screen's
// shape, display-encoded values as the GamePad picture holds them (an sRGB format when the picture's is one); a new
// chart picture copied in when its generation changes (render thread, before the pass). Its view once it holds one
VkImage g_chartImage = VK_NULL_HANDLE;
VkDeviceMemory g_chartMemory = VK_NULL_HANDLE;
VkImageView g_chartView = VK_NULL_HANDLE;
uint64_t g_chartGeneration = 0, g_chartRequest = 0;
bool g_chartFailed = false, g_chartWritten = false;
VkImageView chart_picture(VkCommandBuffer cmd, bool srgbPicture) {
    if (g_chartFailed) return VK_NULL_HANDLE;
    vr::chart_copy::Picture pic;
    const bool fresh = vr::chart_copy::latest(pic, g_chartGeneration);
    if (!fresh) return g_chartWritten ? g_chartView : VK_NULL_HANDLE;
    auto fail = [](const char* why) {
        LOG("[vr handheld] the chart copy's image not made (%s): the GamePad picture shown instead", why);
        g_chartFailed = true;
        return VkImageView(VK_NULL_HANDLE);
    };
    if (!g_chartImage) {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = srgbPicture ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = {vr::chart_copy::kWidth, vr::chart_copy::kHeight, 1};
        ii.mipLevels = ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (vkCreateImage(R.device, &ii, nullptr, &g_chartImage) != VK_SUCCESS) return fail("image");
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(R.device, g_chartImage, &req);
        VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mi.allocationSize = req.size;
        mi.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (vkAllocateMemory(R.device, &mi, nullptr, &g_chartMemory) != VK_SUCCESS ||
            vkBindImageMemory(R.device, g_chartImage, g_chartMemory, 0) != VK_SUCCESS)
            return fail("memory");
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = g_chartImage;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = ii.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(R.device, &vi, nullptr, &g_chartView) != VK_SUCCESS) return fail("view");
    }
    const UploadSlice up = allocate_upload(pic.rgba.size(), 16);
    if (!up.mapped) return g_chartWritten ? g_chartView : VK_NULL_HANDLE;  // (no upload space this frame: the next one)
    std::memcpy(up.mapped, pic.rgba.data(), pic.rgba.size());
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = g_chartWritten ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcAccessMask = g_chartWritten ? VK_ACCESS_SHADER_READ_BIT : 0;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = g_chartImage;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    record::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &b);
    VkBufferImageCopy region{};
    region.bufferOffset = up.offset;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {vr::chart_copy::kWidth, vr::chart_copy::kHeight, 1};
    record::vkCmdCopyBufferToImage(cmd, up.buffer, g_chartImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    record::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &b);
    g_chartWritten = true;
    g_chartGeneration = pic.generation, g_chartRequest = pic.request;
    return g_chartView;
}

// (render thread, before the pass) the painted face into its image, once: the copy recorded in cmd. True once it is there
bool upload_skin(VkCommandBuffer cmd) {
    const int state = g_skinState.load(std::memory_order_acquire);
    if (state == 3) return true;
    if (state != 2) return false;
    auto fail = [](const char* why) {
        LOG("[vr handheld] face not uploaded (%s): drawn in plain colours", why);
        g_skinState.store(4, std::memory_order_release);
        return false;
    };
    const vr::handheld::Skin& sk = g_skinPixels;
    if (sk.width <= 0 || sk.height <= 0 || sk.rgba.size() < size_t(sk.width) * sk.height * 4) return fail("no picture");
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_SRGB;
    ii.extent = {uint32_t(sk.width), uint32_t(sk.height), 1};
    ii.mipLevels = ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(R.device, &ii, nullptr, &g_skinImage) != VK_SUCCESS) return fail("image");
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(R.device, g_skinImage, &req);
    VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mi.allocationSize = req.size;
    mi.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(R.device, &mi, nullptr, &g_skinMemory) != VK_SUCCESS ||
        vkBindImageMemory(R.device, g_skinImage, g_skinMemory, 0) != VK_SUCCESS)
        return fail("memory");
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = g_skinImage;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = ii.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(R.device, &vi, nullptr, &g_skinView) != VK_SUCCESS) return fail("view");
    const UploadSlice up = allocate_upload(sk.rgba.size(), 16);
    if (!up.mapped) return fail("upload space");
    std::memcpy(up.mapped, sk.rgba.data(), sk.rgba.size());
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = g_skinImage;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    record::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &b);
    VkBufferImageCopy region{};
    region.bufferOffset = up.offset;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = ii.extent;
    record::vkCmdCopyBufferToImage(cmd, up.buffer, g_skinImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    record::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &b);
    LOG("[vr handheld] face uploaded (%dx%d)", sk.width, sk.height);
    g_skinPixels = {};  // (the picture is in its image now)
    g_skinState.store(3, std::memory_order_release);
    return true;
}

// column-major 4x4 matrices (GLSL's order)
struct Mat4 { float m[16]; };
Mat4 mul(const Mat4& a, const Mat4& b) {
    Mat4 r{};
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += a.m[k * 4 + row] * b.m[c * 4 + k];
            r.m[c * 4 + row] = s;
        }
    return r;
}
// a pose (and a uniform scale) as a matrix: rotation, then translation
Mat4 pose_matrix(const vr::Pose& p, float scale) {
    const vr::Vec3 x = vr::rotate(p.orientation, {scale, 0, 0}), y = vr::rotate(p.orientation, {0, scale, 0}),
                   z = vr::rotate(p.orientation, {0, 0, scale});
    return {{x.x, x.y, x.z, 0, y.x, y.y, y.z, 0, z.x, z.y, z.z, 0, p.position.x, p.position.y, p.position.z, 1}};
}
// OpenXR's asymmetric field of view as a Vulkan projection: x right, y down; depth kNear over the distance (nearer
// larger, 1 at kNear, towards 0 far away; nearer than kNear and behind the eye clipped): the touching hand's shape and
// the device in one depth
Mat4 projection(const vr::Fov& f) {
    const float l = std::tan(f.left), r = std::tan(f.right), u = std::tan(f.up), d = std::tan(f.down);
    Mat4 p{};
    p.m[0] = 2.0f / (r - l);
    p.m[8] = (r + l) / (r - l);
    p.m[5] = -2.0f / (u - d);
    p.m[9] = -(u + d) / (u - d);
    p.m[10] = 0.0f;
    p.m[14] = kNear;  // z = kNear, w = -view z: depth kNear / distance
    p.m[11] = -1.0f;
    return p;
}
// the pass's depth image, at least w x h (made again larger when a larger part is drawn)
bool ensure_depth(uint32_t w, uint32_t h) {
    if (g_depthView && w <= g_depthW && h <= g_depthH) return true;
    if (g_depthView) {
        // (a larger one: the old one may still be in use by frames in flight; kept, a few MB, the rare case)
        g_depthView = VK_NULL_HANDLE, g_depthImage = VK_NULL_HANDLE, g_depthMemory = VK_NULL_HANDLE;
    }
    const uint32_t W = std::max(w, g_depthW), H = std::max(h, g_depthH);
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = kDepthFormat;
    ii.extent = {W, H, 1};
    ii.mipLevels = ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(R.device, &ii, nullptr, &g_depthImage) != VK_SUCCESS) return g_depthImage = VK_NULL_HANDLE, false;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(R.device, g_depthImage, &req);
    VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mi.allocationSize = req.size;
    mi.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(R.device, &mi, nullptr, &g_depthMemory) != VK_SUCCESS ||
        vkBindImageMemory(R.device, g_depthImage, g_depthMemory, 0) != VK_SUCCESS) {
        LOG("[vr handheld] the pass's depth (%ux%u) not made: the device is not drawn", W, H);
        return false;
    }
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = g_depthImage;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = kDepthFormat;
    vi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(R.device, &vi, nullptr, &g_depthView) != VK_SUCCESS) return g_depthView = VK_NULL_HANDLE, false;
    g_depthW = W, g_depthH = H;
    LOG("[vr handheld] the pass's depth made (%ux%u, 16-bit): the touching hand's shape in front of the device", W, H);
    return true;
}

}  // namespace

void want_prewarm() { g_warmWanted.store(true, std::memory_order_relaxed); }

void prewarm(VkFormat format) {
    if (!g_warmWanted.load(std::memory_order_relaxed) || g_warm.load() != 0) return;
    if (g_failed || !R.device || R.renderPasses || !ensure_layout()) return;
    g_warm = 1;
    start_skin();  // (the face: painted on its own thread)
    vr_god_hands_draw::prewarm_depth(format, kDepthFormat);  // (the touching hand's shape in the pass's depth)
    std::thread([format] {
        vr_mesh_buffer::name_worker("VR tablet pipe");
        const auto t0 = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(g_pipeMu);
            if (!g_pipelines.count(uint32_t(format)))
                if (VkPipeline p = make_pipeline(format, true)) g_pipelines.emplace(uint32_t(format), p);
        }
        LOG("[vr handheld] made ahead on a worker thread in %.0f ms (shaders, mesh, pipeline): no render-thread wait at "
            "the first pull-out",
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        g_warm = 2;
    }).detach();
}

bool available(const Surface* screen, VkFormat target) {
    if (g_failed || !R.device || R.renderPasses || !screen || !screen->image || !screen->view) return false;
    if (!(screen->usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return false;
    const auto& src = format_properties(screen->fmt.pixel);
    const auto& dst = format_properties(target);
    return (src.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) &&
           (src.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) &&
           (dst.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
}

bool draw(VkCommandBuffer cmd, VkImage target, VkFormat format, VkExtent2D rect, const vr::xr::EyeView& eye,
          const vr::handheld::View& device, Surface* screen, VkExtent2D shown, bool hole) {
    const VkViewport viewport{0, 0, float(rect.width), float(rect.height), 0, 1};
    return draw_in(cmd, target, format, rect, viewport, VkRect2D{{0, 0}, rect}, eye, device, screen, shown, VK_NULL_HANDLE, hole);
}

Stats take_stats() {
    const Stats s = g_stats;
    g_stats = {};
    return s;
}

bool draw_in(VkCommandBuffer cmd, VkImage target, VkFormat format, VkExtent2D extent, const VkViewport& viewport,
             const VkRect2D& scissor, const vr::xr::EyeView& eye, const vr::handheld::View& device, Surface* screen,
             VkExtent2D shown, VkImageView targetView, bool hole) {
    const auto t0 = std::chrono::steady_clock::now();
    const VkExtent2D rect = extent;
    if (!device.visible || !rect.width || !rect.height || !scissor.extent.width || !scissor.extent.height ||
        !available(screen, format) || !ensure_layout())
        return false;
    if (!ensure_depth(uint32_t(scissor.offset.x) + scissor.extent.width, uint32_t(scissor.offset.y) + scissor.extent.height))
        return false;
    VkPipeline p = pipeline(format);
    // (a view of its own given (the desktop window's swapchain image), else one made and kept for the headset's images)
    VkImageView view = p ? (targetView ? targetView : view_of(target, format)) : VK_NULL_HANDLE;
    if (!view) return false;
    start_skin();  // (the face's picture: painted once on its own thread)
    const bool skinReady = upload_skin(cmd);
    // (2026-12-09, View::overlay: VR's copy of the treasure chart, decoupled from the game's screens) the chart picture
    // VR composed (vr/vr_chart_copy.h) filling the screen, with the close button; the GamePad picture with the close
    // button until the first one is ready (a few milliseconds after the tap)
    float crop[4] = {0, 0, 0, 0};
    bool overlay = false;
    VkImageView screenView = screen->view;
    if (device.overlay && (device.held || device.docked)) {
        overlay = true;
        const VkFormat pf = screen->fmt.pixel;
        if (VkImageView chart = chart_picture(cmd, pf == VK_FORMAT_R8G8B8A8_SRGB || pf == VK_FORMAT_B8G8R8A8_SRGB ||
                                                       pf == VK_FORMAT_A8B8G8R8_SRGB_PACK32);
            chart && g_chartRequest == vr::chart_copy::requested()) {  // (the chart now open, not the one before)
            screenView = chart;
            crop[0] = crop[1] = 1.0f;  // (the whole image)
        } else {
            const uint32_t sw0 = shown.width ? shown.width : screen->extent.width, sh0 = shown.height ? shown.height : screen->extent.height;
            crop[0] = float(sw0) / float(std::max(1u, screen->extent.width)), crop[1] = float(sh0) / float(std::max(1u, screen->extent.height));
        }
    }
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = R.descriptorPool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g_setLayout;
    if (vkAllocateDescriptorSets(R.device, &ai, &set) != VK_SUCCESS) return false;
    transition_image(screen, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                     VK_ACCESS_SHADER_READ_BIT);
    // (binding 1, the face's picture: the screen's image stands in until it is there, flags.w 0: not sampled)
    VkDescriptorImageInfo info[2] = {{g_sampler, screenView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                     {g_sampler, skinReady ? g_skinView : screen->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkWriteDescriptorSet write[2]{};
    for (int i = 0; i < 2; ++i) {
        write[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write[i].dstSet = set;
        write[i].dstBinding = uint32_t(i);
        write[i].descriptorCount = 1;
        write[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write[i].pImageInfo = &info[i];
    }
    vkUpdateDescriptorSets(R.device, 2, write, 0, nullptr);
    // the eye picture's writes (the blit or the upscaler, just before) before this pass's
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = target;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    record::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    // the depth: its last pass's tests and writes done before this one clears it
    VkImageMemoryBarrier db{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    db.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;  // (cleared: what was in it doesn't matter)
    db.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    db.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    db.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    db.srcQueueFamilyIndex = db.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    db.image = g_depthImage;
    db.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    record::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &db);
    VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    attachment.imageView = view;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;  // (over the eye picture)
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingAttachmentInfo depthAttachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    depthAttachment.imageView = g_depthView;
    depthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;  // (this pass's only)
    depthAttachment.clearValue.depthStencil = {0.0f, 0};         // (the far end: nothing in front of the device)
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = scissor;  // (the part drawn: the depth covers it)
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    rendering.pDepthAttachment = &depthAttachment;
    begin_pass(cmd, rendering, [&] {
        PassBegin pb = color_pass(format, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        pb.formats.depth = kDepthFormat;
        return pb;
    });
    pass_state().rendering = true;
    pass_state().tracked = false;
    record::vkCmdSetViewport(cmd, 0, 1, &viewport);
    record::vkCmdSetScissor(cmd, 0, 1, &scissor);
    const Mat4 eyeVp = mul(projection(eye.fov), pose_matrix(vr::inverse(eye.pose), 1.0f));
    // the touching hand's shape first, into the depth only (Link's open hand where his touching hand is drawn: the
    // owner's choice, 2026-11-22, "Yes, add it"): the device is hidden behind it, drawn in front of all else
    ++g_stats.passes;
    // (his hand joint as the game drew it: the shape exactly over his hand; none drawn lately, no hole)
    if (hole && device.proxy) {
        Mat4 hand{};
        int model = 0;  // (his arm the joint is: the shape the game draws there)
        if (vr::handheld::drawn_hand(device.proxySide, hand.m, 0.1f, &model) &&
            vr_god_hands_draw::depth_shape(cmd, format, kDepthFormat, mul(eyeVp, hand).m, device.proxyFist, model))
            ++g_stats.holes;
        else
            ++g_stats.notReady;
    }
    record::vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    if (g_vertices) {
        const VkDeviceSize offset = 0;
        record::vkCmdBindVertexBuffers(cmd, 0, 1, &g_vertices, &offset);
    }
    record::vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 0, 1, &set, 0, nullptr);
    Params params{};
    const Mat4 mvp = mul(eyeVp, pose_matrix(device.pose, device.scale));
    std::memcpy(params.mvp, mvp.m, sizeof mvp.m);
    const vr::Vec3 light = vr::rotate(vr::conjugate(device.pose.orientation), vr::normalize(vr::Vec3{0.3f, 1.0f, 0.5f}));
    params.light[0] = light.x, params.light[1] = light.y, params.light[2] = light.z;
    params.touch[0] = device.u, params.touch[1] = device.v;
    params.touch[2] = device.touching ? 2.0f : device.hover ? 1.0f : 0.0f;
    params.touch[3] = std::clamp(1.0f - device.distance / vr::handheld::Touch::kHover, 0.0f, 1.0f);
    params.flags[0] = srgb(format) ? 1.0f : 0.0f;
    params.flags[1] = device.held || device.docked ? (overlay ? 2.0f : 1.0f) : 0.0f;  // (lit once in the hand, or docked)
    params.flags[2] = device.aligned ? 1.0f : 0.0f;
    params.flags[3] = skinReady ? 1.0f : 0.0f;
    const uint32_t sw = shown.width ? shown.width : screen->extent.width, sh = shown.height ? shown.height : screen->extent.height;
    params.uvs[0] = float(sw) / float(std::max(1u, screen->extent.width));
    params.uvs[1] = float(sh) / float(std::max(1u, screen->extent.height));
    if (overlay) params.uvs[0] = crop[0], params.uvs[1] = crop[1], params.uvs[2] = crop[2], params.uvs[3] = crop[3];
    record::vkCmdPushConstants(cmd, g_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(params), &params);
    // the parts far to near from this eye (the slab's screen right after the slab)
    const vr::Vec3 eyeLocal = vr::transform(vr::inverse(device.pose), eye.pose.position) * (1.0f / std::max(device.scale, 0.01f));
    // (the slab and the parts standing on its face: the bezel's bars, the D-pad, the buttons)
    std::vector<const vr::handheld::MeshPart*> parts{&g_mesh.slab};
    for (const auto& r : g_mesh.raised) parts.push_back(&r);
    std::sort(parts.begin(), parts.end(), [&](const vr::handheld::MeshPart* a, const vr::handheld::MeshPart* c) {
        return vr::length(a->centre - eyeLocal) > vr::length(c->centre - eyeLocal);
    });
    for (const vr::handheld::MeshPart* part : parts) {
        record::vkCmdDraw(cmd, uint32_t(part->count), 1, uint32_t(part->first), 0);
        if (part == &g_mesh.slab) record::vkCmdDraw(cmd, uint32_t(g_mesh.screen.count), 1, uint32_t(g_mesh.screen.first), 0);
    }
    end_pass(cmd);
    pass_state().rendering = false;
    pass_state().tracked = false;
    g_stats.recordUs += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
    return true;
}

int smoke() {
    if (R.renderPasses) {
        LOG("[renderer smoke] handheld GamePad: the device has no dynamic rendering (not drawn there)");
        return 0;
    }
    if (!ensure_layout()) {
        LOG("[renderer smoke] FAIL: handheld GamePad: descriptor or pipeline layout");
        return 1;
    }
    // made ahead as in play (want_prewarm, then prewarm from the render thread): the eyes' format's pipeline on a worker
    // thread, nothing made by the draw that follows; the render thread never waits for it meanwhile
    want_prewarm();
    const auto t0 = std::chrono::steady_clock::now();
    prewarm(VK_FORMAT_R8G8B8A8_UNORM);
    const double startMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    for (int i = 0; i < 600 && g_warm.load() != 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(25));
    bool ahead = false;
    {
        std::lock_guard<std::mutex> lock(g_pipeMu);
        ahead = g_warm.load() == 2 && g_pipelines.count(uint32_t(VK_FORMAT_R8G8B8A8_UNORM));
    }
    LOG("[renderer smoke] %s: handheld GamePad made ahead on a worker (prewarm returned in %.2f ms on the calling thread)",
        ahead && startMs < 20.0 ? "PASS" : "FAIL", startMs);
    if (!ahead || startMs >= 20.0) return 1;
    const VkPipeline p = pipeline(VK_FORMAT_R8G8B8A8_UNORM);
    const VkPipeline q = p ? pipeline(VK_FORMAT_B8G8R8A8_SRGB) : VK_NULL_HANDLE;
    const vr::handheld::Skin sk = vr::handheld::paint_skin(vr::handheld::kSkinWidth, skin_text);
    const bool ok = p && q && sk.width == vr::handheld::kSkinWidth && !sk.rgba.empty();
    LOG("[renderer smoke] %s: handheld GamePad: shaders compiled, pipelines made (%zu vertices), face painted %dx%d",
        ok ? "PASS" : "FAIL", g_mesh.v.size(), sk.width, sk.height);
    return ok ? 0 : 1;
}

void forget_views() {
    if (!g_views.empty()) note_descriptor_targets_destroyed(14);
    for (auto& [image, view] : g_views)
        if (view) vkDestroyImageView(R.device, view, nullptr);
    g_views.clear();
}

}  // namespace gfxvk::vr_handheld_draw
#endif  // WWHD_VR
