// pc_sampler.h: where the frame threads' CPU time goes (Android and Linux)
#include "pc_sampler.h"
#include "fast_cores.h"  // (the driver compiler's threads moved off the fastest cores)

#if defined(__linux__) && (defined(__aarch64__) || defined(__x86_64__))
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/resource.h>

#include <algorithm>
#include <cerrno>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

void log_msg(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

namespace pc_sampler {
namespace {
constexpr int kThreads = 6;  // (4 of ours, 2 others: add_thread)
constexpr uint32_t kRing = 1u << 14;  // samples kept between reports (10 s at 250 a second is 2,500)
constexpr long kIntervalNs = 4'000'000;  // 4 ms of the thread's own CPU time
struct Slot {
    char tag[16] = {};
    std::atomic<bool> used{false};
    std::atomic<uint32_t> written{0};  // (the handler only)
    uint32_t read = 0;                 // (the reporter only)
    uint64_t pcs[kRing] = {};
    timer_t timer{};
    std::atomic<long> tid{0};  // (add_thread: another thread's id, matched in the handler; 0: one of ours, t_slot)
    std::atomic<long> ownTid{0};  // (one of ours: its id, so add_thread never takes it again)
};
Slot g_slots[kThreads];
// (B0) the game thread's frame type, carried in the top two bits of its samples (user addresses use 47 bits at most)
std::atomic<int> g_frameKind{2};  // 2: not known (before frame interpolation paces the passes)
constexpr uint64_t kKindShift = 62, kPcMask = (uint64_t(1) << kKindShift) - 1;
std::atomic<int> g_count{0};
thread_local int t_slot = -1;

void on_sigprof(int, siginfo_t*, void* context) {
    int s = t_slot;
    if (s < 0) {  // (another thread followed by its id: add_thread; gettid is async-signal-safe)
        const long me = long(syscall(SYS_gettid));
        for (int i = 0; i < kThreads && s < 0; ++i)
            if (g_slots[i].tid.load(std::memory_order_relaxed) == me) s = i;
        if (s < 0) return;
    }
    const auto* uc = static_cast<const ucontext_t*>(context);
#if defined(__aarch64__)
    const uint64_t pc = uc->uc_mcontext.pc;
#else
    const uint64_t pc = uint64_t(uc->uc_mcontext.gregs[REG_RIP]);
#endif
    Slot& slot = g_slots[s];
    const uint32_t i = slot.written.load(std::memory_order_relaxed);
    const uint64_t kind = t_slot >= 0 ? uint64_t(g_frameKind.load(std::memory_order_relaxed) & 3) : 2;
    slot.pcs[i & (kRing - 1)] = (pc & kPcMask) | (kind << kKindShift);
    slot.written.store(i + 1, std::memory_order_release);
}

bool enabled() {
    static const bool on = [] {
        const char* e = std::getenv("WWHD_HOST_SAMPLER");
        return !(e && *e == '0');
    }();
    return on;
}

// the library a pc is in (dladdr's file name, its last part) and its base
struct Module {
    std::string name;
    uint64_t base = 0;
};
Module module_of(uint64_t pc, std::unordered_map<uint64_t, Module>& cache) {
    const uint64_t page = pc >> 12;
    if (auto it = cache.find(page); it != cache.end()) return it->second;
    Module m;
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(pc), &info) && info.dli_fname) {
        const char* slash = std::strrchr(info.dli_fname, '/');
        m.name = slash ? slash + 1 : info.dli_fname;
        m.base = uint64_t(reinterpret_cast<uintptr_t>(info.dli_fbase));
    } else {
        m.name = "?";  // (the kernel's vdso, anonymous code)
    }
    cache.emplace(page, m);
    return m;
}

void report() {
    static std::unordered_map<uint64_t, Module> modules;
    const int n = std::min(g_count.load(std::memory_order_acquire), kThreads);
    for (int s = 0; s < n; ++s) {
        Slot& slot = g_slots[s];
        if (!slot.used.load(std::memory_order_acquire)) continue;
        const uint32_t end = slot.written.load(std::memory_order_acquire);
        uint32_t begin = slot.read;
        if (end - begin > kRing) begin = end - kRing;  // (more than the ring holds: the newest kept)
        slot.read = end;
        const uint32_t total = end - begin;
        if (!total) continue;
        std::unordered_map<std::string, uint32_t> byModule;
        std::unordered_map<uint64_t, uint32_t> spots;  // libmain offset >> 8
        std::unordered_map<std::string, uint32_t> symbols;  // other libraries: "lib:symbol" (dladdr's nearest export)
        // (2026-12-03) and their busiest 256-byte spots ("libllvm-qgl.so+0x1A2B00"): a stripped library's samples all in
        // one or two spots are a loop waiting, spread over many spots work
        std::unordered_map<std::string, uint32_t> otherSpots;
        // (B0) the game thread's samples by frame type, over 60 s: the busiest spots of each (64-byte, the game library)
        // and each type's share outside it
        static std::unordered_map<uint64_t, uint32_t> kindSpots[4];
        static std::unordered_map<std::string, uint32_t> kindModules[4];
        static uint32_t kindTotal[4] = {};
        static int reportsSince = 0;
        const bool game = std::strcmp(slot.tag, "game") == 0;
        for (uint32_t i = begin; i != end; ++i) {
            const uint64_t raw = slot.pcs[i & (kRing - 1)];
            const uint64_t pc = raw & kPcMask;
            const Module m = module_of(pc, modules);
            ++byModule[m.name];
            if (game) {
                const int k = int(raw >> kKindShift) & 3;
                {
                    ++kindTotal[k];
                    ++kindModules[k][m.name];
                    if (m.name == "libmain.so" || m.name == "wwhd") ++kindSpots[k][(pc - m.base) >> 6];
                }
            }
            if (m.name == "libmain.so" || m.name == "wwhd") ++spots[(pc - m.base) >> 8];
            else {
                // (2026-12-04) each address's names looked up once and kept: dladdr searched the library's symbols for
                // every sample (on a Quest ~4,000 per report from the GPU driver's compiler threads alone, nearly all at
                // a few addresses), a burst of CPU every 10 s on the game's cores. Exact: by the address itself
                struct Names { std::string symbol, spot; };
                static std::unordered_map<uint64_t, Names> names;
                auto found = names.find(pc);
                if (found == names.end()) {
                    if (names.size() > 65536) names.clear();
                    Dl_info info{};
                    const char* sym = dladdr(reinterpret_cast<void*>(pc), &info) && info.dli_sname ? info.dli_sname : "?";
                    char spot[96];
                    std::snprintf(spot, sizeof spot, "%s+0x%llX", m.name.c_str(), (unsigned long long)(((pc - m.base) >> 8) << 8));
                    found = names.emplace(pc, Names{m.name + ":" + sym, spot}).first;
                }
                ++symbols[found->second.symbol];
                ++otherSpots[found->second.spot];
            }
        }
        std::vector<std::pair<std::string, uint32_t>> mods(byModule.begin(), byModule.end());
        std::sort(mods.begin(), mods.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        // (2026-12-03, a Quest 3S player's logs: two threads of the GPU driver's shader compiler, all their samples in
        // libllvm-qgl.so, a full core each all session, while the game's threads waited for a core 3.6-4.1 cores' worth
        // every 10 s and a late frame's render thread used 11-18 ms of its 46-77 ms) a thread of ours to follow by id
        // (add_thread) that runs 80 % or more in a GPU driver's shader compiler is given the lowest priority (nice 19):
        // it runs on cores the game's threads leave, never ahead of them. Once each. WWHD_DRIVER_COMPILER_NICE=0: as before
        {
            static const bool niceOn = [] { const char* e = std::getenv("WWHD_DRIVER_COMPILER_NICE"); return !(e && *e == '0'); }();
            const long tid = slot.tid.load(std::memory_order_relaxed);
            static long niced[kThreads] = {};
            const bool compiler = !mods.empty() && mods[0].first.find("llvm-qgl") != std::string::npos &&
                                  mods[0].second * 5 >= total * 4;
            if (niceOn && tid > 0 && compiler && niced[s] != tid) {
                niced[s] = tid;
                errno = 0;
                const int before = getpriority(PRIO_PROCESS, id_t(tid));
                const int r = setpriority(PRIO_PROCESS, id_t(tid), 19);
                log_msg("[perf] thread %ld: %.0f%% of its CPU time in the GPU driver's shader compiler (%s): its priority %s "
                        "(nice %d -> 19; the game's threads ahead of it; WWHD_DRIVER_COMPILER_NICE=0: left as it was)",
                        tid, 100.0 * mods[0].second / total, mods[0].first.c_str(), r == 0 ? "lowered" : "not lowered", before);
#ifdef WWHD_FAST_CORES
                // (2026-12-04, the owner: "ok move it off then") nice 19 left them at 73 to 87 % of a core each, on the same
                // cores as the game's threads: a Quest 3S player's log, the runtime's own counters, cores 3-5 (the game's)
                // 93 to 96 % busy, cores 0-2 at 28 to 38 %, cores 6-7 not given to it; the compiler 155 to 166 % of a core
                // of the three, all session, with no pipeline made in most windows. So it is kept off the fastest cores
                // (fast_cores::fastest, where the game's threads are placed): the cores it may run on less those, when any
                // are left. WWHD_DRIVER_COMPILER_CORES=0: left where it was
                static const bool coresOn = [] { const char* e = std::getenv("WWHD_DRIVER_COMPILER_CORES"); return !(e && *e == '0'); }();
                if (coresOn) {
                    int nFast = 0;
                    const cpu_set_t fast = fast_cores::fastest(nFast);
                    cpu_set_t allowed, slow;
                    CPU_ZERO(&slow);
                    if (nFast > 0 && sched_getaffinity(pid_t(tid), sizeof allowed, &allowed) == 0) {
                        for (int cpu = 0; cpu < CPU_SETSIZE && cpu < 64; ++cpu)
                            if (CPU_ISSET(cpu, &allowed) && !CPU_ISSET(cpu, &fast)) CPU_SET(cpu, &slow);
                        if (CPU_COUNT(&slow) > 0) {
                            const int ar = sched_setaffinity(pid_t(tid), sizeof slow, &slow);
                            log_msg("[perf] thread %ld (the GPU driver's shader compiler): %s cores %s, off the game's fastest "
                                    "(%s; was allowed %s; WWHD_DRIVER_COMPILER_CORES=0: left where it was)", tid,
                                    ar == 0 ? "moved to" : "not moved to", fast_cores::cpu_list(slow).c_str(),
                                    fast_cores::cpu_list(fast).c_str(), fast_cores::cpu_list(allowed).c_str());
                        } else {
                            log_msg("[perf] thread %ld (the GPU driver's shader compiler): left where it was (allowed only %s, "
                                    "all of them among the fastest %s)", tid, fast_cores::cpu_list(allowed).c_str(),
                                    fast_cores::cpu_list(fast).c_str());
                        }
                    }
                }
#endif
            }
        }
        std::string line;
        for (size_t i = 0; i < mods.size() && i < 8; ++i) {
            char part[96];
            std::snprintf(part, sizeof part, "%s%s %.1f%%", line.empty() ? "" : ", ", mods[i].first.c_str(),
                          100.0 * mods[i].second / total);
            line += part;
        }
        std::vector<std::pair<uint64_t, uint32_t>> top(spots.begin(), spots.end());
        std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        std::string where;
        for (size_t i = 0; i < top.size() && i < 25; ++i) {
            char part[48];
            std::snprintf(part, sizeof part, " +0x%llX %.1f%%", (unsigned long long)(top[i].first << 8),
                          100.0 * top[i].second / total);
            where += part;
        }
        // (the other libraries' busiest functions, by their nearest exported name: a driver's or a runtime's)
        std::vector<std::pair<std::string, uint32_t>> syms(symbols.begin(), symbols.end());
        std::sort(syms.begin(), syms.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        std::string other;
        for (size_t i = 0; i < syms.size() && i < 10; ++i) {
            char part[160];
            std::snprintf(part, sizeof part, "%s%s %.1f%%", other.empty() ? "" : ", ", syms[i].first.c_str(),
                          100.0 * syms[i].second / total);
            other += part;
        }
        std::vector<std::pair<std::string, uint32_t>> os(otherSpots.begin(), otherSpots.end());
        std::sort(os.begin(), os.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        std::string otherWhere;
        for (size_t i = 0; i < os.size() && i < 12; ++i) {
            char part[128];
            std::snprintf(part, sizeof part, " %s %.1f%%", os[i].first.c_str(), 100.0 * os[i].second / total);
            otherWhere += part;
        }
        if (game && ++reportsSince >= 6) {
            reportsSince = 0;
            static const char* const kinds[4] = {"logic frames", "in-between frames", "frames before pacing",
                                                 "slow logic frames (over 11 ms of its own)"};
            for (int k = 0; k < 4; ++k) {
                if (!kindTotal[k]) continue;
                std::vector<std::pair<std::string, uint32_t>> km(kindModules[k].begin(), kindModules[k].end());
                std::sort(km.begin(), km.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
                std::string kmods;
                for (size_t i = 0; i < km.size() && i < 6; ++i) {
                    char part[96];
                    std::snprintf(part, sizeof part, "%s%s %u", i ? ", " : "", km[i].first.c_str(), km[i].second);
                    kmods += part;
                }
                std::vector<std::pair<uint64_t, uint32_t>> ks(kindSpots[k].begin(), kindSpots[k].end());
                std::sort(ks.begin(), ks.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
                std::string kspots;
                for (size_t i = 0; i < ks.size() && i < 200; ++i) {
                    char part[40];
                    std::snprintf(part, sizeof part, " +0x%llX:%u", (unsigned long long)(ks[i].first << 6), ks[i].second);
                    kspots += part;
                }
                log_msg("[perf] game thread on %s (60 s, %u samples of 4 ms CPU; %zu spots of 64 bytes, the 200 busiest "
                        "listed): %s; spots:%s", kinds[k], kindTotal[k], ks.size(), kmods.c_str(), kspots.c_str());
                kindSpots[k].clear();
                kindModules[k].clear();
                kindTotal[k] = 0;
            }
        }
        log_msg("[perf] where the %s thread runs (10 s, %u samples of 4 ms CPU): %s; the game library's busiest spots:%s; "
                "elsewhere: %s; their busiest spots (%zu in all):%s", slot.tag, total, line.c_str(), where.c_str(),
                other.empty() ? "none" : other.c_str(), os.size(), otherWhere.empty() ? " none" : otherWhere.c_str());
    }
}

void reporter() {
    pthread_setname_np(pthread_self(), "pc sampler");
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(10));
        report();
    }
}
}  // namespace

void set_frame_kind(int kind) { g_frameKind.store(kind, std::memory_order_relaxed); }
uint32_t sample_index() {
    return t_slot >= 0 ? g_slots[t_slot].written.load(std::memory_order_relaxed) : 0;
}
void log_samples_since(uint32_t from, const char* what) {
    if (t_slot < 0) return;
    Slot& slot = g_slots[t_slot];
    const uint32_t end = slot.written.load(std::memory_order_relaxed);
    if (end - from > 256) return;
    std::string out;
    for (uint32_t i = from; i != end; ++i) {
        const uint64_t pc = slot.pcs[i & (kRing - 1)] & kPcMask;
        Dl_info info{};
        char part[96];
        if (dladdr(reinterpret_cast<void*>(pc), &info) && info.dli_fname) {
            const char* slash = std::strrchr(info.dli_fname, '/');
            const char* name = slash ? slash + 1 : info.dli_fname;
            const uint64_t off = pc - uint64_t(reinterpret_cast<uintptr_t>(info.dli_fbase));
            if (!std::strcmp(name, "wwhd") || !std::strcmp(name, "libmain.so"))
                std::snprintf(part, sizeof part, " +0x%llX", (unsigned long long)off);
            else
                std::snprintf(part, sizeof part, " %s:%s", name, info.dli_sname ? info.dli_sname : "?");
        } else {
            std::snprintf(part, sizeof part, " ?");
        }
        out += part;
    }
    log_msg("[perf] spike samples (%s; %u samples, one every 4 ms of its CPU):%s", what, end - from,
            out.empty() ? " none" : out.c_str());
}
void mark_slow_since(uint32_t from) {
    if (t_slot < 0) return;
    Slot& slot = g_slots[t_slot];
    const uint32_t end = slot.written.load(std::memory_order_relaxed);
    if (end - from > 64) return;  // (a pass of more than 256 ms: a pause or a load, not a heavy step)
    for (uint32_t i = from; i != end; ++i) {  // (this thread's own samples: its handler runs on it, not meanwhile)
        uint64_t& pc = slot.pcs[i & (kRing - 1)];
        pc = (pc & kPcMask) | (uint64_t(3) << kKindShift);
    }
}
void add_current_thread(const char* tag) {
    if (!enabled() || t_slot >= 0) return;
    static std::once_flag once;
    std::call_once(once, [] {
        struct sigaction sa {};
        sa.sa_sigaction = on_sigprof;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGPROF, &sa, nullptr) != 0) {
            log_msg("[perf] where the threads run: off (SIGPROF not taken: %d)", errno);
            return;
        }
        std::thread(reporter).detach();
        log_msg("[perf] where the threads run: on (every 4 ms of CPU time, logged every 10 s; WWHD_HOST_SAMPLER=0 off)");
    });
    const int s = g_count.fetch_add(1, std::memory_order_acq_rel);
    if (s >= kThreads) return;
    Slot& slot = g_slots[s];
    std::snprintf(slot.tag, sizeof slot.tag, "%s", tag);
    clockid_t clock;
    if (pthread_getcpuclockid(pthread_self(), &clock) != 0) return;
    sigevent ev{};
    ev.sigev_notify = SIGEV_THREAD_ID;
    ev.sigev_signo = SIGPROF;
    ev._sigev_un._tid = int(syscall(SYS_gettid));  // (bionic and glibc both name it so)
    if (timer_create(clock, &ev, &slot.timer) != 0) {
        log_msg("[perf] where the %s thread runs: no timer (%d)", tag, errno);
        return;
    }
    t_slot = s;
    slot.ownTid.store(long(syscall(SYS_gettid)), std::memory_order_relaxed);
    slot.used.store(true, std::memory_order_release);
    itimerspec spec{};
    spec.it_interval.tv_nsec = kIntervalNs;
    spec.it_value.tv_nsec = kIntervalNs;
    timer_settime(slot.timer, 0, &spec, nullptr);
}
bool sampled(long tid) {
    for (int i = 0; i < kThreads; ++i)
        if (g_slots[i].used.load(std::memory_order_acquire) &&
            (g_slots[i].tid.load(std::memory_order_relaxed) == tid || g_slots[i].ownTid.load(std::memory_order_relaxed) == tid))
            return true;
    return false;
}
bool add_thread(long tid, const char* tag) {
    if (!enabled() || tid <= 0 || sampled(tid)) return false;
    static std::atomic<int> others{0};
    if (others.load() >= 2) return false;
    static std::once_flag once;  // (the handler, as add_current_thread sets it, when none of ours has yet)
    std::call_once(once, [] {
        struct sigaction cur {};
        if (sigaction(SIGPROF, nullptr, &cur) == 0 && cur.sa_sigaction == on_sigprof) return;
        struct sigaction sa {};
        sa.sa_sigaction = on_sigprof;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGPROF, &sa, nullptr);
        std::thread(reporter).detach();
    });
    const int s = g_count.fetch_add(1, std::memory_order_acq_rel);
    if (s >= kThreads) return false;
    ++others;
    Slot& slot = g_slots[s];
    std::snprintf(slot.tag, sizeof slot.tag, "%s", tag);
    // the thread's own CPU-time clock (Linux's MAKE_THREAD_CPUCLOCK(tid, CPUCLOCK_SCHED): its time running only)
    const clockid_t clock = clockid_t((~uint32_t(tid)) << 3 | 6);
    sigevent ev{};
    ev.sigev_notify = SIGEV_THREAD_ID;
    ev.sigev_signo = SIGPROF;
    ev._sigev_un._tid = int(tid);
    slot.tid.store(tid, std::memory_order_relaxed);
    if (timer_create(clock, &ev, &slot.timer) != 0) {
        log_msg("[perf] where thread %ld (%s) runs: no timer (%d)", tid, tag, errno);
        slot.tid.store(0, std::memory_order_relaxed);
        return false;
    }
    slot.used.store(true, std::memory_order_release);
    itimerspec spec{};
    spec.it_interval.tv_nsec = kIntervalNs;
    spec.it_value.tv_nsec = kIntervalNs;
    timer_settime(slot.timer, 0, &spec, nullptr);
    log_msg("[perf] where thread %ld (%s) runs: sampled from now (one of the busiest threads not ours; every 4 ms of its "
            "CPU time, its own timer)", tid, tag);
    return true;
}
}  // namespace pc_sampler

#else
namespace pc_sampler {
void add_current_thread(const char*) {}
bool add_thread(long, const char*) { return false; }
bool sampled(long) { return false; }
void set_frame_kind(int) {}
uint32_t sample_index() { return 0; }
void mark_slow_since(uint32_t) {}
void log_samples_since(uint32_t, const char*) {}
}  // namespace pc_sampler
#endif
