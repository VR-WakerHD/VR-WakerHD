// Vulkan entry points loaded at run time (loader.h).
#include "../../exception_report.h"
#include "loader.h"
#include "compile_journal.h"
#include "crash_track.h"
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <stdexcept>
#include <string>
#include <atomic>
#include <mutex>
#include <array>
#include <chrono>
#include <cstdio>
#if defined(__linux__)
#include <pthread.h>
#endif
#ifdef __ANDROID__
#include "android_driver.h"
#ifdef __ANDROID__
#include <unordered_set>
#include "platform/quest_theater.h"
void log_msg(const char* fmt, ...);  // runtime.h (not included here)
#endif
#include "result_observer.h"
#endif
#ifndef __ANDROID__
#include <unordered_set>
void log_msg(const char* fmt, ...);  // runtime.h (not included here)
#endif

namespace gfxvk {
PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
PFN_vkEnumerateInstanceVersion vkEnumerateInstanceVersion = nullptr;
PFN_vkEnumerateInstanceLayerProperties vkEnumerateInstanceLayerProperties = nullptr;
#define WWHD_VK_DEFINE(name) PFN_##name name = nullptr;
WWHD_VK_GLOBAL_FUNCTIONS(WWHD_VK_DEFINE)
WWHD_VK_INSTANCE_FUNCTIONS(WWHD_VK_DEFINE)
WWHD_VK_DEVICE_FUNCTIONS(WWHD_VK_DEFINE)
WWHD_VK_RENDERING_FUNCTIONS(WWHD_VK_DEFINE)
#undef WWHD_VK_DEFINE

namespace {
// Old Qualcomm proprietary drivers can hang when different renderer threads
// compile simultaneously, even with separate caches. Cache creation from saved
// data, snapshots and merges use the same lock. Install these wrappers once at
// device initialization only. Recursive: pipeline_serial_lock() holds it across
// several wrapped calls (cache size + data).
std::recursive_mutex pipelineMutex;
std::atomic<bool> serialEnabled{false};
PFN_vkCreateGraphicsPipelines graphicsPipelines;
PFN_vkCreateComputePipelines computePipelines;
PFN_vkGetPipelineCacheData cacheData;
PFN_vkMergePipelineCaches mergeCaches;
PFN_vkCreatePipelineCache createCache;

// ---- compile journal (compile_journal.h): every shader module and graphics pipeline of the renderer is created here
PFN_vkCreateGraphicsPipelines rawGraphicsPipelines;
PFN_vkCreateShaderModule rawCreateShaderModule;
PFN_vkDestroyShaderModule rawDestroyShaderModule;
std::mutex moduleIdsMutex;
std::unordered_map<VkShaderModule, uint64_t> moduleIds;  // the SPIR-V id of each live module
VKAPI_ATTR VkResult VKAPI_CALL journal_create_module(VkDevice device, const VkShaderModuleCreateInfo* info,
    const VkAllocationCallbacks* allocator, VkShaderModule* module) {
  namespace cj = compile_journal;
  const uint64_t id = cj::module_id(info->pCode, info->codeSize);
  if (cj::left_out(cj::kModule, id)) {
    // left out: no module (the callers treat creation as infallible); a pipeline with it fails as usual
    *module = VK_NULL_HANDLE;
    return VK_SUCCESS;
  }
  VkResult result;
  {
    cj::Scope scope(cj::kModule, id);
    result = rawCreateShaderModule(device, info, allocator, module);
  }
  if (result == VK_SUCCESS && *module) {
    std::lock_guard lock(moduleIdsMutex);
    moduleIds[*module] = id;
  }
  return result;
}
VKAPI_ATTR void VKAPI_CALL journal_destroy_module(VkDevice device, VkShaderModule module, const VkAllocationCallbacks* allocator) {
  if (!module) return;
  {
    std::lock_guard lock(moduleIdsMutex);
    moduleIds.erase(module);
  }
  rawDestroyShaderModule(device, module, allocator);
}
// the pipeline's id from its stages' modules; false: a stage's module was left out
bool pipeline_id(const VkGraphicsPipelineCreateInfo& info, uint64_t& id) {
  uint64_t ids[8]{};
  const uint32_t n = std::min<uint32_t>(info.stageCount, 8);
  std::lock_guard lock(moduleIdsMutex);
  for (uint32_t i = 0; i < n; ++i) {
    const VkShaderModule m = info.pStages[i].module;
    if (!m) return false;
    auto it = moduleIds.find(m);
    ids[i] = it == moduleIds.end() ? 0 : it->second;
  }
  id = compile_journal::pipeline_id(ids, n);
  return true;
}
VKAPI_ATTR VkResult VKAPI_CALL journal_graphics(VkDevice device, VkPipelineCache cache, uint32_t count,
    const VkGraphicsPipelineCreateInfo* info, const VkAllocationCallbacks* allocator, VkPipeline* out) {
  namespace cj = compile_journal;
  uint64_t first = 0;
  for (uint32_t i = 0; i < count; ++i) {
    uint64_t id = 0;
    if (!pipeline_id(info[i], id) || cj::left_out(cj::kPipeline, id)) {
      for (uint32_t k = 0; k < count; ++k) out[k] = VK_NULL_HANDLE;
      return VK_ERROR_INITIALIZATION_FAILED;  // an ordinary pipeline failure (pipeline_failure.h): its draws are left out
    }
    if (!i) first = id;
  }
  cj::Scope scope(cj::kPipeline, first);
  return rawGraphicsPipelines(device, cache, count, info, allocator, out);
}

VKAPI_ATTR VkResult VKAPI_CALL serial_graphics(VkDevice device, VkPipelineCache cache, uint32_t count,
    const VkGraphicsPipelineCreateInfo* info, const VkAllocationCallbacks* allocator, VkPipeline* out) {
  std::lock_guard lock(pipelineMutex);
  return graphicsPipelines(device, cache, count, info, allocator, out);
}
VKAPI_ATTR VkResult VKAPI_CALL serial_compute(VkDevice device, VkPipelineCache cache, uint32_t count,
    const VkComputePipelineCreateInfo* info, const VkAllocationCallbacks* allocator, VkPipeline* out) {
  std::lock_guard lock(pipelineMutex);
  return computePipelines(device, cache, count, info, allocator, out);
}
VKAPI_ATTR VkResult VKAPI_CALL serial_cache_data(VkDevice device, VkPipelineCache cache, size_t* size, void* data) {
  std::lock_guard lock(pipelineMutex);
  return cacheData(device, cache, size, data);
}
VKAPI_ATTR VkResult VKAPI_CALL serial_merge(VkDevice device, VkPipelineCache cache, uint32_t count,
    const VkPipelineCache* sources) {
  std::lock_guard lock(pipelineMutex);
  return mergeCaches(device, cache, count, sources);
}
VKAPI_ATTR VkResult VKAPI_CALL serial_create_cache(VkDevice device, const VkPipelineCacheCreateInfo* info,
    const VkAllocationCallbacks* allocator, VkPipelineCache* cache) {
  std::lock_guard lock(pipelineMutex);
  return createCache(device, info, allocator, cache);
}
template<auto Slot,typename Function> Function observe(Function function) {
#ifdef __ANDROID__
  return detail::ResultObserver<Slot,Function,VkResult,VK_ERROR_DEVICE_LOST,drivers::note_device_lost>::bind(function);
#else
  return function;
#endif
}
[[noreturn]] void missing(const char *name) {
  exception_report::raise(std::string("the Vulkan driver does not provide ") + name +
                           "; update the graphics driver");
}
}  // namespace

void load_global_functions(PFN_vkGetInstanceProcAddr gipa) {
  if (!gipa)
    exception_report::raise("the Vulkan loader has no vkGetInstanceProcAddr");
  vkGetInstanceProcAddr = gipa;
#define WWHD_VK_LOAD(name) \
  if (!(name = observe<&name>(reinterpret_cast<PFN_##name>(gipa(nullptr, #name))))) missing(#name);
  WWHD_VK_GLOBAL_FUNCTIONS(WWHD_VK_LOAD)
#undef WWHD_VK_LOAD
  // Vulkan 1.1 loaders and newer; a 1.0 loader has none (the caller reports it)
  vkEnumerateInstanceVersion =
      observe<&vkEnumerateInstanceVersion>(reinterpret_cast<PFN_vkEnumerateInstanceVersion>(gipa(nullptr, "vkEnumerateInstanceVersion")));
  // only for the log (the layers in the process); a loader without it is not refused
  vkEnumerateInstanceLayerProperties = observe<&vkEnumerateInstanceLayerProperties>(reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(
      gipa(nullptr, "vkEnumerateInstanceLayerProperties")));
}

void load_instance_functions(VkInstance instance) {
#define WWHD_VK_LOAD(name) \
  if (!(name = observe<&name>(reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(instance, #name))))) missing(#name);
  WWHD_VK_INSTANCE_FUNCTIONS(WWHD_VK_LOAD)
#undef WWHD_VK_LOAD
}

void serialize_pipeline_creation(bool enabled) {
  serialEnabled = enabled;
  vkCreateGraphicsPipelines = enabled ? serial_graphics : graphicsPipelines;
  vkCreateComputePipelines = enabled ? serial_compute : computePipelines;
  vkGetPipelineCacheData = enabled ? serial_cache_data : cacheData;
  vkMergePipelineCaches = enabled ? serial_merge : mergeCaches;
  vkCreatePipelineCache = enabled ? serial_create_cache : createCache;
}
std::unique_lock<std::recursive_mutex> pipeline_serial_lock() {
  return serialEnabled ? std::unique_lock(pipelineMutex) : std::unique_lock<std::recursive_mutex>();
}

// Every platform (Quest headsets from 2026-10-31; PC from 2026-11-03): an end of rendering with no rendering begun on that command buffer is left out
// instead of reaching the driver. A Quest 3 crashed in the Adreno driver there (vkCmdEndRendering, a read at 0x4e0: its
// rendering state null), replaying the record worker's commands soon after multiview was turned on and its two-eye
// targets were made again at a new size. NVIDIA's driver lets such an end pass; this one does not. Each one left out
// is counted and the first are logged, so the cause can be found from a log instead of a crash. On PC (2026-11-03) a
// Quest 3 through VDXR on an RTX 5080 (driver 610.88) crashed the same way twice (vkCmdEndRendering, a read at 0x130,
// PodCommands::replay on the record worker), each soon after the two-eye targets were re-paired after a rescale.
// The cost: a short lock at each begin and end of rendering
namespace quest_rendering_guard {
PFN_vkCmdBeginRendering realBegin = nullptr;
PFN_vkCmdEndRendering realEnd = nullptr;
PFN_vkBeginCommandBuffer realBeginCommands = nullptr;
std::mutex mutex;
std::unordered_set<VkCommandBuffer> open;  // command buffers with rendering begun and not yet ended
std::atomic<uint64_t> dropped{0};
VKAPI_ATTR void VKAPI_CALL begin(VkCommandBuffer cmd, const VkRenderingInfo* info) {
  { std::lock_guard lock(mutex); open.insert(cmd); }
  realBegin(cmd, info);
}
VKAPI_ATTR void VKAPI_CALL end(VkCommandBuffer cmd) {
  bool began;
  { std::lock_guard lock(mutex); began = open.erase(cmd) > 0; }
  if (began) { realEnd(cmd); return; }
  const uint64_t n = ++dropped;
  if (n <= 5 || n % 1000 == 0)
    ::log_msg("[vulkan] an end of rendering with none begun on command buffer %p left out (%llu so far)",
              static_cast<void*>(cmd), (unsigned long long)n);
}
VKAPI_ATTR VkResult VKAPI_CALL begin_commands(VkCommandBuffer cmd, const VkCommandBufferBeginInfo* info) {
  { std::lock_guard lock(mutex); open.erase(cmd); }  // (recorded anew: nothing begun in it)
  return realBeginCommands(cmd, info);
}
void install() {
#ifdef __ANDROID__
  if (!quest_theater::standalone_headset()) return;
#endif
  if (!vkCmdBeginRendering || !vkCmdEndRendering || !vkBeginCommandBuffer) return;
  realBegin = vkCmdBeginRendering; realEnd = vkCmdEndRendering; realBeginCommands = vkBeginCommandBuffer;
  vkCmdBeginRendering = begin; vkCmdEndRendering = end; vkBeginCommandBuffer = begin_commands;
  ::log_msg("[vulkan] ends of rendering with none begun are left out (the Adreno and NVIDIA drivers crashed on them)");
}
}  // namespace quest_rendering_guard

// (crash_track.h, off unless WWHD_VK_CRASH_TRACK=1) the destroys of pipelines, buffers and image views recorded with
// their frame, for the crash log's use-after-free check
namespace {
PFN_vkDestroyPipeline rawDestroyPipeline;
PFN_vkDestroyBuffer rawDestroyBuffer;
PFN_vkDestroyImageView rawDestroyImageView;
VKAPI_ATTR void VKAPI_CALL tracked_destroy_pipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks* a) {
  crash_track::note_destroyed(crash_track::kPipeline, uint64_t(reinterpret_cast<uintptr_t>(p)));
  rawDestroyPipeline(d, p, a);
}
VKAPI_ATTR void VKAPI_CALL tracked_destroy_buffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks* a) {
  crash_track::note_destroyed(crash_track::kBuffer, uint64_t(reinterpret_cast<uintptr_t>(b)));
  rawDestroyBuffer(d, b, a);
}
VKAPI_ATTR void VKAPI_CALL tracked_destroy_view(VkDevice d, VkImageView v, const VkAllocationCallbacks* a) {
  crash_track::note_destroyed(crash_track::kImageView, uint64_t(reinterpret_cast<uintptr_t>(v)));
  rawDestroyImageView(d, v, a);
}
}  // namespace
// (2026-12-03, a Quest 3S player's log: two threads of the GPU driver's shader compiler, libllvm-qgl.so, at a full core
// each all session) every pipeline and shader module this process creates, counted by the calling thread's name with
// the time spent in the calls, logged every 10 s (create_counts_log): whether our code feeds that compiler. Only the
// creation calls themselves pay for it (a clock read and a name read each); no draw does
namespace {
PFN_vkCreateGraphicsPipelines g_rawGraphicsCounted = nullptr;
PFN_vkCreateComputePipelines g_rawComputeCounted = nullptr;
PFN_vkCreateShaderModule g_rawModuleCounted = nullptr;
struct CreateCounts {
  std::mutex mu;
  std::unordered_map<std::string, std::array<uint64_t, 3>> byThread;  // graphics, compute, modules
  uint64_t n[3] = {}, ns[3] = {};
  uint64_t noCache = 0, multiview = 0;  // (graphics pipelines made without a pipeline cache; with a view mask)
} g_createCounts;
// (2026-12-08, Quest 3S players' logs: the GPU driver's shader-compiler threads, libllvm-qgl.so, spinning at about 80 %
// of a core each all session on the three cores the game may use, born each time right after our "Vulkan twins"
// thread started; the twins and the motion pipelines are the only ones made without a pipeline cache) the last calls
// that create pipelines and shader modules, each with its thread, its kind, whether it had a pipeline cache, its view
// mask and its start and end (steady clock): fast_cores.h's thread-birth watcher says which calls were running when a
// thread was born (vk_creates_near)
struct CreateEvent {
  uint64_t start = 0, end = 0;  // (end 0: still in the call)
  char thread[16] = {};
  uint8_t kind = 0;             // 0 graphics, 1 compute, 2 shader module
  bool noCache = false;
  uint32_t viewMask = 0;
};
constexpr size_t kCreateEvents = 64;
CreateEvent g_createEvents[kCreateEvents];
uint64_t g_createEventNext = 0;  // (under g_createCounts.mu)
size_t create_begin(int kind, bool noCache, uint32_t viewMask, uint64_t start) {
  std::lock_guard<std::mutex> lock(g_createCounts.mu);
  const size_t slot = size_t(g_createEventNext++ % kCreateEvents);
  CreateEvent& e = g_createEvents[slot];
  e = {};
  e.start = start, e.kind = uint8_t(kind), e.noCache = noCache, e.viewMask = viewMask;
#if defined(__linux__)
  pthread_getname_np(pthread_self(), e.thread, sizeof e.thread);
#endif
  return slot;
}
void create_end(size_t slot, uint64_t start, uint64_t end) {
  std::lock_guard<std::mutex> lock(g_createCounts.mu);
  if (g_createEvents[slot].start == start) g_createEvents[slot].end = end;
}
uint32_t view_mask_of(const VkGraphicsPipelineCreateInfo* i) {
  for (auto* n = static_cast<const VkBaseInStructure*>(i ? i->pNext : nullptr); n; n = n->pNext)
    if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO)
      return reinterpret_cast<const VkPipelineRenderingCreateInfo*>(n)->viewMask;
  return 0;
}
void count_create(int kind, uint32_t n, uint64_t ns) {
  char name[32] = "?";
#if defined(__linux__)
  pthread_getname_np(pthread_self(), name, sizeof name);
#endif
  std::lock_guard<std::mutex> lock(g_createCounts.mu);
  g_createCounts.byThread[name][size_t(kind)] += n;
  g_createCounts.n[kind] += n;
  g_createCounts.ns[kind] += ns;
}
uint64_t now_ns() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
VKAPI_ATTR VkResult VKAPI_CALL counted_graphics(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo* i,
                                                 const VkAllocationCallbacks* a, VkPipeline* p) {
  const uint64_t t0 = now_ns();
  const uint32_t viewMask = view_mask_of(i);
  const size_t slot = create_begin(0, c == VK_NULL_HANDLE, viewMask, t0);
  const VkResult r = g_rawGraphicsCounted(d, c, n, i, a, p);
  const uint64_t t1 = now_ns();
  create_end(slot, t0, t1);
  count_create(0, n, t1 - t0);
  {
    std::lock_guard<std::mutex> lock(g_createCounts.mu);
    if (c == VK_NULL_HANDLE) g_createCounts.noCache += n;
    if (viewMask) g_createCounts.multiview += n;
  }
  return r;
}
VKAPI_ATTR VkResult VKAPI_CALL counted_compute(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo* i,
                                                const VkAllocationCallbacks* a, VkPipeline* p) {
  const uint64_t t0 = now_ns();
  const size_t slot = create_begin(1, c == VK_NULL_HANDLE, 0, t0);
  const VkResult r = g_rawComputeCounted(d, c, n, i, a, p);
  const uint64_t t1 = now_ns();
  create_end(slot, t0, t1);
  count_create(1, n, t1 - t0);
  return r;
}
VKAPI_ATTR VkResult VKAPI_CALL counted_module(VkDevice d, const VkShaderModuleCreateInfo* i, const VkAllocationCallbacks* a,
                                               VkShaderModule* m) {
  const uint64_t t0 = now_ns();
  const size_t slot = create_begin(2, false, 0, t0);
  const VkResult r = g_rawModuleCounted(d, i, a, m);
  const uint64_t t1 = now_ns();
  create_end(slot, t0, t1);
  count_create(2, 1, t1 - t0);
  return r;
}
}  // namespace
void create_counts_log() {
  std::lock_guard<std::mutex> lock(g_createCounts.mu);
  std::string by;
  for (const auto& [name, c] : g_createCounts.byThread) {
    char b[128];
    std::snprintf(b, sizeof b, "; %s %llu/%llu/%llu", name.c_str(), (unsigned long long)c[0], (unsigned long long)c[1],
                  (unsigned long long)c[2]);
    by += b;
  }
  log_msg("[vulkan creates] (10 s) %llu graphics pipelines (%.1f ms in the calls; %llu without a pipeline cache, %llu "
          "multiview), %llu compute pipelines (%.1f ms), %llu shader modules (%.1f ms); by thread (graphics/compute/modules)%s",
          (unsigned long long)g_createCounts.n[0], double(g_createCounts.ns[0]) / 1e6,
          (unsigned long long)g_createCounts.noCache, (unsigned long long)g_createCounts.multiview,
          (unsigned long long)g_createCounts.n[1],
          double(g_createCounts.ns[1]) / 1e6, (unsigned long long)g_createCounts.n[2], double(g_createCounts.ns[2]) / 1e6,
          by.empty() ? ": none" : by.c_str());
  g_createCounts.byThread.clear();
  for (int k = 0; k < 3; ++k) g_createCounts.n[k] = g_createCounts.ns[k] = 0;
  g_createCounts.noCache = g_createCounts.multiview = 0;
}
void load_device_functions(VkDevice device, bool khrDynamicRendering, bool renderPasses) {
#define WWHD_VK_LOAD(name) \
  if (!(name = observe<&name>(reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name))))) missing(#name);
  WWHD_VK_DEVICE_FUNCTIONS(WWHD_VK_LOAD)
#undef WWHD_VK_LOAD
  if (compile_journal::active()) {  // (opened by the backend before the device; tests leave it closed)
    rawGraphicsPipelines = vkCreateGraphicsPipelines;
    rawCreateShaderModule = vkCreateShaderModule;
    rawDestroyShaderModule = vkDestroyShaderModule;
    vkCreateGraphicsPipelines = journal_graphics;
    vkCreateShaderModule = journal_create_module;
    vkDestroyShaderModule = journal_destroy_module;
  }
  if (crash_track::enabled()) {
    rawDestroyPipeline = vkDestroyPipeline, vkDestroyPipeline = tracked_destroy_pipeline;
    rawDestroyBuffer = vkDestroyBuffer, vkDestroyBuffer = tracked_destroy_buffer;
    rawDestroyImageView = vkDestroyImageView, vkDestroyImageView = tracked_destroy_view;
  }
  g_rawGraphicsCounted = vkCreateGraphicsPipelines, vkCreateGraphicsPipelines = counted_graphics;
  g_rawComputeCounted = vkCreateComputePipelines, vkCreateComputePipelines = counted_compute;
  g_rawModuleCounted = vkCreateShaderModule, vkCreateShaderModule = counted_module;
  graphicsPipelines = vkCreateGraphicsPipelines;
  computePipelines = vkCreateComputePipelines;
  cacheData = vkGetPipelineCacheData;
  mergeCaches = vkMergePipelineCaches;
  createCache = vkCreatePipelineCache;
  serialEnabled = false; // a new device starts unwrapped until serialize_pipeline_creation
  if (renderPasses) { vkCmdBeginRendering=nullptr; vkCmdEndRendering=nullptr; return; }
  // the core 1.3 function or the extension's: same parameters (VkRenderingInfoKHR = VkRenderingInfo)
#define WWHD_VK_LOAD(name)                                                                          \
  {                                                                                                 \
    const char *n = khrDynamicRendering ? #name "KHR" : #name;                                     \
    if (!(name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, n)))) missing(n);        \
  }
  WWHD_VK_RENDERING_FUNCTIONS(WWHD_VK_LOAD)
#undef WWHD_VK_LOAD
  quest_rendering_guard::install();
}
}  // namespace gfxvk
// (fast_cores.h's thread-birth watcher, declared weak there) the create calls running at `at` (steady clock, ns) or
// ended in the `window` ns before it: "thread kind[, no cache][, multiview] in the call N ms / ended N ms before"
std::string vk_creates_near(uint64_t at, uint64_t window) {
  std::string out;
  std::lock_guard<std::mutex> lock(gfxvk::g_createCounts.mu);
  for (const auto& e : gfxvk::g_createEvents) {
    if (!e.start || e.start > at) continue;
    if (e.end && e.end + window < at) continue;
    static const char* kKinds[3] = {"graphics pipeline", "compute pipeline", "shader module"};
    char one[160];
    std::snprintf(one, sizeof one, "%s%s %s%s%s %s %.1f ms", out.empty() ? "" : "; ", e.thread, kKinds[e.kind % 3],
                  e.noCache ? " (no pipeline cache)" : "", e.viewMask ? " (multiview)" : "",
                  e.end ? "ended" : "in the call for", e.end ? double(at - e.end) / 1e6 : double(at - e.start) / 1e6);
    out += one;
    if (e.end) out += " before";
  }
  return out.empty() ? "none" : out;
}
