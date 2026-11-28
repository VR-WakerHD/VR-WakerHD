// pc_sampler.h: where the frame threads' CPU time goes (Android and Linux)
#include "pc_sampler.h"

#if defined(__linux__) && (defined(__aarch64__) || defined(__x86_64__))
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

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
constexpr int kThreads = 4;
constexpr uint32_t kRing = 1u << 14;  // samples kept between reports (10 s at 250 a second is 2,500)
constexpr long kIntervalNs = 4'000'000;  // 4 ms of the thread's own CPU time
struct Slot {
    char tag[16] = {};
    std::atomic<bool> used{false};
    std::atomic<uint32_t> written{0};  // (the handler only)
    uint32_t read = 0;                 // (the reporter only)
    uint64_t pcs[kRing] = {};
    timer_t timer{};
};
Slot g_slots[kThreads];
std::atomic<int> g_count{0};
thread_local int t_slot = -1;

void on_sigprof(int, siginfo_t*, void* context) {
    const int s = t_slot;
    if (s < 0) return;  // (a thread not registered: nothing)
    const auto* uc = static_cast<const ucontext_t*>(context);
#if defined(__aarch64__)
    const uint64_t pc = uc->uc_mcontext.pc;
#else
    const uint64_t pc = uint64_t(uc->uc_mcontext.gregs[REG_RIP]);
#endif
    Slot& slot = g_slots[s];
    const uint32_t i = slot.written.load(std::memory_order_relaxed);
    slot.pcs[i & (kRing - 1)] = pc;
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
        for (uint32_t i = begin; i != end; ++i) {
            const uint64_t pc = slot.pcs[i & (kRing - 1)];
            const Module m = module_of(pc, modules);
            ++byModule[m.name];
            if (m.name == "libmain.so" || m.name == "wwhd") ++spots[(pc - m.base) >> 8];
        }
        std::vector<std::pair<std::string, uint32_t>> mods(byModule.begin(), byModule.end());
        std::sort(mods.begin(), mods.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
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
        log_msg("[perf] where the %s thread runs (10 s, %u samples of 4 ms CPU): %s; the game library's busiest spots:%s",
                slot.tag, total, line.c_str(), where.c_str());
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
    slot.used.store(true, std::memory_order_release);
    itimerspec spec{};
    spec.it_interval.tv_nsec = kIntervalNs;
    spec.it_value.tv_nsec = kIntervalNs;
    timer_settime(slot.timer, 0, &spec, nullptr);
}
}  // namespace pc_sampler

#else
namespace pc_sampler {
void add_current_thread(const char*) {}
}  // namespace pc_sampler
#endif
