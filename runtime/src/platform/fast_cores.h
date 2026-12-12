// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The CPU's fastest cores (by their maximum clock in sysfs) and a thread placed on them: Android (a Quest, the Steam
// Frame's Lepton layer, phones) and Linux on ARM (Steam Frame - Native), whose Snapdragons have a few fast cores
// beside slower ones. Shared by perf_hint (the render thread, the game thread, the record worker) and core_groups (the
// scene's drawing threads). WWHD_FAST_CORES=0: nothing placed. Elsewhere not compiled in (Windows and x86-64 Linux use
// core_groups' cache groups).
#pragma once
#if defined(__ANDROID__) || (defined(__linux__) && defined(__aarch64__))
#define WWHD_FAST_CORES 1
#include <pthread.h>
#include "pc_sampler.h"
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <dirent.h>
#include <unordered_map>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

void log_msg(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// (gfx/vulkan/loader.cpp, weak: absent where the Vulkan loader is not linked in) the pipeline and shader-module
// creations running at `at` (steady clock, ns) or ended in the `window` ns before it
__attribute__((weak)) std::string vk_creates_near(uint64_t at, uint64_t window);

namespace fast_cores {
// The cores with the highest maximum clock (a Snapdragon 8 Elite has two at 4.47 GHz next to six at 3.53 GHz). At
// least two: a Snapdragon 8 Gen 3 has one 3.3 GHz core, and with every game thread on it the agl boot crash happened
// on every start (fixed in GX2CopySurface, docs/decomp-notes.md "Fixed: intermittent boot crash"); the next clock
// steps are added until there are two or more
inline cpu_set_t fastest(int& count) {
    cpu_set_t set;
    CPU_ZERO(&set);
    count = 0;
    long best = 0;
    std::vector<long> freq;
    for (int cpu = 0; cpu < CPU_SETSIZE && cpu < 64; cpu++) {
        char path[96];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
        FILE* f = std::fopen(path, "r");
        if (!f) break;
        long v = 0;
        if (std::fscanf(f, "%ld", &v) != 1) v = 0;
        std::fclose(f);
        freq.push_back(v);
        best = std::max(best, v);
    }
    long floor = best;
    for (;;) {
        int n = 0;
        long next = 0;
        for (long v : freq) {
            if (v >= floor) n++;
            else next = std::max(next, v);
        }
        if (n >= 2 || next <= 0) break;
        floor = next;
    }
    for (size_t cpu = 0; cpu < freq.size(); cpu++)
        if (best > 0 && freq[cpu] >= floor) { CPU_SET(int(cpu), &set); count++; }
    return set;
}
// A set's CPUs as a list ("3,4,5,6")
inline std::string cpu_list(const cpu_set_t& set) {
    std::string s;
    for (int cpu = 0; cpu < CPU_SETSIZE && cpu < 64; cpu++)
        if (CPU_ISSET(cpu, &set)) s += (s.empty() ? "" : ",") + std::to_string(cpu);
    return s.empty() ? "none" : s;
}
inline std::string read_line(const char* path) {
    std::string s;
    if (FILE* f = std::fopen(path, "r")) {
        char buf[512];
        if (std::fgets(buf, sizeof buf, f)) s = buf;
        std::fclose(f);
    }
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

// (2026-11-26, a Quest 3S player's logs: the runtime's counters had cpu3 to cpu5 at 100 % in every window, cpu0 to cpu2
// at 22 to 58 %, cpu6 and cpu7 at 0, with five busy threads placed "on the 4 fastest cores") once, at the first
// placement: each CPU's maximum clock, the set chosen, the CPUs this process may run on and those online, so a log
// says which cores the busy threads share
inline void describe_cpus(const cpu_set_t& chosen) {
    std::string clocks;
    for (int cpu = 0; cpu < 64; cpu++) {
        char path[96];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
        const std::string v = read_line(path);
        if (v.empty()) break;
        char one[48];
        std::snprintf(one, sizeof one, "%scpu%d %.2f", clocks.empty() ? "" : ", ", cpu, std::atof(v.c_str()) / 1e6);
        clocks += one;
    }
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    const bool got = sched_getaffinity(0, sizeof allowed, &allowed) == 0;
    log_msg("[perf] CPUs: %s GHz; the fastest set %s; this process may run on %s; online %s (%ld configured)",
            clocks.empty() ? "no clocks" : clocks.c_str(), cpu_list(chosen).c_str(),
            got ? cpu_list(allowed).c_str() : "unknown", read_line("/sys/devices/system/cpu/online").c_str(),
            long(sysconf(_SC_NPROCESSORS_CONF)));
}

// Every 10 s, on a thread of its own that sleeps between (nothing on the threads it watches): each placed thread's
// share of the time it ran and the share it waited for a core while ready (/proc's schedstat), and the CPU it last ran
// on. A thread that waits for a core much of the time shares its cores with too many others.
struct Watched {
    long tid;
    uint64_t run = 0, wait = 0;
};
inline std::mutex g_watchMu;
inline std::vector<Watched> g_watched;
inline bool read_schedstat(long tid, uint64_t& run, uint64_t& wait) {
    char path[96];
    std::snprintf(path, sizeof path, "/proc/self/task/%ld/schedstat", tid);
    const std::string s = read_line(path);
    unsigned long long r = 0, w = 0;
    if (std::sscanf(s.c_str(), "%llu %llu", &r, &w) != 2) return false;
    run = r, wait = w;
    return true;
}
// (2026-11-26) every thread of the process, not only the placed ones: a Quest 3S player's logs had the process on 3
// cores at 94-97 % while the placed threads (game, render, record worker) ran about 100 % of one core between them, and
// waited for a core 13-22 % of the time; the rest was unseen. Every 10 s (the watcher's own thread, /proc's schedstat):
// the process's threads' time in all, and the 16 that ran most, each's share run and waited for a core and its last CPU
struct AllThreads {
    std::unordered_map<long, std::pair<uint64_t, uint64_t>> last;  // tid -> (run, wait) at the last report
    bool first = true;
};
inline void log_all_threads() {
    static AllThreads a;
    DIR* d = opendir("/proc/self/task");
    if (!d) return;
    struct Row { long tid; double run, wait; int cpu; std::string name; };
    std::vector<Row> rows;
    std::unordered_map<long, std::pair<uint64_t, uint64_t>> now;
    double runAll = 0, waitAll = 0;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        const long tid = std::atol(e->d_name);
        uint64_t run = 0, wait = 0;
        if (!read_schedstat(tid, run, wait)) continue;
        now[tid] = {run, wait};
        const auto it = a.last.find(tid);
        const uint64_t r0 = it != a.last.end() ? it->second.first : 0, w0 = it != a.last.end() ? it->second.second : 0;
        if (a.first || run < r0) continue;  // (the first reading is the baseline; a reused tid starts again)
        Row row{tid, double(run - r0) / 1e8, double(wait - w0) / 1e8, -1, {}};
        runAll += row.run, waitAll += row.wait;
        if (row.run < 0.5 && row.wait < 0.5) continue;  // (idle threads counted in the total only)
        char path[96];
        std::snprintf(path, sizeof path, "/proc/self/task/%ld/comm", tid);
        row.name = read_line(path);
        std::snprintf(path, sizeof path, "/proc/self/task/%ld/stat", tid);
        const std::string stat = read_line(path);
        if (const size_t close = stat.rfind(')'); close != std::string::npos) {
            int field = 3;
            for (size_t p = close + 2; p < stat.size() && field <= 39; ++field) {
                const size_t sp = stat.find(' ', p);
                if (field == 39) row.cpu = std::atoi(stat.c_str() + p);
                if (sp == std::string::npos) break;
                p = sp + 1;
            }
        }
        rows.push_back(std::move(row));
    }
    closedir(d);
    const size_t threads = now.size();
    a.last = std::move(now);
    if (a.first) { a.first = false; return; }
    std::sort(rows.begin(), rows.end(), [](const Row& x, const Row& y) { return x.run > y.run; });
    std::string line;
    double shown = 0;
    for (size_t i = 0; i < rows.size() && i < 16; ++i) {
        char one[160];
        std::snprintf(one, sizeof one, "; %ld (%s) ran %.0f%%, waited %.0f%%, cpu%d", rows[i].tid, rows[i].name.c_str(),
                      rows[i].run, rows[i].wait, rows[i].cpu);
        line += one;
        shown += rows[i].run;
    }
    // (2026-12-03, a Quest 3S player's logs: two threads named "GX2 render", not ours, at 74-83 % of a core each all
    // session) the two busiest threads the sampler does not follow, from 30 % of a core, followed from now on
    // (pc_sampler::add_thread: their own CPU-time timers; the frame threads do nothing for it), once each
    {
        static int taken = 0;
        for (size_t i = 0; i < rows.size() && taken < 2; ++i)
            if (rows[i].run >= 30.0 && !pc_sampler::sampled(rows[i].tid)) {
                char tag[16];
                std::snprintf(tag, sizeof tag, "%ld", rows[i].tid);
                if (pc_sampler::add_thread(rows[i].tid, tag)) ++taken;
            }
    }
    // (100 % = one core busy for the 10 s; the cores the process may run on: the "[perf] CPUs" line at the start)
    log_msg("[perf] all threads (10 s): %zu threads ran %.0f%% of one core in all, waited for a core %.0f%% in all; "
            "beyond the 16 below %.0f%%%s", threads, runAll, waitAll, runAll - shown, line.c_str());
}
inline void watch_loop() {
    pthread_setname_np(pthread_self(), "perf watch");  // (its own name, not its starter's)
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(10));
        std::lock_guard<std::mutex> lock(g_watchMu);
        std::string line;
        for (size_t i = 0; i < g_watched.size();) {
            Watched& w = g_watched[i];
            uint64_t run = 0, wait = 0;
            if (!read_schedstat(w.tid, run, wait)) {  // (the thread has ended)
                g_watched.erase(g_watched.begin() + long(i));
                continue;
            }
            char path[96];
            std::snprintf(path, sizeof path, "/proc/self/task/%ld/comm", w.tid);
            const std::string comm = read_line(path);
            std::snprintf(path, sizeof path, "/proc/self/task/%ld/stat", w.tid);
            const std::string stat = read_line(path);
            int last = -1;
            if (const size_t close = stat.rfind(')'); close != std::string::npos) {
                // the fields after the name: state is field 3, the CPU it last ran on field 39
                int field = 3;
                for (size_t p = close + 2; p < stat.size() && field <= 39; ++field) {
                    const size_t sp = stat.find(' ', p);
                    if (field == 39) last = std::atoi(stat.c_str() + p);
                    if (sp == std::string::npos) break;
                    p = sp + 1;
                }
            }
            char one[160];
            std::snprintf(one, sizeof one, "%s%ld (%s) ran %.0f%%, waited for a core %.0f%%, last on cpu%d",
                          line.empty() ? "" : "; ", w.tid, comm.c_str(), double(run - w.run) / 1e8,
                          double(wait - w.wait) / 1e8, last);
            if (w.run) line += one;  // (the first reading is the baseline)
            w.run = run, w.wait = wait;
            ++i;
        }
        if (!line.empty()) log_msg("[perf] threads on the fastest cores (10 s): %s", line.c_str());
        log_all_threads();
    }
}
// (2026-12-08, Quest 3S players' logs: the GPU driver's shader-compiler threads, libllvm-qgl.so, spinning at about 80 %
// of a core each all session on the three cores the game may use; in all three logs born right after our "Vulkan
// twins" thread started, named "GX2 render" as the thread that started them) every thread born in the process, within
// 100 ms of its birth: its id, the name it has then (a thread not ours carries its starter's name until it names
// itself) and the pipeline and shader-module creations running or just ended then (vk_creates_near). The sampler's
// "[perf] thread N: ... the GPU driver's shader compiler" line names the compiler's ids. The first 400 births; a
// directory read every 100 ms (about 90 entries)
inline void birth_loop() {
    pthread_setname_np(pthread_self(), "thread births");
    std::unordered_map<long, bool> seen;
    const auto t0 = std::chrono::steady_clock::now();
    bool first = true;
    int logged = 0;
    for (;;) {
        if (DIR* d = opendir("/proc/self/task")) {
            while (dirent* e = readdir(d)) {
                if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
                const long tid = std::atol(e->d_name);
                if (!seen.emplace(tid, true).second || first) continue;
                if (logged >= 400) continue;
                ++logged;
                char path[96];
                std::snprintf(path, sizeof path, "/proc/self/task/%ld/comm", tid);
                const std::string name = read_line(path);
                const auto now = std::chrono::steady_clock::now();
                const uint64_t at = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
                const std::string creates = vk_creates_near ? vk_creates_near(at, 150000000ull) : std::string("(not tracked)");
                log_msg("[thread] born %ld (named \"%s\" then) %.2f s after the watch began; creations running or ended in "
                        "the 150 ms before: %s", tid, name.c_str(), std::chrono::duration<double>(now - t0).count(),
                        creates.c_str());
            }
            closedir(d);
        }
        if (first) {
            first = false;
            log_msg("[thread] birth watch on: %zu threads already running (each new one logged with the pipeline "
                    "creations around its birth; the first 400)", seen.size());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}
inline void watch_current_thread() {
    std::lock_guard<std::mutex> lock(g_watchMu);
    Watched w{long(syscall(SYS_gettid))};
    for (const Watched& o : g_watched)
        if (o.tid == w.tid) return;  // (placed again: watched once)
    read_schedstat(w.tid, w.run, w.wait);
    g_watched.push_back(w);
    static const bool started = [] {
        std::thread(watch_loop).detach();
        static const bool births = [] { const char* e = std::getenv("WWHD_THREAD_BIRTHS"); return !(e && *e == '0'); }();
        if (births) std::thread(birth_loop).detach();  // (WWHD_THREAD_BIRTHS=0: off)
        return true;
    }();
    (void)started;
}

// the calling thread on the fastest cores, only on CPUs with distinct fast cores (all at one clock: nothing to choose)
inline void pin_current_thread() {
    static const bool pin = [] { const char* e = std::getenv("WWHD_FAST_CORES"); return !e || std::atoi(e) != 0; }();
    if (!pin) return;
    int n = 0;
    cpu_set_t set = fastest(n);
    if (n > 0 && n < int(sysconf(_SC_NPROCESSORS_CONF))) {
        static const bool described = [&] { describe_cpus(set); return true; }();
        (void)described;
        const bool ok = sched_setaffinity(0, sizeof set, &set) == 0;
        cpu_set_t now;
        CPU_ZERO(&now);
        const std::string on = sched_getaffinity(0, sizeof now, &now) == 0 ? cpu_list(now) : "unknown";
        log_msg("[perf] thread %ld on the %d fastest cores: %s (now on %s)", long(syscall(SYS_gettid)), n,
                ok ? "yes" : "refused", on.c_str());
        watch_current_thread();
    }
}
}  // namespace fast_cores
#endif
