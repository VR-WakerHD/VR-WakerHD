// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The rays into a picture: vr_laser_draw.h. Each quad is one draw of two triangles made in the vertex shader (no
// buffers), sampling the laser's picture (vr::laser_pixels, uploaded once into an image of its own), blended over the
// picture premultiplied, as the compositor blends the quad layers. No depth, no culling (a quad seen from either side).
#ifdef WWHD_VR  // (the whole file: a VR build's renderer part)
#include "vr_laser_draw.h"
#include "vr_mesh_buffer.h"

#include "pass.h"
#include "pipeline_trace.h"
#include "shaders.h"
#include "runtime.h"
#include "vr/vr_laser.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gfxvk::vr_laser_draw {
namespace {

struct Params {
    float mvp[16];
    float uv[4];     // the picture's part: u0, v0, u1, v1 (0..1)
    float flags[4];  // srgb target, -, -, -
};
static_assert(sizeof(Params) <= 128, "push constants: 128 bytes at most everywhere");

const char* kVertex = R"glsl(#version 450
layout(push_constant) uniform P { mat4 mvp; vec4 uv; vec4 flags; } pc;
layout(location=0) out vec2 tc;
const vec2 C[6] = vec2[6](vec2(-0.5,-0.5), vec2(0.5,-0.5), vec2(0.5,0.5), vec2(-0.5,-0.5), vec2(0.5,0.5), vec2(-0.5,0.5));
void main() {
 vec2 c = C[gl_VertexIndex];
 // (+Y up on the quad, the picture's rows top-down)
 tc = vec2(mix(pc.uv.x, pc.uv.z, c.x + 0.5), mix(pc.uv.y, pc.uv.w, 0.5 - c.y));
 gl_Position = pc.mvp * vec4(c, 0.0, 1.0);
}
)glsl";

const char* kFragment = R"glsl(#version 450
layout(set=0, binding=0) uniform sampler2D pic;
layout(push_constant) uniform P { mat4 mvp; vec4 uv; vec4 flags; } pc;
layout(location=0) in vec2 tc;
layout(location=0) out vec4 outColor;
void main() {
 vec4 c = texture(pic, tc);
 // (the picture's bytes are what the headset's swapchain is given; an sRGB target encodes what is written, so its
 // colours go in decoded: the window shows the same bytes)
 if (pc.flags.x > 0.5) c.rgb = pow(max(c.rgb, vec3(0.0)), vec3(2.2));
 outColor = c;
}
)glsl";

VkDescriptorSetLayout g_setLayout = VK_NULL_HANDLE;
VkPipelineLayout g_layout = VK_NULL_HANDLE;
VkSampler g_sampler = VK_NULL_HANDLE;
std::mutex g_mu;  // (g_pipelines, g_started: the render thread and the workers)
std::unordered_map<uint32_t, VkPipeline> g_pipelines;
std::unordered_set<uint32_t> g_started;
std::atomic<bool> g_failed{false};
// the shaders' SPIR-V, compiled on a worker thread: 0 not started, 1 compiling, 2 ready, 3 failed
std::atomic<int> g_prep{0};
std::vector<uint32_t> g_vsWords, g_fsWords;
// the laser's picture in an image of its own (render thread): 0 not made, 1 made, 2 failed
int g_picState = 0;
VkImage g_picImage = VK_NULL_HANDLE;
VkDeviceMemory g_picMemory = VK_NULL_HANDLE;
VkImageView g_picView = VK_NULL_HANDLE;

void prepare() {
    std::string e1, e2;
    std::vector<uint32_t> vs = vk::compile_glsl(kVertex, true, &e1);
    std::vector<uint32_t> fs = vk::compile_glsl(kFragment, false, &e2);
    if (vs.empty() || fs.empty() || !e1.empty() || !e2.empty()) {
        LOG("[vr laser] the rays' window shaders failed to compile: %s%s", e1.c_str(), e2.c_str());
        g_prep = 3;
        return;
    }
    g_vsWords = std::move(vs);
    g_fsWords = std::move(fs);
    g_prep = 2;
}

VkShaderModule module_from(const std::vector<uint32_t>& words) {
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
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = 1;
    dl.pBindings = &b;
    if (!g_setLayout && vkCreateDescriptorSetLayout(R.device, &dl, nullptr, &g_setLayout) != VK_SUCCESS) return false;
    if (!g_sampler) {
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.maxLod = 0;
        if (vkCreateSampler(R.device, &si, nullptr, &g_sampler) != VK_SUCCESS) return false;
    }
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Params)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &g_setLayout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    return vkCreatePipelineLayout(R.device, &pl, nullptr, &g_layout) == VK_SUCCESS;
}

// (a worker thread; vkCreateGraphicsPipelines and the pipeline cache are thread-safe)
VkPipeline make_pipeline(VkFormat format) {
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
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend{};
        blend.blendEnable = VK_TRUE;  // premultiplied, as the compositor blends the quad layers
        blend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blend.colorBlendOp = VK_BLEND_OP_ADD;
        blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;  // (the picture's alpha kept: it is opaque)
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
        if (vkCreateGraphicsPipelines(R.device, R.pipelineCache, 1, &ci, nullptr, &result) != VK_SUCCESS) result = VK_NULL_HANDLE;
    }
    if (vs) vkDestroyShaderModule(R.device, vs, nullptr);
    if (fs) vkDestroyShaderModule(R.device, fs, nullptr);
    return result;
}

// the pipeline for `format` if made, else one started on a worker thread (the shaders first; once per format) and
// VK_NULL_HANDLE until it is done: never made on the render thread
VkPipeline pipeline_or_start(VkFormat format) {
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (auto it = g_pipelines.find(uint32_t(format)); it != g_pipelines.end()) return it->second;
        if (!g_started.insert(uint32_t(format)).second) return VK_NULL_HANDLE;
    }
    std::thread([format] {
        vr_mesh_buffer::name_worker("VR laser pipe");
        const auto t0 = std::chrono::steady_clock::now();
        int expected = 0;
        if (g_prep.compare_exchange_strong(expected, 1)) prepare();
        for (int i = 0; i < 400 && g_prep.load() == 1; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        VkPipeline p = g_prep.load() == 2 ? make_pipeline(format) : VK_NULL_HANDLE;
        if (!p) {
            g_failed = true;
            LOG("[vr laser] the rays' window pipeline not made (format %u): the rays aren't drawn in the desktop window",
                unsigned(format));
            return;
        }
        std::lock_guard<std::mutex> lock(g_mu);
        g_pipelines.emplace(uint32_t(format), p);
        LOG("[vr laser] the rays' window pipeline made on a worker thread (format %u) in %.0f ms", unsigned(format),
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }).detach();
    return VK_NULL_HANDLE;
}

// (render thread, before the pass) the laser's picture into its image, once (224 x 32: a copy recorded in cmd)
bool picture(VkCommandBuffer cmd) {
    if (g_picState == 1) return true;
    if (g_picState == 2) return false;
    auto fail = [](const char* why) {
        LOG("[vr laser] the rays' picture not made for the desktop window (%s)", why);
        g_picState = 2;
        return false;
    };
    const std::vector<uint8_t>& px = vr::laser_pixels(false);
    const size_t bytes = size_t(vr::kLaserWidth) * vr::kLaserHeight * 4;
    if (px.size() < bytes) return fail("no picture");
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;  // (the bytes as given: the shader decodes them for an sRGB target)
    ii.extent = {vr::kLaserWidth, vr::kLaserHeight, 1};
    ii.mipLevels = ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(R.device, &ii, nullptr, &g_picImage) != VK_SUCCESS) return fail("image");
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(R.device, g_picImage, &req);
    VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mi.allocationSize = req.size;
    mi.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(R.device, &mi, nullptr, &g_picMemory) != VK_SUCCESS ||
        vkBindImageMemory(R.device, g_picImage, g_picMemory, 0) != VK_SUCCESS)
        return fail("memory");
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = g_picImage;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = ii.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(R.device, &vi, nullptr, &g_picView) != VK_SUCCESS) return fail("view");
    const UploadSlice up = allocate_upload(bytes, 16);
    if (!up.mapped) return fail("upload space");
    std::memcpy(up.mapped, px.data(), bytes);
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = g_picImage;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    record::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &b);
    VkBufferImageCopy region{};
    region.bufferOffset = up.offset;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = ii.extent;
    record::vkCmdCopyBufferToImage(cmd, up.buffer, g_picImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    record::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &b);
    g_picState = 1;
    return true;
}

bool srgb(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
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
// a pose scaled by (sx, sy) on its own X and Y (the quad's size)
Mat4 quad_matrix(const vr::Pose& p, float sx, float sy) {
    const vr::Vec3 x = vr::rotate(p.orientation, {sx, 0, 0}), y = vr::rotate(p.orientation, {0, sy, 0}),
                   z = vr::rotate(p.orientation, {0, 0, 1});
    return {{x.x, x.y, x.z, 0, y.x, y.y, y.z, 0, z.x, z.y, z.z, 0, p.position.x, p.position.y, p.position.z, 1}};
}
Mat4 pose_matrix(const vr::Pose& p) { return quad_matrix(p, 1, 1); }
// the eye's asymmetric field of view as a Vulkan projection (x right, y down, 0..w in front; behind clipped), as the
// Cyclos Hands' pass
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

bool draw_in(VkCommandBuffer cmd, VkImage target, VkImageView targetView, VkFormat format, VkExtent2D extent,
             const VkViewport& viewport, const VkRect2D& scissor, const vr::xr::EyeView& eye, const Quad* quads, int count) {
    if (!quads || count <= 0 || g_failed || !R.device || R.renderPasses || !target || !targetView || !extent.width ||
        !extent.height || !scissor.extent.width || !scissor.extent.height || !ensure_layout())
        return false;
    VkPipeline p = pipeline_or_start(format);
    if (!p || !picture(cmd)) return false;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = R.descriptorPool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g_setLayout;
    if (vkAllocateDescriptorSets(R.device, &ai, &set) != VK_SUCCESS) return false;
    VkDescriptorImageInfo info{g_sampler, g_picView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vkUpdateDescriptorSets(R.device, 1, &write, 0, nullptr);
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
    attachment.imageView = targetView;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = scissor;
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    begin_pass(cmd, rendering, [&] { return color_pass(format, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL); });
    pass_state().rendering = true;
    pass_state().tracked = false;
    record::vkCmdSetViewport(cmd, 0, 1, &viewport);
    record::vkCmdSetScissor(cmd, 0, 1, &scissor);
    record::vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    record::vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 0, 1, &set, 0, nullptr);
    const Mat4 vp = mul(projection(eye.fov), pose_matrix(vr::inverse(eye.pose)));
    for (int i = 0; i < count; ++i) {
        const Quad& q = quads[i];
        if (!(q.width > 0) || !(q.height > 0) || q.w <= 0 || q.h <= 0) continue;
        Params params{};
        const Mat4 mvp = mul(vp, quad_matrix(q.pose, q.width, q.height));
        std::memcpy(params.mvp, mvp.m, sizeof mvp.m);
        params.uv[0] = float(q.x) / float(vr::kLaserWidth);
        params.uv[1] = float(q.y) / float(vr::kLaserHeight);
        params.uv[2] = float(q.x + q.w) / float(vr::kLaserWidth);
        params.uv[3] = float(q.y + q.h) / float(vr::kLaserHeight);
        params.flags[0] = srgb(format) ? 1.0f : 0.0f;
        record::vkCmdPushConstants(cmd, g_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(params), &params);
        record::vkCmdDraw(cmd, 6, 1, 0, 0);
    }
    end_pass(cmd);
    pass_state().rendering = false;
    pass_state().tracked = false;
    return true;
}

}  // namespace gfxvk::vr_laser_draw
#endif  // WWHD_VR
