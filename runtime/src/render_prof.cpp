// Render-thread profiler (render_prof.h).
#include "render_prof.h"
#include "perf_metrics.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <time.h>
#endif

#include "runtime.h"

namespace interp { uint64_t logic_steps(); }

namespace rprof {

namespace {
std::atomic<bool> g_active{false};     // collecting (written by the render thread at a swap, or start())
std::atomic<bool> g_requested{false};  // the setting
}
const char* env_override() {
    static const char* const e = getenv("WWHD_PROFILE");
    return e;
}
static bool env_on() { return env_override() && strcmp(env_override(), "0") != 0; }
bool enabled() { return g_active.load(std::memory_order_relaxed); }
bool requested() { return env_override() ? env_on() : g_requested.load(std::memory_order_relaxed); }
static const char* source() { return env_override() ? (env_on() ? "WWHD_PROFILE=1" : "WWHD_PROFILE=0") : "setting"; }
void set_requested(bool on) {
    if (g_requested.exchange(on) == on) return;
    if (env_override()) LOG("[prof] detailed performance profiling setting %s; %s decides for this start", on ? "on" : "off", source());
}
void start(bool saved) {
    g_requested = saved;
    g_active = requested();
    g_on.store(g_active.load(), std::memory_order_relaxed);
    LOG("[prof] detailed performance profiling %s (%s)", enabled() ? "on" : "off", source());
}
static bool log_reports() {
    static const bool on = [] {
        const char* p = getenv("WWHD_PROFILE");
        const char* c = getenv("WWHD_VK_CPU_ONLY_STATS");
        return (p && !strcmp(p, "1")) || getenv("WWHD_VK_STATS") || (c && !strcmp(c, "1"));
    }();
    return on;
}

uint64_t now_ns() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}
uint64_t thread_cpu_ns() {
#ifdef _WIN32
    FILETIME c, e, k, u;
    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return 0;
    auto v = [](FILETIME f) { return ((uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime) * 100; };
    return v(k) + v(u);
#else
    timespec t{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t)) return 0;
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
#endif
}

// ---------------------------------------------------------------- render-thread state
// (g_draw_sampled, g_mark, g_upload_kind, g_uncounted: render_prof.h, per_thread.h)
void set_thread_uncounted() { g_uncounted() = true; }
bool g_track_unique = false;
uint32_t g_reg_dirty = 0;

namespace {
constexpr uint32_t kSampleMask = 63;  // draws and register writes: one call in 64 is timed
struct Window {
    uint64_t frames = 0, holdFrames = 0;
    uint64_t opCount[kOps]{}, opTimed[kOps]{}, opNs[kOps]{};
    uint64_t phaseNs[kDrawPhases]{};
    uint64_t subNs[kSubPhases]{}, subDraws = 0;
    uint64_t upload[kUploadKinds]{}, uploadHold[kUploadKinds]{};
    uint64_t uniqueFrames = 0, unique[kUploadKinds]{}, uniqueAll = 0, uniqueCopied[kUploadKinds]{};
    uint64_t waitNs[kWaits]{}, waitCount[kWaits]{};
    uint64_t idleNs = 0;
    uint64_t draws = 0, drawsSame = 0, drawsFast = 0, drawsOther = 0;
    uint64_t runDraws[6]{}, runs[6]{};  // same-state runs by length: 1, 2-3, 4-7, 8-15, 16-31, 32+ (draws, runs)
};
// same-state runs (classify_draw): a draw with other registers changed, or other shaders, begins one; the draws after
// it that change only buffer/constant words continue it. Runs of 4 and more by their shaders, this window
struct RunStat { uint64_t draws = 0, runs = 0; uint32_t changes = 0, longest = 0; };
struct Run { uint64_t key = 0; uint32_t length = 0, changes = 0; } g_run;
std::map<uint64_t, RunStat> runShaders;
Window W;
uint64_t frameUpload[kUploadKinds]{};
std::array<std::vector<std::pair<uint64_t, uint64_t>>, kUploadKinds> reads;
std::vector<uint32_t> otherRegs(0x10000);  // changed-value writes of non-buffer registers, this window
uint64_t windowStart = 0, cpuStart = 0, frameCounter = 0, stepsStart = 0;
uint32_t sampleCounter[kOps]{};

struct ShaderStats {
    uint64_t variants = 0, newPrograms = 0, unusedOnly = 0;
    std::map<std::string, uint64_t> groups;
};
ShaderStats shaderStats;  // cumulative (render thread)

std::atomic<uint64_t> syncNs[kSyncs], syncCount[kSyncs];
std::mutex reportMutex;
std::string report;
}  // namespace

namespace {
std::atomic<uint64_t> threadPhaseNs[kDrawPhases]{}, threadPhaseDraws{0};
std::atomic<uint64_t> renderLightNs[kDrawPhases]{}, renderLightDraws{0};
PER_THREAD(bool, g_light_counted, false)  // (this thread's timed draw counted in g_light_sampling)
}
bool light() {
    static const bool on = [] {
        const char* e = getenv("WWHD_DRAW_COST");
        const bool v = !(e && *e == '0');
        LOG("[prof] draw cost: %s", v ? "one draw in 256 timed by phase on each drawing thread and the render thread (the "
                                        "scene thread's 10 s log; WWHD_DRAW_COST=0 turns it off)"
                                      : "off (WWHD_DRAW_COST=0)");
        return v;
    }();
    return on;
}
void begin_thread_draw() {
    g_draw_sampled() = true;
    if (!g_on.load(std::memory_order_relaxed)) g_light_sampling.fetch_add(1, std::memory_order_relaxed), g_light_counted() = true;
    g_mark() = now_ns();
    threadPhaseDraws.fetch_add(1, std::memory_order_relaxed);
}
void end_thread_draw() {
    g_draw_sampled() = false;
    if (g_light_counted()) g_light_sampling.fetch_sub(1, std::memory_order_relaxed), g_light_counted() = false;
}
void begin_render_light_draw() {
    g_draw_sampled() = true;
    g_light_render() = true;
    g_light_sampling.fetch_add(1, std::memory_order_relaxed);
    g_mark() = now_ns();
    renderLightDraws.fetch_add(1, std::memory_order_relaxed);
}
void end_render_light_draw() {
    g_draw_sampled() = false;
    g_light_render() = false;
    g_light_sampling.fetch_sub(1, std::memory_order_relaxed);
}
uint64_t render_light_phases(uint64_t* ns) {
    for (int p = 0; p < kDrawPhases; p++) ns[p] = renderLightNs[p].exchange(0, std::memory_order_relaxed);
    return renderLightDraws.exchange(0, std::memory_order_relaxed);
}
uint64_t thread_phases(uint64_t* ns) {
    for (int p = 0; p < kDrawPhases; p++) ns[p] = threadPhaseNs[p].exchange(0, std::memory_order_relaxed);
    return threadPhaseDraws.exchange(0, std::memory_order_relaxed);
}
void mark_slow(Phase p) {
    uint64_t t = now_ns();
    if (g_light_render()) {
        renderLightNs[p].fetch_add(t - g_mark(), std::memory_order_relaxed);
        g_mark() = t;
        return;
    }
    if (g_phase_thread()) {
        threadPhaseNs[p].fetch_add(t - g_mark(), std::memory_order_relaxed);
        g_mark() = t;
        return;
    }
    W.phaseNs[p] += t - g_mark();
    g_mark() = t;
}

// the cost of one now_ns() call, taken off each sub-phase interval (each holds one call's cost: the
// parts are short, a few tens of ns per stage, so the timer would otherwise be a good part of them)
static uint64_t timer_cost_ns() {
    static const uint64_t cost = [] {
        uint64_t best = ~0ull;
        for (int round = 0; round < 8; ++round) {
            const uint64_t t0 = now_ns();
            for (int i = 0; i < 256; ++i) (void)now_ns();
            best = std::min(best, (now_ns() - t0) / 257);
        }
        return best;
    }();
    return cost;
}
void sub_end_slow(SubPhase p, uint64_t started) {
    const uint64_t t = now_ns() - started, cost = timer_cost_ns();
    W.subNs[p] += t > cost ? t - cost : 0;
}

uint64_t op_begin(Op op) {
    if (!enabled()) return g_sub_sampled() = false, 0;
    W.opCount[op]++;
    if ((op == kOpDraw || op == kOpRegs) && (++sampleCounter[op] & kSampleMask)) {
        if (op == kOpDraw) {
            g_draw_sampled() = false;  // also after a sampled draw that threw
            // the sub-phase sample: half way between two timed draws
            if ((g_sub_sampled() = (sampleCounter[op] & kSampleMask) == (kSampleMask + 1) / 2)) W.subDraws++;
        }
        return 0;
    }
    if (op == kOpDraw) g_sub_sampled() = false;
    uint64_t t = now_ns();
    if (op == kOpDraw && !g_phase_thread()) {  // (a render thread timing its draws as the drawing threads do: not here)
        g_draw_sampled() = true;
        g_mark() = t;
    }
    return t;
}
void op_end(Op op, uint64_t started) {
    if (op == kOpDraw) g_sub_sampled() = false;
    if (!started) return;
    W.opTimed[op]++;
    // (the timer's own cost taken off, as for the sub-phases: a register write takes a few tens of ns, about what one
    // now_ns() costs, so the register time read about twice its size before, issue #1)
    const uint64_t t = now_ns() - started, cost = timer_cost_ns();
    W.opNs[op] += t > cost ? t - cost : 0;
    if (op == kOpDraw) g_draw_sampled() = false;
}

void add_upload(uint64_t bytes) { if (g_on.load(std::memory_order_relaxed) && !g_uncounted()) frameUpload[g_upload_kind()] += bytes; }
void add_upload(Upload kind, uint64_t bytes) { if (g_on.load(std::memory_order_relaxed) && !g_uncounted()) frameUpload[kind] += bytes; }
void guest_read_slow(Upload kind, uint32_t addr, uint64_t size) {
    if (size) reads[kind].push_back({addr, (uint64_t)addr + size});
}
static uint64_t union_bytes(std::vector<std::pair<uint64_t, uint64_t>>& v) {
    std::sort(v.begin(), v.end());
    uint64_t total = 0, end = 0;
    for (auto& [a, b] : v) {
        if (b <= end) continue;
        total += b - std::max(a, end);
        end = b;
    }
    return total;
}

void add_wait(Wait w, uint64_t ns) {
    W.waitNs[w] += ns;
    W.waitCount[w]++;
}
void add_idle(uint64_t ns) { W.idleNs += ns; }

void note_other_reg(uint32_t reg) {
    g_reg_dirty |= 2;
    if (reg < otherRegs.size()) otherRegs[reg]++;
}
static void end_run() {
    const uint32_t n = g_run.length;
    if (!n) return;
    const int b = n >= 32 ? 5 : n >= 16 ? 4 : n >= 8 ? 3 : n >= 4 ? 2 : n >= 2 ? 1 : 0;
    W.runDraws[b] += n;
    ++W.runs[b];
    if (n >= 4) {
        auto& s = runShaders[g_run.key];
        s.draws += n;
        ++s.runs;
        s.changes |= g_run.changes;
        s.longest = std::max(s.longest, n);
    }
    g_run.length = 0;
}
void classify_draw(const uint32_t* regs) {
    // (profiler on, the render thread only: draw threads count no window)
    if (regs && g_on.load(std::memory_order_relaxed) && !g_uncounted()) {
        // SQ_PGM_START_VS 0xA216, SQ_PGM_START_PS 0xA210 (program addresses / 256)
        const uint64_t key = uint64_t(regs[0xA216]) << 32 | regs[0xA210];
        if ((g_reg_dirty & 2) || !g_run.length || key != g_run.key) {
            end_run();
            g_run = {key, 1, 0};
        } else {
            ++g_run.length;
            g_run.changes |= g_reg_dirty & kFastKinds;
        }
    }
    W.draws++;
    if (!g_reg_dirty) W.drawsSame++;
    else if (g_reg_dirty & 2) W.drawsOther++;
    else W.drawsFast++;
    g_reg_dirty = 0;
}

void shader_variant(bool newProgram, bool onlyUnusedUnits, const char* const* groups, int groupCount) {
    shaderStats.variants++;
    if (newProgram) shaderStats.newPrograms++;
    if (onlyUnusedUnits) shaderStats.unusedOnly++;
    for (int i = 0; i < groupCount; i++) shaderStats.groups[groups[i]]++;
}

std::atomic<uint64_t> wbWalkNs, wbWalks, wbCount, wbBytes, wbReadNs;
void add_write_back(uint64_t walkNs, uint32_t surfaces, uint64_t bytes, uint64_t readNs) {
    if (walkNs) {
        wbWalkNs.fetch_add(walkNs, std::memory_order_relaxed);
        wbWalks.fetch_add(1, std::memory_order_relaxed);
    }
    wbCount.fetch_add(surfaces, std::memory_order_relaxed);
    wbBytes.fetch_add(bytes, std::memory_order_relaxed);
    wbReadNs.fetch_add(readNs, std::memory_order_relaxed);
}

std::atomic<uint64_t> texChecks, texChanged, texHashed, texReleases, texReleasedBytes, texRemakes;
void add_texture_check(uint64_t hashedBytes, bool changed) {
    if (!enabled()) return;
    texChecks.fetch_add(1, std::memory_order_relaxed);
    texChanged.fetch_add(changed, std::memory_order_relaxed);
    texHashed.fetch_add(hashedBytes, std::memory_order_relaxed);
}
void add_texture_release(uint64_t bytes) {
    if (!enabled()) return;
    texReleases.fetch_add(1, std::memory_order_relaxed);
    texReleasedBytes.fetch_add(bytes, std::memory_order_relaxed);
}
void add_texture_remake() {
    if (enabled()) texRemakes.fetch_add(1, std::memory_order_relaxed);
}
std::mutex gpuSpanMutex;
double gpuLastEnd = 0, gpuBusyNs = 0, gpuIdleNs = 0, gpuMaxIdleNs = 0;
uint64_t gpuSpans = 0;
void add_gpu_span(double startNs, double endNs) {
    if (!enabled() || endNs < startNs) return;
    std::lock_guard<std::mutex> lk(gpuSpanMutex);
    gpuBusyNs += endNs - startNs;
    // a gap of more than a second is a pause (loading, a hidden window), not idle time between passes
    if (gpuLastEnd > 0 && startNs > gpuLastEnd && startNs - gpuLastEnd < 1e9) {
        gpuIdleNs += startNs - gpuLastEnd;
        gpuMaxIdleNs = std::max(gpuMaxIdleNs, startNs - gpuLastEnd);
    }
    gpuLastEnd = std::max(gpuLastEnd, endNs);
    ++gpuSpans;
}

void add_sync(Sync site, uint64_t ns) {
    syncNs[site].fetch_add(ns, std::memory_order_relaxed);
    syncCount[site].fetch_add(1, std::memory_order_relaxed);
}

std::string latest_report() {
    std::lock_guard<std::mutex> lk(reportMutex);
    return report;
}
std::string report_section() {
    std::string r = latest_report();
    if (!r.empty()) return r;
    if (enabled() || requested())
        return "Detailed profiling is on; its first report is ready a few seconds after it was turned on. Copy again then.\n";
    if (env_override())
        return "Detailed sections (timings, uploads, draw classes) are off: WWHD_PROFILE=0 is set for this start.\n";
    return "Detailed sections (timings, uploads, draw classes) are off. Turn on Settings > Graphics > "
           "Detailed performance profiling, play a few seconds, then copy again.\n";
}

// a change of the setting, at a swap: no op is being timed and no draw sampled then
static void apply_requested() {
    const bool on = requested();
    if (on == enabled()) return;
    W = Window{};
    runShaders.clear();
    g_run = {};
    std::fill(otherRegs.begin(), otherRegs.end(), 0);
    for (auto& v : frameUpload) v = 0;
    for (auto& r : reads) r.clear();
    for (auto& c : sampleCounter) c = 0;
    for (int i = 0; i < kSyncs; i++) syncNs[i] = 0, syncCount[i] = 0;
    wbWalkNs = wbWalks = wbCount = wbBytes = wbReadNs = 0;
    texChecks = texChanged = texHashed = texReleases = texReleasedBytes = texRemakes = 0;
    {
        std::lock_guard<std::mutex> lk(gpuSpanMutex);
        gpuLastEnd = gpuBusyNs = gpuIdleNs = gpuMaxIdleNs = 0;
        gpuSpans = 0;
    }
    g_draw_sampled() = false;
    g_track_unique = false;
    g_reg_dirty = 0;
    windowStart = 0;
    frameCounter = 0;
    if (!on) {
        std::lock_guard<std::mutex> lk(reportMutex);
        report.clear();
    }
    g_active = on;
    g_on.store(on, std::memory_order_relaxed);
    LOG("[prof] detailed performance profiling %s (%s)", on ? "on" : "off", source());
}

// names of frequently changing context registers (others are printed as hex addresses)
static std::string reg_name(uint32_t r) {
    struct Range { uint32_t first, count; const char* name; };
    static const Range ranges[] = {
        {0xE000, 0x1000, "SQ_TEX_RESOURCE"}, {0xF000, 0x100, "SQ_TEX_SAMPLER"},
        {0xA210, 0x30, "SQ_PGM"}, {0xA010, 0x50, "CB_COLOR"}, {0xA000, 0x10, "DB_DEPTH"},
        {0xA100, 0x10, "CB_BLEND/STENCILREF"}, {0xA10F, 0x30, "PA_CL_VPORT"}, {0xA1E0, 0x8, "CB_BLEND_CONTROL"},
        {0xA200, 0x10, "DB/CB/PA control"}, {0xA080, 0x20, "PA_SC scissor"}, {0xA0C0, 0x40, "SQ_VTX_SEMANTIC"},
        {0xA180, 0x40, "SPI_PS_INPUT"}, {0x2200, 0x100, "VGT"},
    };
    char buf[64];
    for (const auto& g : ranges)
        if (r >= g.first && r < g.first + g.count) {
            snprintf(buf, sizeof buf, "%s(%04X)", g.name, r);
            return buf;
        }
    snprintf(buf, sizeof buf, "%04X", r);
    return buf;
}

void frame_end(bool hold) {
    perf::render_frame();
    static const bool metricDebug = getenv("WWHD_PERF_METRICS_DEBUG") != nullptr;
    static unsigned metricFrames = 0;
    if (metricDebug && ++metricFrames % 120 == 0) {
        auto c = perf::counters();
        LOG("[perf metrics] active %d, CPU reads %llu, GPU submissions %llu, timestamp writes %llu, query reads %llu, minimum age %llu frames\n%s",
            perf::enabled(), (unsigned long long)c.cpu_reads, (unsigned long long)c.gpu_submissions,
            (unsigned long long)c.timestamp_writes, (unsigned long long)c.query_reads,
            (unsigned long long)c.minimum_query_age, perf::summary().c_str());
    }
    apply_requested();
    if (!enabled()) return;
    const uint64_t t = now_ns();
    // the longest frame of the window (single hitches, which the average hides)
    static uint64_t lastFrameNs = 0, longestNs = 0;
    if (lastFrameNs) longestNs = std::max(longestNs, t - lastFrameNs);
    lastFrameNs = t;
    if (!windowStart) {
        windowStart = t;
        cpuStart = thread_cpu_ns();
        stepsStart = interp::logic_steps();
        for (auto& v : frameUpload) v = 0;
        for (auto& r : reads) r.clear();
        return;
    }
    W.frames++;
    if (hold) W.holdFrames++;
    for (int k = 0; k < kUploadKinds; k++) (hold ? W.uploadHold : W.upload)[k] += frameUpload[k];
    if (g_track_unique) {
        W.uniqueFrames++;
        std::vector<std::pair<uint64_t, uint64_t>> all;
        for (int k = 0; k < kUploadKinds; k++) {
            all.insert(all.end(), reads[k].begin(), reads[k].end());
            W.unique[k] += union_bytes(reads[k]);
            W.uniqueCopied[k] += frameUpload[k];
            reads[k].clear();
        }
        W.uniqueAll += union_bytes(all);
    }
    for (auto& v : frameUpload) v = 0;
    g_track_unique = (++frameCounter % 16) == 0;
    if (W.frames < 120) return;

    // ---- report
    const double frames = (double)W.frames, wallMs = (t - windowStart) / 1e6;
    const uint64_t cpu = thread_cpu_ns(), steps = interp::logic_steps();
    auto opMs = [&](int op) {  // estimated ms per frame (sampled ops scaled up)
        return W.opTimed[op] ? W.opNs[op] / 1e6 * ((double)W.opCount[op] / W.opTimed[op]) / frames : 0.0;
    };
    std::string out;
    char line[1024];
    auto add = [&](const char* fmt, auto... args) {
        snprintf(line, sizeof line, fmt, args...);
        out += line;
        out += '\n';
    };
    double busy = 0;
    for (int op = 0; op < kOps; op++) busy += opMs(op);
    add("[prof] frame %llu: %.0f frames (%.0f hold), %.2f ms/frame, %.1f swaps/s, %.1f logic steps/s; render thread "
        "CPU %.2f ms/frame, in ops %.2f ms/frame, idle (waiting for commands) %.2f ms/frame; longest frame %.1f ms",
        (unsigned long long)frameCounter, frames, (double)W.holdFrames, wallMs / frames, frames / (wallMs / 1e3),
        (steps - stepsStart) / (wallMs / 1e3), (cpu - cpuStart) / 1e6 / frames, busy, W.idleNs / 1e6 / frames,
        longestNs / 1e6);
    longestNs = 0;
    static const char* opNames[kOps] = {"regs", "draw", "clear", "copy", "scan", "invalidate", "flush", "drawdone", "swap", "other"};
    std::string ops;
    for (int op = 0; op < kOps; op++) {
        if (!W.opCount[op]) continue;
        snprintf(line, sizeof line, " %s %.2f (%.0f/frame)", opNames[op], opMs(op), W.opCount[op] / frames);
        ops += line;
    }
    add("[prof] ops ms/frame:%s", ops.c_str());
    if (W.opTimed[kOpDraw]) {
        static const char* phaseNames[kDrawPhases] = {"shader", "indices", "targets", "pipeline", "uniforms", "textures",
                                                      "descriptors", "mv-setup", "mv-lookups", "mv-uniforms", "mv-sets",
                                                      "pass", "record", "vertex", "submit"};
        const double scale = (double)W.opCount[kOpDraw] / W.opTimed[kOpDraw] / frames / 1e6;
        std::string ph;
        double sum = 0;
        for (int p = 0; p < kDrawPhases; p++) {
            snprintf(line, sizeof line, " %s %.2f", phaseNames[p], W.phaseNs[p] * scale);
            ph += line;
            sum += W.phaseNs[p] * scale;
        }
        add("[prof] draw phases ms/frame (1 draw in %u sampled):%s; untracked %.2f; %.2f us/draw", kSampleMask + 1,
            ph.c_str(), std::max(0.0, opMs(kOpDraw) - sum), opMs(kOpDraw) * 1e3 * frames / std::max<uint64_t>(1, W.opCount[kOpDraw]));
        if (g_phase_thread()) {  // (WWHD_PROF_RENDER_PHASES=1) its draws timed as the drawing threads' are, us a draw
            uint64_t ns[kDrawPhases];
            const uint64_t n = thread_phases(ns);
            std::string rp;
            double rsum = 0;
            for (int p = 0; p < kDrawPhases; p++) {
                const double us = n ? ns[p] / 1e3 / n : 0.0;
                snprintf(line, sizeof line, " %s %.2f", phaseNames[p], us);
                rp += line;
                rsum += us;
            }
            add("[prof] render thread's draw phases, us a draw (%llu sampled):%s; sum %.2f", (unsigned long long)n, rp.c_str(), rsum);
        }
        if (W.subDraws) {
            const double subScale = (double)W.opCount[kOpDraw] / W.subDraws / frames / 1e6;
            add("[prof] uniforms parts ms/frame (other 1 draw in %u sampled, timer cost %llu ns taken off): stage setup "
                "%.2f pack %.2f blocks %.2f support upload %.2f", kSampleMask + 1, (unsigned long long)timer_cost_ns(), W.subNs[kSubUniformSetup] * subScale,
                W.subNs[kSubUniformPack] * subScale, W.subNs[kSubUniformBlocks] * subScale,
                W.subNs[kSubUniformSupportUpload] * subScale);
        }
    }
    static const char* syncNames[kSyncs] = {"DrawDone", "CopySurface", "flip", "other"};
    std::string syncs;
    for (int s = 0; s < kSyncs; s++) {
        uint64_t n = syncCount[s].exchange(0), ns = syncNs[s].exchange(0);
        if (!n) continue;
        snprintf(line, sizeof line, " %s %.2f ms (%.2f/frame)", syncNames[s], ns / 1e6 / frames, n / frames);
        syncs += line;
    }
    add("[prof] render thread waits ms/frame: GPU %.2f (%.2f/frame) acquire %.2f present %.2f; game thread waits for the "
        "render thread:%s",
        W.waitNs[kWaitGpu] / 1e6 / frames, W.waitCount[kWaitGpu] / frames, W.waitNs[kWaitAcquire] / 1e6 / frames,
        W.waitNs[kWaitPresent] / 1e6 / frames, syncs.empty() ? " none" : syncs.c_str());
    {
        uint64_t walks = wbWalks.exchange(0), walkNs = wbWalkNs.exchange(0), n = wbCount.exchange(0), bytes = wbBytes.exchange(0),
                 readNs = wbReadNs.exchange(0);
        add("[prof] write-back to guest memory: %llu surfaces, %.1f KiB, read %.3f ms; DrawDone checks %.2f/frame, %.2f us each",
            (unsigned long long)n, bytes / 1024.0, readNs / 1e6, walks / frames, walks ? walkNs / 1e3 / walks : 0.0);
    }
    {
        const uint64_t checks = texChecks.exchange(0), changed = texChanged.exchange(0), hashed = texHashed.exchange(0),
                       releases = texReleases.exchange(0), releasedBytes = texReleasedBytes.exchange(0),
                       remakes = texRemakes.exchange(0);
        add("[prof] texture cache: %.2f full checks/frame (%.2f MiB/frame hashed), %llu served from the cache, %llu "
            "uploaded again; budget: %llu released (%.1f MiB), %llu made again",
            checks / frames, hashed / frames / 1048576.0, (unsigned long long)(checks - changed), (unsigned long long)changed,
            (unsigned long long)releases, releasedBytes / 1048576.0, (unsigned long long)remakes);
        std::lock_guard<std::mutex> lk(gpuSpanMutex);
        if (gpuSpans)
            add("[prof] GPU timeline: busy %.2f ms/frame, idle between command buffers %.2f ms/frame (longest gap %.2f ms), "
                "%.1f command buffers/frame",
                gpuBusyNs / 1e6 / frames, gpuIdleNs / 1e6 / frames, gpuMaxIdleNs / 1e6, gpuSpans / frames);
        gpuBusyNs = gpuIdleNs = gpuMaxIdleNs = 0;
        gpuSpans = 0;
    }
    static const char* upNames[kUploadKinds] = {"other", "vertex", "index", "ubo", "uniforms", "texture"};
    const double logicFrames = std::max(1.0, frames - W.holdFrames), holdFrames = std::max(1.0, (double)W.holdFrames);
    std::string up, upHold, uniq;
    double upTotal = 0;
    for (int k = 0; k < kUploadKinds; k++) {
        snprintf(line, sizeof line, " %s %.2f", upNames[k], W.upload[k] / logicFrames / 1048576.0);
        up += line;
        upTotal += (W.upload[k] + W.uploadHold[k]) / frames / 1048576.0;
        snprintf(line, sizeof line, " %s %.2f", upNames[k], W.uploadHold[k] / holdFrames / 1048576.0);
        upHold += line;
    }
    add("[prof] uploads MiB/frame %.2f; logic/30 fps frames:%s%s%s", upTotal, up.c_str(),
        W.holdFrames ? "; hold frames:" : "", W.holdFrames ? upHold.c_str() : "");
    if (W.uniqueFrames) {
        const double uf = (double)W.uniqueFrames;
        for (int k : {kUpVertex, kUpIndex, kUpUbo}) {
            snprintf(line, sizeof line, " %s %.2f of %.2f copied", upNames[k], W.unique[k] / uf / 1048576.0,
                     W.uniqueCopied[k] / uf / 1048576.0);
            uniq += line;
        }
        add("[prof] unique guest MiB/frame (%.0f frames sampled): all %.2f;%s", uf, W.uniqueAll / uf / 1048576.0, uniq.c_str());
    }
    if (W.draws) {
        std::vector<std::pair<uint32_t, uint32_t>> top;
        for (uint32_t r = 0; r < otherRegs.size(); r++)
            if (otherRegs[r]) top.push_back({otherRegs[r], r});
        std::sort(top.rbegin(), top.rend());
        std::string regs;
        for (size_t i = 0; i < top.size() && i < 8; i++) {
            snprintf(line, sizeof line, " %s %.0f", reg_name(top[i].second).c_str(), top[i].first / frames);
            regs += line;
        }
        add("[prof] draw classes: %.1f%% same registers, %.1f%% only buffer pointers/ALU constants, %.1f%% other "
            "(%.0f draws/frame); top other writes/frame:%s",
            100.0 * W.drawsSame / W.draws, 100.0 * W.drawsFast / W.draws, 100.0 * W.drawsOther / W.draws, W.draws / frames,
            regs.c_str());
        // what batching same-state draws would merge (docs/VR_PERFORMANCE.md): the draws in runs by length, and the
        // shaders of the runs of 4 and more with what changes between their draws
        static const char* const lengths[6] = {"1", "2-3", "4-7", "8-15", "16-31", "32+"};
        std::string byLength;
        for (int b = 0; b < 6; ++b) {
            snprintf(line, sizeof line, " %s: %.0f draws in %.0f runs", lengths[b], W.runDraws[b] / frames, W.runs[b] / frames);
            byLength += line;
        }
        add("[prof] same-state runs per frame (draws changing only buffer/constant words after the first):%s", byLength.c_str());
        std::vector<std::pair<uint64_t, uint64_t>> heads;
        for (auto& [k, v] : runShaders) heads.push_back({v.draws, k});
        std::sort(heads.rbegin(), heads.rend());
        for (size_t i = 0; i < heads.size() && i < 10; ++i) {
            const RunStat& v = runShaders[heads[i].second];
            const uint32_t c = v.changes;
            char what[96];
            snprintf(what, sizeof what, "%s%s%s%s%s", c & kFastAlu ? " ALU constants" : "", c & kFastVsBlock ? " VS blocks" : "",
                     c & kFastPsBlock ? " PS blocks" : "", c & kFastGsBlock ? " GS blocks" : "", c & kFastVertex ? " vertex buffers" : "");
            add("[prof]   runs of 4+: VS %08X PS %08X: %.0f draws/frame in %.1f runs (%.1f a run, longest %u); changes:%s",
                uint32_t(heads[i].second >> 32) << 8, uint32_t(heads[i].second) << 8, v.draws / frames, v.runs / frames,
                double(v.draws) / double(v.runs), v.longest, c ? what : " nothing");
        }
    }
    if (shaderStats.variants) {
        std::vector<std::pair<uint64_t, std::string>> g;
        for (auto& [k, v] : shaderStats.groups) g.push_back({v, k});
        std::sort(g.rbegin(), g.rend());
        std::string groups;
        for (size_t i = 0; i < g.size() && i < 10; i++) {
            snprintf(line, sizeof line, " %s %llu", g[i].second.c_str(), (unsigned long long)g[i].first);
            groups += line;
        }
        add("[prof] shader translations so far %llu: %llu new programs, %llu differ from an existing variant only in "
            "unused texture units/samplers; differing words vs. nearest variant:%s",
            (unsigned long long)shaderStats.variants, (unsigned long long)shaderStats.newPrograms,
            (unsigned long long)shaderStats.unusedOnly, groups.c_str());
    }
    if (log_reports()) {
        size_t p = 0;
        while (p < out.size()) {
            size_t e = out.find('\n', p);
            LOG("%s", out.substr(p, e - p).c_str());
            p = e + 1;
        }
    }
    {
        std::lock_guard<std::mutex> lk(reportMutex);
        report = out;
    }
    W = Window{};
    runShaders.clear();
    g_run = {};
    std::fill(otherRegs.begin(), otherRegs.end(), 0);
    windowStart = t;
    cpuStart = cpu;
    stepsStart = steps;
}

}  // namespace rprof
