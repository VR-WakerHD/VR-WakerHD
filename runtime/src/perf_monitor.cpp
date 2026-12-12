// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// (diagnostics, 2026-12-06, the 90 fps investigation; docs/VR_PERFORMANCE.md) Every 10 s, on a thread of its own so
// the game's threads pay nothing for it (Linux only, from /proc):
// - each of the process's busiest threads: its CPU time, the switches another thread forced on it (its core taken)
//   and the ones it made itself (it waited), and the core it ran on last;
// - the whole machine: how busy each core group was, and the other processes using the most CPU (the VR runtime's
//   compositor and drivers among them);
// - the game thread's waits for its worker's jobs (hooks_jobwait.cpp).
// A window where the game thread's passes grew without more CPU of its own (the log of 2026-12-06 21:04) then shows
// whether another thread or process took its core, or what it waited for.
#include "runtime.h"
#include "platform/host.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(__linux__) && !defined(__ANDROID__)
#include <dirent.h>
#include <unistd.h>
#endif

extern std::atomic<uint64_t> g_jobWaitNs, g_jobWaits, g_jobsStolen, g_jobStealCalls;

namespace perf_monitor {
#if defined(__linux__) && !defined(__ANDROID__)
namespace {
struct Sample { uint64_t cpu = 0, vol = 0, inv = 0; int core = -1; std::string name; };

bool read_file(const std::string& path, std::string& out) {
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return false;
    char buf[4096];
    out.clear();
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    return true;
}
// /proc/.../stat: the name in parentheses, then the fields from 3 on; utime 14, stime 15, processor 39 (1-based)
bool parse_stat(const std::string& s, std::string& name, uint64_t& ticks, int& core) {
    const size_t a = s.find('('), b = s.rfind(')');
    if (a == std::string::npos || b == std::string::npos || b < a) return false;
    name = s.substr(a + 1, b - a - 1);
    const char* p = s.c_str() + b + 2;
    uint64_t utime = 0, stime = 0;
    long processor = -1;
    for (int field = 3; *p && field <= 39; ++field) {
        char* end = nullptr;
        const unsigned long long v = std::strtoull(p, &end, 10);
        if (field == 14) utime = v;
        else if (field == 15) stime = v;
        else if (field == 39) processor = long(v);
        if (end == p) {  // (the state letter, field 3)
            while (*p && *p != ' ') ++p;
        } else {
            p = end;
        }
        while (*p == ' ') ++p;
    }
    ticks = utime + stime;
    core = int(processor);
    return true;
}
void read_switches(const std::string& status, uint64_t& vol, uint64_t& inv) {
    vol = inv = 0;
    const char* v = std::strstr(status.c_str(), "voluntary_ctxt_switches:");
    const char* n = std::strstr(status.c_str(), "nonvoluntary_ctxt_switches:");
    if (n) inv = std::strtoull(n + 27, nullptr, 10);
    // ("voluntary_ctxt_switches:" also matches inside "nonvoluntary_..."; the voluntary line comes first)
    if (v && (!n || v < n)) vol = std::strtoull(v + 24, nullptr, 10);
}
std::vector<uint64_t> read_cores(uint64_t& totalBusy, uint64_t& totalAll) {
    std::vector<uint64_t> busy;  // per core: busy, all, busy, all...
    std::string s;
    totalBusy = totalAll = 0;
    if (!read_file("/proc/stat", s)) return busy;
    size_t pos = 0;
    while (pos < s.size()) {
        const size_t eol = s.find('\n', pos);
        const std::string line = s.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        pos = eol == std::string::npos ? s.size() : eol + 1;
        if (line.compare(0, 3, "cpu") != 0) break;
        unsigned long long u, n, sy, idle, io, irq, sirq, steal;
        char tag[16];
        if (std::sscanf(line.c_str(), "%15s %llu %llu %llu %llu %llu %llu %llu %llu", tag, &u, &n, &sy, &idle, &io, &irq,
                        &sirq, &steal) != 9)
            continue;
        const uint64_t b = u + n + sy + irq + sirq + steal, all = b + idle + io;
        if (std::strcmp(tag, "cpu") == 0) totalBusy = b, totalAll = all;
        else busy.push_back(b), busy.push_back(all);
    }
    return busy;
}

void run() {
    const long hz = sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100;
    const pid_t self = getpid();
    std::unordered_map<int, Sample> threads, procs;
    std::vector<uint64_t> cores;
    uint64_t sysBusy = 0, sysAll = 0, jobNs = 0, jobN = 0;
    auto last = std::chrono::steady_clock::now();
    bool first = true;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(10));
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - last).count();
        last = now;
        // the process's threads
        struct Row { double cpuMs; uint64_t inv, vol; int core; std::string name; int tid; };
        std::vector<Row> rows;
        std::unordered_map<int, Sample> nextThreads;
        if (DIR* d = opendir("/proc/self/task")) {
            while (dirent* e = readdir(d)) {
                const int tid = std::atoi(e->d_name);
                if (tid <= 0) continue;
                const std::string base = std::string("/proc/self/task/") + e->d_name;
                std::string st, status, name;
                uint64_t ticks;
                int core;
                if (!read_file(base + "/stat", st) || !parse_stat(st, name, ticks, core)) continue;
                read_file(base + "/status", status);
                Sample smp;
                smp.cpu = ticks, smp.core = core, smp.name = name;
                read_switches(status, smp.vol, smp.inv);
                auto it = threads.find(tid);
                if (it != threads.end() && !first)
                    rows.push_back({double(ticks - it->second.cpu) * 1000.0 / double(hz), smp.inv - it->second.inv,
                                    smp.vol - it->second.vol, core, name, tid});
                nextThreads[tid] = smp;
            }
            closedir(d);
        }
        threads.swap(nextThreads);
        // other processes
        struct ProcRow { double cpuMs; std::string name; };
        std::vector<ProcRow> procRows;
        std::unordered_map<int, Sample> nextProcs;
        if (DIR* d = opendir("/proc")) {
            while (dirent* e = readdir(d)) {
                const int pid = std::atoi(e->d_name);
                if (pid <= 0 || pid == self) continue;
                std::string st, name;
                uint64_t ticks;
                int core;
                if (!read_file(std::string("/proc/") + e->d_name + "/stat", st) || !parse_stat(st, name, ticks, core)) continue;
                Sample smp;
                smp.cpu = ticks;
                auto it = procs.find(pid);
                if (it != procs.end() && !first && ticks > it->second.cpu)
                    procRows.push_back({double(ticks - it->second.cpu) * 1000.0 / double(hz), name});
                nextProcs[pid] = smp;
            }
            closedir(d);
        }
        procs.swap(nextProcs);
        // the cores
        uint64_t tb = 0, ta = 0;
        const std::vector<uint64_t> c = read_cores(tb, ta);
        const uint64_t jn = g_jobWaitNs.load(std::memory_order_relaxed), jc = g_jobWaits.load(std::memory_order_relaxed);
        if (!first && secs > 0) {
            std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.cpuMs > b.cpuMs; });
            std::string t;
            char buf[160];
            for (size_t i = 0; i < rows.size() && i < 10; ++i) {
                std::snprintf(buf, sizeof buf, "%s\"%s\" %.0f%% (%.0f forced, %.0f own switches/s, core %d)", i ? "; " : "",
                              rows[i].name.c_str(), rows[i].cpuMs / (secs * 10.0), rows[i].inv / secs, rows[i].vol / secs,
                              rows[i].core);
                t += buf;
            }
            LOG("[perf monitor] (%.0f s) the game's busiest threads, CPU of one core: %s", secs, t.c_str());
            std::sort(procRows.begin(), procRows.end(), [](const ProcRow& a, const ProcRow& b) { return a.cpuMs > b.cpuMs; });
            std::string p;
            for (size_t i = 0; i < procRows.size() && i < 8; ++i) {
                std::snprintf(buf, sizeof buf, "%s%s %.0f%%", i ? ", " : "", procRows[i].name.c_str(),
                              procRows[i].cpuMs / (secs * 10.0));
                p += buf;
            }
            std::string cs;
            if (c.size() == cores.size()) {
                for (size_t i = 0; i + 1 < c.size(); i += 2) {
                    const uint64_t all = c[i + 1] - cores[i + 1];
                    std::snprintf(buf, sizeof buf, "%s%.0f", i ? " " : "", all ? 100.0 * double(c[i] - cores[i]) / double(all) : 0.0);
                    cs += buf;
                }
            }
            LOG("[perf monitor] (%.0f s) the machine: %.0f%% of all cores busy; each core %%: %s; other processes, CPU of "
                "one core: %s",
                secs, ta > sysAll ? 100.0 * double(tb - sysBusy) / double(ta - sysAll) : 0.0, cs.c_str(), p.c_str());
            static uint64_t stolenWas = 0;
            const uint64_t stolen = g_jobsStolen.load(std::memory_order_relaxed);
            LOG("[perf monitor] (%.0f s) the game thread's waits for its worker's jobs: %.0f waits, %.1f ms in them a second; "
                "%.0f queued jobs a second run by the game thread itself",
                secs, double(jc - jobN) / secs, double(jn - jobNs) / 1e6 / secs, double(stolen - stolenWas) / secs);
            stolenWas = stolen;
        }
        // the threads RealtimeKit refused at their start (its burst limit): asked again, one round every 10 s
        {
            int retried = 0, left = 0;
            for (auto& slot : host::g_priorityRetry) {
                const long tid = slot.load();
                if (!tid) continue;
                if (host::rtkit_raise_thread(tid, -5)) slot.store(0), ++retried, host::g_priorityRetried.fetch_add(1);
                else ++left;
            }
            if (retried || (left && first))
                LOG("[threads] priority raised through RealtimeKit for %d more threads on a retry (%d still refused, "
                    "%d raised by retries in all)", retried, left, host::g_priorityRetried.load());
        }
        cores = c, sysBusy = tb, sysAll = ta, jobNs = jn, jobN = jc;
        first = false;
    }
}
}  // namespace
void start() {
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    LOG("[perf monitor] on: the busiest threads, the cores and the other processes every 10 s (a thread of its own)");
    LOG("[threads] priority raised (nice -5) for %d threads by the system call, %d through RealtimeKit; %d refused "
        "(last error %d)",
        host::g_prioritySet.load(), host::g_priorityRtkit.load(), host::g_priorityFailed.load(),
        host::g_priorityError.load());
    std::thread(run).detach();
}
#else
void start() {}
#endif
}  // namespace perf_monitor
