// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// A guest pipeline's multiview twin: multiview_pipeline.h.
#include "crash_track.h"
#include "multiview_pipeline.h"
#include "platform/host.h"
#include "stereo_switches.h"

#include "backend.h"
#include "runtime.h"
#include "shader_compiler.h"
#include "shaders.h"
#include "spirv_precision.h"
#include "uniform_plan.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace gfxvk::vk::multiview {
namespace {

struct Job {
    std::shared_ptr<const Base> base;
    Stage stages[2];
    std::shared_ptr<Pipeline> out;
    std::chrono::steady_clock::time_point queued{};  // (log only: how long its draws waited for it)
};
std::mutex g_mutex;
std::condition_variable g_wake;
std::deque<Job> g_jobs;
std::thread g_thread;
// (2026-12-08, Quest 3S players' logs, the ghosting at 28-30 fps on 90 Hz: the GPU driver's shader-compiler threads,
// libllvm-qgl.so, spinning at about 160 % of a core in all, the whole session, on the three cores the game may use,
// in every log born right after this builder started; this builder and the motion builder (motion_pipeline.cpp) were the only ones that made pipelines
// without a pipeline cache, and the number of those threads followed the number of such builders) a pipeline cache of
// this builder's own, as the demand compiler has (pipeline_demand.cpp): made when its thread starts, used only by it
// (no other thread touches it: no lock), destroyed when it stops. WWHD_VK_BUILDER_CACHE=0: no cache, as before
VkPipelineCache g_cache = VK_NULL_HANDLE;
bool g_stopping = false;
std::atomic<uint64_t> g_built{0}, g_failed{0};
// (2026-12-18, the Quest audit) the cache's file (set_cache_file; under g_mutex) and, on the builder's thread only, the
// twins built since it was last written. A Quest 3S log (2026-12-18) had 684 pipelines made in the first 10 s (2968
// ms) and 18 draws a frame left out of both eyes while their twins were built: this builder's cache started empty
// every session, so every twin was compiled by the driver again. Seeded from its own file, the driver finds them.
// Written only while no twin waits, at most every 30 s and 3 s after the last build, and when the builder stops:
// all on this thread, never the render thread's (the frame's timing is untouched)
std::string g_cachePath;
size_t g_seeded = 0;
uint64_t g_unsaved = 0;
std::chrono::steady_clock::time_point g_lastBuild{}, g_lastSave{};
// (log only, this thread) every 10 s with builds: the twins' build times, their wait in the queue, the queue's depth
struct Window {
    uint64_t built = 0, failed = 0;
    double buildSum = 0, buildMax = 0, waitSum = 0, waitMax = 0;
    size_t deepest = 0;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
} g_window;
size_t g_deepest = 0;  // (under g_mutex) the queue's depth at its deepest since the last report

void save_cache(const char* why) {
    g_lastSave = std::chrono::steady_clock::now();
    if (!g_cache || !g_unsaved) return;
    std::string path;
    {
        std::lock_guard lock(g_mutex);
        path = g_cachePath;
    }
    if (path.empty()) return;
    size_t size = 0;
    std::vector<uint8_t> bytes;
    if (vkGetPipelineCacheData(R.device, g_cache, &size, nullptr) == VK_SUCCESS && size) {
        bytes.resize(size);
        if (vkGetPipelineCacheData(R.device, g_cache, &size, bytes.data()) != VK_SUCCESS) bytes.clear();
        else bytes.resize(size);
    }
    std::string error;
    const auto t0 = std::chrono::steady_clock::now();
    const size_t n = bytes.size();
    const bool ok = !bytes.empty() && write_side_pipeline_cache(path, std::move(bytes), error);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (ok) {
        LOG("[vulkan multiview] twins' driver cache written (%s): %zu bytes, %llu twins new since the last, %.1f ms on "
            "the twins builder's thread", why, n, (unsigned long long)g_unsaved, ms);
        g_unsaved = 0;
    } else {
        LOG("[vulkan multiview] twins' driver cache not written (%s): %s", why,
            !n ? "no data from the driver" : error.c_str());
        g_unsaved = 0;  // (not retried for the same twins: the next build sets it again)
    }
}

void report(bool force) {
    auto& w = g_window;
    const auto now = std::chrono::steady_clock::now();
    if (!force && now - w.since < std::chrono::seconds(10)) return;
    if (w.built || w.failed) {
        size_t deepest;
        {
            std::lock_guard lock(g_mutex);
            deepest = g_deepest;
            g_deepest = 0;
        }
        const double n = double(std::max<uint64_t>(1, w.built + w.failed));
        LOG("[vulkan multiview] twins built (%.0f s): %llu built, %llu failed; build %.1f ms on average, %.1f ms at most; "
            "waited in the queue %.1f ms on average, %.1f ms at most (its draws left out or per eye meanwhile); queue "
            "%zu deep at most; driver cache seeded with %zu bytes",
            std::chrono::duration<double>(now - w.since).count(), (unsigned long long)w.built,
            (unsigned long long)w.failed, w.buildSum / n, w.buildMax, w.waitSum / n, w.waitMax, deepest, g_seeded);
    }
    w = Window{};
}

bool make(Job& job, std::string& error) {
    Pipeline& out = *job.out;
#ifdef WWHD_MOBILE_GPU_PATHS
    // (docs/diagnosis/QUEST3_IMPLEMENTATION_ROADMAP.md 2.1) the twin's layout must fit the device's dynamic uniform buffer cap too: each
    // per-view block holds two descriptors, so a pipeline near the cap (Adreno: 8) made a twin over it, an invalid layout
    // a driver need not reject. Over it the twin fails, and its draws stay per eye (kMvFailed), as the motion twins do
    {
        uint32_t dynamic = 0;
        for (int st = 0; st < 2; ++st)
            for (const auto& b : job.base->descriptors[st]) {
                if (b.descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) continue;
                bool perView = false;
                if (job.stages[st].per_view())
                    for (uint32_t v : job.stages[st].perViewBindings) perView = perView || v == b.binding;
                dynamic += perView ? 2 * b.descriptorCount : b.descriptorCount;
            }
        const uint32_t cap = uniform_plan::dynamic_limit(R.properties.limits.maxDescriptorSetUniformBuffersDynamic);
        if (dynamic > cap) {
            error = "over the device's dynamic uniform buffers (" + std::to_string(dynamic) + " of " + std::to_string(cap) + ")";
            return false;
        }
    }
#endif
    VkShaderModule modules[2]{};
    struct Modules {
        VkShaderModule* m;
        ~Modules() { for (int i = 0; i < 2; ++i) if (m[i]) vkDestroyShaderModule(R.device, m[i], nullptr); }
    } cleanup{modules};
    for (int st = 0; st < 2; ++st) {
        Stage& stage = job.stages[st];
        std::vector<uint32_t> words;
        if (stage.per_view()) {
            std::string source;
            if (!rewrite(*stage.glsl, stage.variant, source, &error)) return false;
            // compiled here, on the builder's thread (background = false): never in the game's shader compiler's queue,
            // where a burst of twins kept the game's own new shaders waiting and the render thread with them
            // (diagnostics) WWHD_VK_MULTIVIEW_SHARED_COMPILER=1: through the game's compiler queue, as before
            static const bool shared = std::getenv("WWHD_VK_MULTIVIEW_SHARED_COMPILER") != nullptr;
            auto compiled = compile_shader(source, st == 0 ? ShaderStage::Vertex : ShaderStage::Fragment, ~uint64_t{0}, 0,
                                           {}, shared);
            words = std::move(compiled.words);
            if (words.empty()) {
                error = compiled.error.empty() ? "an empty compile" : compiled.error;
                return false;
            }
            if (full_precision_enabled()) strip_relaxed_precision(words);
            // the per-view bindings hold two descriptors
            auto bindings = job.base->descriptors[st];
            for (uint32_t b : stage.perViewBindings) {
                bool found = false;
                for (auto& binding : bindings)
                    if (binding.binding == b) binding.descriptorCount = 2, found = true;
                if (!found) { error = "a per-view binding the pipeline does not have"; return false; }
            }
            VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            ci.bindingCount = uint32_t(bindings.size());
            ci.pBindings = bindings.data();
            if (vkCreateDescriptorSetLayout(R.device, &ci, nullptr, &out.sets[st]) != VK_SUCCESS) {
                error = "descriptor set layout";
                return false;
            }
            out.ownSet[st] = true;
        } else {
            words = std::move(stage.words);
            out.sets[st] = job.base->sets[st];
        }
        VkShaderModuleCreateInfo mc{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mc.codeSize = words.size() * sizeof(uint32_t);
        mc.pCode = words.data();
        if (vkCreateShaderModule(R.device, &mc, nullptr, &modules[st]) != VK_SUCCESS) {
            error = "shader module";
            return false;
        }
    }
    VkPipelineLayoutCreateInfo lc{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    lc.setLayoutCount = 2;
    lc.pSetLayouts = out.sets;
    if (vkCreatePipelineLayout(R.device, &lc, nullptr, &out.layout) != VK_SUCCESS) {
        error = "pipeline layout";
        return false;
    }
    GraphicsPipelineState state = job.base->state;
    state.set_view_mask(0b11);
    for (int st = 0; st < 2; ++st) state.set_stage_module(st, modules[st]);
    VkGraphicsPipelineCreateInfo info = *state.get();
    info.layout = out.layout;
    // (foveation.cpp) usable in a pass with a shading rate map (VUID-vkCmdDraw-imageView-06183; and without one), and
    // taking its rate from the map: the pipeline's own 1x1, the map's replacing it (without this state the map is ignored)
    VkPipelineFragmentShadingRateStateCreateInfoKHR shadingRate{VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR};
    if (R.fsr) {
        info.flags |= VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
        shadingRate.fragmentSize = {1, 1};
        shadingRate.combinerOps[0] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR;
        shadingRate.combinerOps[1] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR;
        shadingRate.pNext = info.pNext;
        info.pNext = &shadingRate;
    }
    // (this builder's own pipeline cache, g_cache: the renderer's is not synchronized for another thread)
    const VkResult result = vkCreateGraphicsPipelines(R.device, g_cache, 1, &info, nullptr, &out.pipeline);
    if (result == VK_SUCCESS)  // (crash_track.h: what kind of pipeline a crashed draw had bound)
        crash_track::note_pipeline(uint64_t(reinterpret_cast<uintptr_t>(out.pipeline)),
                                   crash_track::kMultiview | (R.fsr ? crash_track::kShadingRate : 0u));
    if (result != VK_SUCCESS) {
        error = "vkCreateGraphicsPipelines " + std::to_string(int(result));
        out.pipeline = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

void run() {
    host::set_thread_name("Vulkan twins");  // (2026-11-27: not the render thread's name it inherits)
    static const bool ownCache = [] { const char* e = std::getenv("WWHD_VK_BUILDER_CACHE"); return !(e && *e == '0'); }();
    if (ownCache) {
        std::string path;
        {
            std::lock_guard lock(g_mutex);
            path = g_cachePath;
        }
        std::vector<uint8_t> seed = read_side_pipeline_cache(path);
        VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        ci.initialDataSize = seed.size();
        ci.pInitialData = seed.empty() ? nullptr : seed.data();
        VkResult r = vkCreatePipelineCache(R.device, &ci, nullptr, &g_cache);
        if (r != VK_SUCCESS && !seed.empty()) {  // (the driver refused the saved data: an empty cache, as before)
            ci.initialDataSize = 0, ci.pInitialData = nullptr, seed.clear();
            r = vkCreatePipelineCache(R.device, &ci, nullptr, &g_cache);
        }
        if (r != VK_SUCCESS) g_cache = VK_NULL_HANDLE;
        g_seeded = g_cache ? seed.size() : 0;
        LOG("[vulkan] twins builder: %s, seeded with %zu bytes from its file (%s)",
            g_cache ? "its own pipeline cache (WWHD_VK_BUILDER_CACHE=0: none)" : "no pipeline cache (its creation failed)",
            g_seeded, path.empty() ? "none kept" : "kept between sessions");
    }
    struct DropCache {
        ~DropCache() {
            report(true);
            save_cache("the builder stopping");
            if (g_cache) vkDestroyPipelineCache(R.device, g_cache, nullptr), g_cache = VK_NULL_HANDLE;
        }
    } dropCache;
    for (;;) {
        Job job;
        bool saveNow = false;
        {
            std::unique_lock lock(g_mutex);
            const auto ready = [] { return g_stopping || !g_jobs.empty(); };
            if (g_unsaved) {
                // idle with unsaved twins: written once none has come for 3 s, and not within 30 s of the last write
                const auto due = std::max(g_lastBuild + std::chrono::seconds(3), g_lastSave + std::chrono::seconds(30));
                saveNow = !g_wake.wait_until(lock, due, ready);
            } else {
                g_wake.wait(lock, ready);
            }
            if (g_stopping) return;
            if (!saveNow) {
                job = std::move(g_jobs.front());
                g_jobs.pop_front();
            }
        }
        if (saveNow) {
            save_cache("idle");
            continue;
        }
        const auto started = std::chrono::steady_clock::now();
        std::string error;
        bool ok = false;
        try { ok = make(job, error); }
        catch (const std::exception& e) { error = e.what(); }
        {
            const auto done = std::chrono::steady_clock::now();
            const double buildMs = std::chrono::duration<double, std::milli>(done - started).count();
            const double waitMs = job.queued.time_since_epoch().count()
                                      ? std::chrono::duration<double, std::milli>(started - job.queued).count()
                                      : 0.0;
            auto& w = g_window;
            (ok ? w.built : w.failed) += 1;
            w.buildSum += buildMs, w.buildMax = std::max(w.buildMax, buildMs);
            w.waitSum += waitMs, w.waitMax = std::max(w.waitMax, waitMs);
            g_lastBuild = done;
            if (ok) ++g_unsaved;
            report(false);
        }
        if (ok) {
            ++g_built;
            job.out->state.store(Pipeline::Ready, std::memory_order_release);
        } else {
            ++g_failed;
            job.out->error = error;
            if (g_failed <= 5) LOG("[vulkan multiview] a multiview pipeline failed: %s", error.c_str());
            job.out->state.store(Pipeline::Failed, std::memory_order_release);
        }
    }
}

}  // namespace

bool draws_on() {
    static const bool on = [] {
        // (=0: off; otherwise on wherever multiview is, also where WWHD_VK_MULTIVIEW=1 turned it on)
        const char* e = std::getenv("WWHD_VK_MULTIVIEW_DRAWS");
        if (!R.multiview || (e && !std::strcmp(e, "0"))) return false;
        if (R.renderPasses || !R.multiviewIndexing) {
            LOG("[vulkan multiview] draws: off (%s)", R.renderPasses ? "render passes, not dynamic rendering"
                                                                    : "no dynamic indexing of uniform or image arrays");
            return false;
        }
        LOG("[vulkan multiview] draws: on (WWHD_VK_MULTIVIEW_DRAWS=0 turns them off): a draw both eyes share is drawn once for both");
        return true;
    }();
    return on;
}

std::shared_ptr<Pipeline> build(std::shared_ptr<const Base> base, Stage vs, Stage ps) {
    auto out = std::make_shared<Pipeline>();
    std::lock_guard lock(g_mutex);
    if (g_stopping) {
        out->state = Pipeline::Failed;
        return out;
    }
    if (!g_thread.joinable()) g_thread = std::thread(run);
    Job job{std::move(base), {std::move(vs), std::move(ps)}, out, std::chrono::steady_clock::now()};
    g_jobs.push_back(std::move(job));
    g_deepest = std::max(g_deepest, g_jobs.size());
    g_wake.notify_one();
    return out;
}

void stop() {
    {
        std::lock_guard lock(g_mutex);
        g_stopping = true;
        g_jobs.clear();
    }
    g_wake.notify_all();
    if (g_thread.joinable()) g_thread.join();
}

void set_cache_file(std::string path) {
    std::lock_guard lock(g_mutex);
    g_cachePath = std::move(path);
}

void counts(uint64_t& built, uint64_t& failed) {
    built = g_built;
    failed = g_failed;
}

}  // namespace gfxvk::vk::multiview
