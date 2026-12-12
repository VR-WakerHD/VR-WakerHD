// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The God Hands' pass: vr_god_hands_draw.h. The four hand shapes (open and fist, each hand) come from the player's
// game files at start (vr/vr_god_hands.cpp), so the vertex shader is written once they are read, with them as
// constants (no buffers, as the handheld GamePad's pass; on a Quest a vertex buffer: vr_mesh_buffer.h). Each hand is one draw: back faces culled (the inside isn't
// seen), blended over the picture by its opacity (premultiplied), brighter and more opaque at its silhouette (a rim:
// the hand is easy to find, and doesn't hide what's behind its middle). No depth: a layer over the world.
#ifdef WWHD_VR  // (the whole file: a VR build's renderer part)
#include "vr_god_hands_draw.h"
#include "vr_mesh_buffer.h"

#include "pass.h"
#include "pipeline_trace.h"
#include "shaders.h"
#include "runtime.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>
#include <vector>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace gfxvk::vr_god_hands_draw {
namespace {

struct Params {
    float mvp[16];
    float eye[4];     // xyz: the eye in the hand's model space (the rim)
    float light[4];   // xyz: towards the light in the hand's model space
    float flags[4];   // opacity, srgb target, -, -
};
static_assert(sizeof(Params) <= 128, "push constants: 128 bytes at most everywhere");

const char* kFragment = R"glsl(#version 450
layout(location=0) in vec3 n;
layout(location=1) in vec3 p;
layout(location=0) out vec4 outColor;
layout(push_constant) uniform P { mat4 mvp; vec4 eye; vec4 light; vec4 flags; } pc;
void main() {
 vec3 N = normalize(n);
 vec3 V = normalize(pc.eye.xyz - p);
 float facing = abs(dot(N, V));
 float rim = pow(1.0 - facing, 2.0);
 float diff = max(dot(N, normalize(pc.light.xyz)), 0.0);
 vec3 col = vec3(0.62, 0.80, 1.0) * (0.45 + 0.55 * diff) + vec3(0.35, 0.45, 0.55) * rim;
 float a = clamp(pc.flags.x * (0.55 + 0.9 * rim), 0.0, 0.95);
 if (pc.flags.y < 0.5) col = pow(col, vec3(1.0 / 2.2));
 outColor = vec4(col * a, a);
}
)glsl";

VkPipelineLayout g_layout = VK_NULL_HANDLE;
// by target format. (2026-11-24, the owner: "god hands froze my game again": at the turn-on with both grips the render
// thread made this pipeline, 1.9 s, its vertex shader holding every hand shape as constants.) Made ahead on a worker
// thread once a session (prewarm_pipeline, the eyes' format, from the session's first frame), or here for another format
std::mutex g_pipeMu;
std::unordered_map<uint32_t, VkPipeline> g_pipelines;
uint32_t g_pipePending = 0;  // the format being made on the worker (0 none)
std::unordered_map<VkImage, VkImageView> g_views;
std::atomic<bool> g_failed{false};  // (set by the worker too)
int g_first[vr::god_hands::kMeshCount] = {}, g_count[vr::god_hands::kMeshCount] = {};  // each shape's vertices in the shader's arrays
// the shaders' SPIR-V, compiled on a worker thread (prewarm): 0 not started, 1 compiling, 2 ready, 3 failed
std::atomic<int> g_prep{0};
std::vector<uint32_t> g_vsWords, g_fsWords;
VkBuffer g_vertices = VK_NULL_HANDLE;  // (a Quest) the shapes' vertices, written before g_prep is 2

VkShaderModule module_from(const std::vector<uint32_t>& words) {
    if (words.empty()) return VK_NULL_HANDLE;
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = words.size() * 4;
    ci.pCode = words.data();
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(R.device, &ci, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    return m;
}

// the vertex shader with the four shapes as constants (each triangle's points in turn)
std::string vertex_source(const vr::god_hands::Mesh* meshes);
// (a Quest) the same points and normals for the vertex buffer, 6 floats a vertex; sets each shape's range
std::vector<float> vertex_data(const vr::god_hands::Mesh* meshes);
// (worker thread) the hand shapes read, then both shaders compiled; the render thread only makes the pipeline
void prepare() {
    vr_mesh_buffer::name_worker("VR hands shader");
    const auto t0 = std::chrono::steady_clock::now();
    const vr::god_hands::Mesh* meshes = nullptr;
    for (int i = 0; i < 600 && !vr::god_hands::meshes(meshes); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (!meshes) {
        LOG("[vr god hands] shaders not prepared: the hand shapes weren't read");
        g_prep = 3;
        return;
    }
    std::string e1, e2;
    std::vector<uint32_t> vs = vk::compile_glsl(vertex_source(meshes), true, &e1);
    std::vector<uint32_t> fs = vk::compile_glsl(kFragment, false, &e2);
    if (vs.empty() || fs.empty() || !e1.empty() || !e2.empty()) {
        LOG("[vr god hands] shader failed to compile: %s%s", e1.c_str(), e2.c_str());
        g_prep = 3;
        return;
    }
    if (vr_mesh_buffer::wanted() && !(g_vertices = vr_mesh_buffer::make(vertex_data(meshes), "Cyclos Hands"))) {
        g_prep = 3;
        return;
    }
    g_vsWords = std::move(vs);
    g_fsWords = std::move(fs);
    g_prep = 2;
    LOG("[vr god hands] shaders prepared on a worker thread in %.0f ms (no render-thread wait at the first turn-on)",
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

std::vector<float> vertex_data(const vr::god_hands::Mesh* meshes) {
    std::vector<float> out;
    int at = 0;
    for (int k = 0; k < vr::god_hands::kMeshCount; ++k) {
        g_first[k] = at;
        for (const auto& t : meshes[k].tris)
            for (int c = 0; c < 3; ++c, ++at) {
                const vr::Vec3 a = meshes[k].p[t[c]], b = meshes[k].n[t[c]];
                out.insert(out.end(), {float(a.x), float(a.y), float(a.z), float(b.x), float(b.y), float(b.z)});
            }
        g_count[k] = at - g_first[k];
    }
    return out;
}

std::string vertex_source(const vr::god_hands::Mesh* meshes) {
    if (vr_mesh_buffer::wanted())
        return "#version 450\nlayout(push_constant) uniform P_ { mat4 mvp; vec4 eye; vec4 light; vec4 flags; } pc;\n"
               "layout(location=0) in vec3 P;\nlayout(location=1) in vec3 N;\n"
               "layout(location=0) out vec3 n;\nlayout(location=1) out vec3 p;\n"
               "void main() {\n p = P;\n n = N;\n gl_Position = pc.mvp * vec4(P, 1.0);\n}\n";
    std::string pos, nrm;
    int at = 0;
    char buf[128];
    for (int k = 0; k < vr::god_hands::kMeshCount; ++k) {
        g_first[k] = at;
        for (const auto& t : meshes[k].tris)
            for (int c = 0; c < 3; ++c) {
                const vr::Vec3 a = meshes[k].p[t[c]], b = meshes[k].n[t[c]];
                std::snprintf(buf, sizeof buf, "%svec3(%.4f,%.4f,%.4f)", at ? "," : "", double(a.x), double(a.y), double(a.z));
                pos += buf;
                std::snprintf(buf, sizeof buf, "%svec3(%.4f,%.4f,%.4f)", at ? "," : "", double(b.x), double(b.y), double(b.z));
                nrm += buf;
                ++at;
            }
        g_count[k] = at - g_first[k];
    }
    std::snprintf(buf, sizeof buf, "const vec3 P[%d] = vec3[%d](", at, at);
    std::string s = "#version 450\nlayout(push_constant) uniform P_ { mat4 mvp; vec4 eye; vec4 light; vec4 flags; } pc;\n"
                    "layout(location=0) out vec3 n;\nlayout(location=1) out vec3 p;\n";
    s += buf + pos + ");\n";
    std::snprintf(buf, sizeof buf, "const vec3 N[%d] = vec3[%d](", at, at);
    s += buf + nrm + ");\n";
    s += "void main() {\n p = P[gl_VertexIndex];\n n = N[gl_VertexIndex];\n gl_Position = pc.mvp * vec4(p, 1.0);\n}\n";
    return s;
}

bool ensure_layout() {
    if (g_layout) return true;
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Params)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    return vkCreatePipelineLayout(R.device, &pl, nullptr, &g_layout) == VK_SUCCESS;
}

// (any thread: vkCreateGraphicsPipelines and the pipeline cache are thread-safe) the pipeline, not kept anywhere yet;
// `worker`: off the render thread (the stutter trace is the render thread's)
VkPipeline make_pipeline(VkFormat format, bool worker) {
    const auto t0 = std::chrono::steady_clock::now();
    VkShaderModule vs = module_from(g_vsWords), fs = vs ? module_from(g_fsWords) : VK_NULL_HANDLE;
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
        if (g_vertices) input.fill(vi, 3);
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_BACK_BIT;
        // counter-clockwise from outside, and the projection draws upright, so counter-clockwise on the picture too:
        // VK_FRONT_FACE_COUNTER_CLOCKWISE (2026-11-22: it was clockwise, as the handheld GamePad's was, which the renderer
        // smoke proved on the GPU to draw the far side; WWHD_VR_GODHANDS_CULL=cw for the old winding, a test aid)
        static const bool oldWinding = [] {
            const char* e = std::getenv("WWHD_VR_GODHANDS_CULL");
            return e && !std::strcmp(e, "cw");
        }();
        rs.frontFace = oldWinding ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend{};
        blend.blendEnable = VK_TRUE;  // premultiplied: the hand over the picture by its alpha
        blend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blend.colorBlendOp = VK_BLEND_OP_ADD;
        blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;  // (the eye picture's alpha kept: it is opaque)
        blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        blend.alphaBlendOp = VK_BLEND_OP_ADD;
        blend.colorWriteMask = 15;
        VkPipelineColorBlendStateCreateInfo bs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        bs.attachmentCount = 1;
        bs.pAttachments = &blend;
        VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 2;
        ds.pDynamicStates = states;
        VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &format;
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        pipeline_targets(ci, rendering);
        ci.stageCount = 2;
        ci.pStages = stages;
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vp;
        ci.pRasterizationState = &rs;
        ci.pMultisampleState = &ms;
        ci.pColorBlendState = &bs;
        ci.pDynamicState = &ds;
        ci.layout = g_layout;
        const VkResult r = worker ? vkCreateGraphicsPipelines(R.device, R.pipelineCache, 1, &ci, nullptr, &result)
                                  : stutter::create_graphics(R.frame, "vr_god_hands_pipeline", R.device, R.pipelineCache, 1,
                                                             &ci, nullptr, &result);
        if (r != VK_SUCCESS) result = VK_NULL_HANDLE;
    }
    if (vs) vkDestroyShaderModule(R.device, vs, nullptr);
    if (fs) vkDestroyShaderModule(R.device, fs, nullptr);
    if (!result) {
        g_failed = true;
        LOG("[vr god hands] pipeline not made (format %u): the Cyclos Hands aren't drawn", unsigned(format));
        return VK_NULL_HANDLE;
    }
    LOG("[vr god hands] pipeline made (format %u, %d vertices) in %.0f ms%s", unsigned(format),
        g_first[vr::god_hands::kMeshCount - 1] + g_count[vr::god_hands::kMeshCount - 1],
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(),
        worker ? " on a worker thread ahead of the first turn-on" : " on the render thread (the game waited)");
    return result;
}
VkPipeline pipeline(VkFormat format) {
    {
        std::lock_guard<std::mutex> lock(g_pipeMu);
        if (auto it = g_pipelines.find(uint32_t(format)); it != g_pipelines.end()) return it->second;
        if (g_pipePending == uint32_t(format)) return VK_NULL_HANDLE;  // (being made on its worker: not drawn yet, not waited for)
    }
    VkPipeline p = make_pipeline(format, false);
    if (p) {
        std::lock_guard<std::mutex> lock(g_pipeMu);
        g_pipelines.emplace(uint32_t(format), p);
    }
    return p;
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

void bind_vertices(VkCommandBuffer cmd) {
    if (!g_vertices) return;
    const VkDeviceSize offset = 0;
    record::vkCmdBindVertexBuffers(cmd, 0, 1, &g_vertices, &offset);
}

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
Mat4 pose_matrix(const vr::Pose& p, float scale) {
    const vr::Vec3 x = vr::rotate(p.orientation, {scale, 0, 0}), y = vr::rotate(p.orientation, {0, scale, 0}),
                   z = vr::rotate(p.orientation, {0, 0, scale});
    return {{x.x, x.y, x.z, 0, y.x, y.y, y.z, 0, z.x, z.y, z.z, 0, p.position.x, p.position.y, p.position.z, 1}};
}
// the eye's asymmetric field of view as a Vulkan projection (x right, y down, 0..w in front; behind clipped)
Mat4 projection(const vr::Fov& f) {
    const float l = std::tan(f.left), r = std::tan(f.right), u = std::tan(f.up), d = std::tan(f.down);
    Mat4 p{};
    p.m[0] = 2.0f / (r - l);
    p.m[8] = (r + l) / (r - l);
    p.m[5] = -2.0f / (u - d);
    p.m[9] = -(u + d) / (u - d);
    p.m[10] = -0.5f;
    p.m[11] = -1.0f;
    return p;
}

}  // namespace

void prewarm() {
    int expected = 0;
    if (g_prep.compare_exchange_strong(expected, 1)) std::thread(prepare).detach();
}
bool prepared() { return g_prep.load() == 2; }

namespace {
// (the desktop window's format: never made on the render thread, 1.9 s there) the pipeline for `format` if made, else
// one started on a worker thread (once per format) and VK_NULL_HANDLE until it is done
VkPipeline pipeline_or_start(VkFormat format) {
    static std::unordered_set<uint32_t> started;
    {
        std::lock_guard<std::mutex> lock(g_pipeMu);
        if (auto it = g_pipelines.find(uint32_t(format)); it != g_pipelines.end()) return it->second;
        if (!started.insert(uint32_t(format)).second) return VK_NULL_HANDLE;
    }
    LOG("[vr god hands] pipeline for the desktop window (format %u) being made on a worker thread", unsigned(format));
    std::thread([format] {
        vr_mesh_buffer::name_worker("VR hands window");
        VkPipeline p = make_pipeline(format, true);
        if (!p) return;
        std::lock_guard<std::mutex> lock(g_pipeMu);
        if (!g_pipelines.emplace(uint32_t(format), p).second) vkDestroyPipeline(R.device, p, nullptr);
    }).detach();
    return VK_NULL_HANDLE;
}
}  // namespace

bool draw(VkCommandBuffer cmd, VkImage target, VkFormat format, VkExtent2D rect, const vr::xr::EyeView& eye,
          const vr::god_hands::View& v, unsigned hands) {
    if (!rect.width || !rect.height) return false;
    return draw_in(cmd, target, format, rect, {0, 0, float(rect.width), float(rect.height), 0, 1}, {{0, 0}, rect}, eye, v,
                   hands, VK_NULL_HANDLE, false);
}

bool draw_in(VkCommandBuffer cmd, VkImage target, VkFormat format, VkExtent2D extent, const VkViewport& viewport,
             const VkRect2D& scissor, const vr::xr::EyeView& eye, const vr::god_hands::View& v, unsigned hands,
             VkImageView targetView, bool workerOnly) {
    if (!v.visible || g_failed || !R.device || R.renderPasses || !extent.width || !extent.height || !scissor.extent.width ||
        !scissor.extent.height)
        return false;
    if (!((hands & 1u) && v.shown[0]) && !((hands & 2u) && v.shown[1])) return true;  // (none of these to draw)
    const vr::god_hands::Mesh* meshes = nullptr;
    prewarm();  // (started at the Free Roam Camera's entry already; drawn once ready, never waited for)
    if (g_prep.load() != 2 || !vr::god_hands::meshes(meshes) || !ensure_layout()) return false;
    VkPipeline p = workerOnly ? pipeline_or_start(format) : pipeline(format);
    VkImageView view = !p ? VK_NULL_HANDLE : targetView ? targetView : view_of(target, format);
    if (!view) return false;
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = target;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    record::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    attachment.imageView = view;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = scissor;  // (the whole eye image for the eyes; the part shown in the desktop window)
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    begin_pass(cmd, rendering, [&] { return color_pass(format, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL); });
    pass_state().rendering = true;
    pass_state().tracked = false;
    record::vkCmdSetViewport(cmd, 0, 1, &viewport);
    record::vkCmdSetScissor(cmd, 0, 1, &scissor);
    record::vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    bind_vertices(cmd);
    const Mat4 vp = mul(projection(eye.fov), pose_matrix(vr::inverse(eye.pose), 1.0f));
    // the farther hand first (blended: the nearer one over it)
    int order[2] = {0, 1};
    if (vr::length(v.pose[1].position - eye.pose.position) > vr::length(v.pose[0].position - eye.pose.position))
        std::swap(order[0], order[1]);
    for (int h : order) {
        if (!v.shown[h] || !(hands & (1u << h))) continue;
        const int shape = h * 2 + (v.fist[h] ? 1 : 0);
        if (!g_count[shape]) continue;
        Params params{};
        const float scale = v.scale * std::max(v.handScale[h], 0.01f);  // (extended reach: a giant hand far out)
        const Mat4 mvp = mul(vp, pose_matrix(v.pose[h], scale));
        std::memcpy(params.mvp, mvp.m, sizeof mvp.m);
        const vr::Vec3 eyeLocal = vr::transform(vr::inverse(v.pose[h]), eye.pose.position) * (1.0f / std::max(scale, 1e-6f));
        const vr::Vec3 light = vr::rotate(vr::conjugate(v.pose[h].orientation), vr::normalize(vr::Vec3{0.3f, 1.0f, 0.5f}));
        params.eye[0] = eyeLocal.x, params.eye[1] = eyeLocal.y, params.eye[2] = eyeLocal.z;
        params.light[0] = light.x, params.light[1] = light.y, params.light[2] = light.z;
        params.flags[0] = v.opacity;
        params.flags[1] = srgb(format) ? 1.0f : 0.0f;
        record::vkCmdPushConstants(cmd, g_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(params), &params);
        record::vkCmdDraw(cmd, uint32_t(g_count[shape]), 1, uint32_t(g_first[shape]), 0);
    }
    end_pass(cmd);
    pass_state().rendering = false;
    pass_state().tracked = false;
    return true;
}

namespace {
// the depth-only pipelines (the handheld GamePad's pass: its colour format, its depth's): made on a worker thread ahead
// of the device's first draw (prewarm_depth), or here on the render thread for a format nobody asked for ahead
std::mutex g_depthMu;
std::unordered_map<uint64_t, VkPipeline> g_depthPipelines;
uint64_t g_depthPending = 0;  // the key being made on the worker (0 none)
std::atomic<bool> g_depthFailed{false};
// (any thread: vkCreateGraphicsPipelines and the pipeline cache are thread-safe) the pipeline, not kept anywhere yet;
// `worker`: off the render thread (the stutter trace is the render thread's)
VkPipeline make_depth_pipeline(VkFormat format, VkFormat depth, bool worker) {
    VkShaderModule vs = module_from(g_vsWords), fs = vs ? module_from(g_fsWords) : VK_NULL_HANDLE;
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
        if (g_vertices) input.fill(vi, 3);
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;  // (both sides: its nearest surface either way, whatever the mirroring)
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        dss.depthTestEnable = VK_TRUE;
        dss.depthWriteEnable = VK_TRUE;
        dss.depthCompareOp = VK_COMPARE_OP_GREATER;  // (nearer larger: the pass's depth runs from the eye)
        VkPipelineColorBlendAttachmentState blend{};
        blend.colorWriteMask = 0;  // (depth only)
        VkPipelineColorBlendStateCreateInfo bs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        bs.attachmentCount = 1;
        bs.pAttachments = &blend;
        VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 2;
        ds.pDynamicStates = states;
        VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &format;
        rendering.depthAttachmentFormat = depth;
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
                                  : stutter::create_graphics(R.frame, "vr_hand_depth_pipeline", R.device, R.pipelineCache, 1,
                                                             &ci, nullptr, &result);
        if (r != VK_SUCCESS) result = VK_NULL_HANDLE;
    }
    if (vs) vkDestroyShaderModule(R.device, vs, nullptr);
    if (fs) vkDestroyShaderModule(R.device, fs, nullptr);
    if (!result) {
        g_depthFailed = true;
        LOG("[vr handheld] the touching hand's depth pipeline not made (format %u): the device is drawn over it", unsigned(format));
        return VK_NULL_HANDLE;
    }
    LOG("[vr handheld] the touching hand's depth pipeline made (format %u, depth %u%s)", unsigned(format), unsigned(depth),
        worker ? ", on a worker thread ahead of the first pull-out" : "");
    return result;
}
VkPipeline depth_pipeline(VkFormat format, VkFormat depth) {
    const uint64_t key = (uint64_t(format) << 32) | uint64_t(depth);
    {
        std::lock_guard<std::mutex> lock(g_depthMu);
        if (auto it = g_depthPipelines.find(key); it != g_depthPipelines.end()) return it->second;
        if (g_depthPending == key) return VK_NULL_HANDLE;  // (being made on its worker: not waited for)
    }
    VkPipeline p = make_depth_pipeline(format, depth, false);
    if (p) {
        std::lock_guard<std::mutex> lock(g_depthMu);
        g_depthPipelines.emplace(key, p);
    }
    return p;
}

}  // namespace

void prewarm_pipeline(VkFormat format) {
    static std::atomic<bool> started{false};
    if (started.exchange(true) || !R.device || R.renderPasses || !ensure_layout()) return;
    prewarm();
    {
        std::lock_guard<std::mutex> lock(g_pipeMu);
        if (g_pipelines.count(uint32_t(format))) return;
        g_pipePending = uint32_t(format);
    }
    std::thread([format] {
        vr_mesh_buffer::name_worker("VR hands pipe");
        for (int i = 0; i < 400 && g_prep.load() < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(25));
        VkPipeline p = g_prep.load() == 2 ? make_pipeline(format, true) : VK_NULL_HANDLE;
        std::lock_guard<std::mutex> lock(g_pipeMu);
        if (p) g_pipelines.emplace(uint32_t(format), p);
        g_pipePending = 0;  // (failed or not ready: the render thread makes it at the first turn-on, as before)
    }).detach();
}

void prewarm_depth(VkFormat format, VkFormat depth) {
    static std::atomic<bool> started{false};
    if (started.exchange(true) || !R.device || R.renderPasses || !ensure_layout()) return;
    prewarm();
    const uint64_t key = (uint64_t(format) << 32) | uint64_t(depth);
    {
        std::lock_guard<std::mutex> lock(g_depthMu);
        if (g_depthPipelines.count(key)) return;
        g_depthPending = key;
    }
    std::thread([format, depth, key] {
        vr_mesh_buffer::name_worker("VR hands depth");
        // the hand shapes' shaders first (prewarm's worker, about a quarter of a second)
        for (int i = 0; i < 400 && g_prep.load() < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(25));
        VkPipeline p = g_prep.load() == 2 ? make_depth_pipeline(format, depth, true) : VK_NULL_HANDLE;
        std::lock_guard<std::mutex> lock(g_depthMu);
        if (p) g_depthPipelines.emplace(key, p);
        g_depthPending = 0;  // (failed or not ready: the render thread makes it when it is first needed, as before)
    }).detach();
}

bool depth_shape(VkCommandBuffer cmd, VkFormat format, VkFormat depth, const float mvp[16], bool fist, int side) {
    if (g_depthFailed || !R.device || R.renderPasses) return false;
    prewarm();  // (the shapes and shaders on a worker thread: drawn once ready, never waited for)
    const vr::god_hands::Mesh* meshes = nullptr;
    if (g_prep.load() != 2 || !vr::god_hands::meshes(meshes) || !ensure_layout()) return false;
    VkPipeline p = depth_pipeline(format, depth);
    if (!p) return false;
    record::vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    bind_vertices(cmd);
    Params params{};
    std::memcpy(params.mvp, mvp, sizeof params.mvp);
    record::vkCmdPushConstants(cmd, g_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(params), &params);
    // the open hand: the very shape the game draws on that hand joint (his body's own open hand for that side,
    // vr_god_hands.h kDrawnOpenMesh), so the cut-out lies on his drawn hand. (2026-11-23, the headset: "weird double
    // ghost hand", "harder to select things with the red dot": the cut-out was the God Hands' shape, the hands model's G
    // pose with its fingers bent 8 units off his straight ones, a second hand pointing another way beside his real
    // one.) The fist: the God Hands' fist for that side, as before
    const int shape = fist ? (side > 0 ? 3 : 1) : vr::god_hands::kDrawnOpenMesh[side > 0 ? 1 : 0];
    record::vkCmdDraw(cmd, uint32_t(g_count[shape]), 1, uint32_t(g_first[shape]), 0);
    return true;
}

void forget_views() {
    if (!g_views.empty()) note_descriptor_targets_destroyed(15);
    for (auto& [image, view] : g_views)
        if (view) vkDestroyImageView(R.device, view, nullptr);
    g_views.clear();
}

}  // namespace gfxvk::vr_god_hands_draw
#endif  // WWHD_VR
