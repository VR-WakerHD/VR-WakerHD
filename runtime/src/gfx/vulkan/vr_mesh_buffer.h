// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The VR passes' own meshes (the Cyclos Hands, the touching hand's shape, the handheld GamePad) in a vertex buffer.
// (2026-12-11, a Quest 3S player's two logs, jitter walking and turning the head) Their vertex shaders held the whole
// mesh as constant arrays (6,594 and 2,934 vertices). The Adreno driver's compiler never finished the hands' two
// pipelines in either session and took 77 s for the GamePad's: 155 to 195 % of a core, of the three the game may use,
// on threads that carried the render thread's name. On a Quest the meshes are vertex buffers now and the shaders a few
// lines; elsewhere the constants as before. WWHD_VR_MESH_BUFFERS=0/1 overrides
#pragma once
#include "backend.h"
#include "runtime.h"
#include "platform/host.h"
#ifdef __ANDROID__
#include "platform/quest_theater.h"
#endif
#include <cstdlib>
#include <cstring>
#include <exception>
#include <vector>

namespace gfxvk::vr_mesh_buffer {

inline bool wanted() {
    static const bool v = [] {
        if (const char* e = std::getenv("WWHD_VR_MESH_BUFFERS"); e && *e) return *e != '0';
#ifdef __ANDROID__
        return quest_theater::device();
#else
        return false;
#endif
    }();
    return v;
}

// a worker thread's own name in the logs (it inherits the render thread's); 15 characters at most
inline void name_worker([[maybe_unused]] const char* name) {
#ifdef __ANDROID__
    host::set_thread_name(name);
#endif
}

// the mesh in memory the CPU writes once and the GPU reads, kept for the session as the pipelines are. Any thread.
// VK_NULL_HANDLE when it could not be made
inline VkBuffer make(const std::vector<float>& data, const char* what) {
    if (data.empty()) return VK_NULL_HANDLE;
    try {
        const Buffer b = create_buffer(data.size() * sizeof(float), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        std::memcpy(b.mapped, data.data(), data.size() * sizeof(float));
        LOG("[vr] %s: its mesh in a vertex buffer (%zu KB), not in the shader", what, data.size() * sizeof(float) / 1024);
        return b.buffer;
    } catch (const std::exception& e) {
        LOG("[vr] %s: its vertex buffer not made (%s)", what, e.what());
        return VK_NULL_HANDLE;
    }
}

// binding 0 with two attributes of `components` floats each, one after the other (locations 0 and 1). It must outlive
// the pipeline's creation
struct Input {
    VkVertexInputBindingDescription binding{};
    VkVertexInputAttributeDescription attributes[2]{};
    void fill(VkPipelineVertexInputStateCreateInfo& vi, uint32_t components) {
        const VkFormat format = components == 4 ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R32G32B32_SFLOAT;
        const uint32_t size = components * uint32_t(sizeof(float));
        binding = {0, size * 2, VK_VERTEX_INPUT_RATE_VERTEX};
        attributes[0] = {0, 0, format, 0};
        attributes[1] = {1, 0, format, size};
        vi.vertexBindingDescriptionCount = 1;
        vi.pVertexBindingDescriptions = &binding;
        vi.vertexAttributeDescriptionCount = 2;
        vi.pVertexAttributeDescriptions = attributes;
    }
};

}  // namespace gfxvk::vr_mesh_buffer
