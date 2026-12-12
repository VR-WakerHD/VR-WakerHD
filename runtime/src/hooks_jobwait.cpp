// The game's wait for its worker's jobs: it gives up the CPU while it waits, instead of spinning
// (tools/recomp/hooks_perf.txt @027596D4).
//
// f_02759564 (USA) hands its jobs to the worker thread (WorkerMgr/Worker1, Worker2: guest threads of their own), then
// waits for them in a loop (027596D4 .. 02759734): every job's busy word (+0x98) read, and the whole scan started again
// at 027596D4 while any is still set. On the Wii U's three cores that spin cost nothing anyone else needed. A Quest 3S
// player's log (994b949, the per-thread CPU sampler): 46 to 71 % of the game thread's CPU time in this one loop, while the
// worker it waits for ran 3 % of the time and waited for a core 13 to 14 % (the process on 3 cores, all busy): the spin
// took the core the worker needed, and the game logic ran 22 to 23 steps a second of 30.
//
// The hook runs just before 027596D4, so at the scan's start and at each scan again. The first two passes of a wait run
// as before (the jobs are often done already); from the third, each pass yields its core, and from the 64th it sleeps
// 20 us (the worker still not done: the core is better used by anyone else). A pass more than 1 ms after the last one is
// a new wait. The game still waits until every job is done, as it did: only its waiting is cheaper.
// WWHD_JOB_WAIT_SPIN=1: the game's own spin, as before.
#include "runtime.h"
#ifdef __ANDROID__
#include "platform/quest_theater.h"
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <thread>

namespace {
thread_local std::chrono::steady_clock::time_point t_lastPass{};
thread_local uint32_t t_passes = 0;
bool yields() {
    static const bool on = [] {
        const char* e = std::getenv("WWHD_JOB_WAIT_SPIN");
        const bool v = !(e && *e == '1');
        LOG("[perf] the game's wait for its worker's jobs (027596D4): %s",
            v ? "yields its core while the jobs run (WWHD_JOB_WAIT_SPIN=1: spins as the game did)"
              : "spins as the game did (WWHD_JOB_WAIT_SPIN=1)");
        return v;
    }();
    return on;
}
}  // namespace

// (diagnostics, the 90 fps investigation) the game thread's time in these waits, summed (perf_monitor.cpp logs it)
std::atomic<uint64_t> g_jobWaitNs{0}, g_jobWaits{0}, g_jobsStolen{0}, g_jobStealCalls{0};

// The game thread runs the jobs no worker has taken yet, instead of waiting for a worker to take them (2026-12-06, the
// 90 fps investigation: the longest stalls of the owner's 22:31 log, 32.5 to 56.7 ms in-between frames, were the game
// thread in this wait). f_02759564's manager (r30 here) holds its job queues at +0x4C (count +0x50); each queue is a
// job queue whose own drain, 027588DC (queue, most jobs, &taken, worker), takes the next jobs under the queue's
// spinlock (+0x10: next +0x68 of +0x64) and runs each (its invoke, vtable +0xC), with every write of a worker's state
// (+0x98) guarded by a worker being given: built to be drained without one. Called here once a wait begins, for every
// queue whose vtable holds that drain (only that job queue class), with no worker: the jobs left in the queues run on
// the game thread now; the workers keep the ones they took, and the wait goes on for those as before.
// Off by default (2026-12-06, the owner's choice): with the workers outside the per-core scheduling and on cores of their
// own (threads.cpp, core_groups.h) the worker waits fell to 3.6-6.2 ms a second and no stall after a load was this wait;
// not yet run in the headset. WWHD_JOB_STEAL=1: on
static bool steal_on() {
    static const bool on = [] {
        const char* e = std::getenv("WWHD_JOB_STEAL");
        const bool v = e && *e == '1';
        LOG("[perf] the game's job queues: %s", v ? "the game thread runs the jobs no worker has taken yet while it waits "
                                                     "(WWHD_JOB_STEAL=1)"
                                                   : "the game thread only waits (WWHD_JOB_STEAL=1: it runs the jobs not "
                                                     "yet taken)");
        return v;
    }();
    return on;
}
constexpr uint32_t kDrain = 0x027588DC;
static void steal_jobs(Cpu* c) {
    const uint32_t mgr = c->r[30];
    if (!mgr) return;
    const uint32_t n = ld32(mgr + 0x50), arr = ld32(mgr + 0x4C), cap = ld32(mgr + 0x48);
    if (!arr || n == 0 || n > 64) return;
    static const uint32_t taken = mem::host_alloc(16, 16);
    const Cpu saved = *c;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t q = i < cap ? ld32(arr + 4 * i) : ld32(arr);
        if (!q) continue;
        const uint32_t vt = ld32(q);
        bool isQueue = false;
        for (uint32_t k = 0; k < 0x40 && vt; k += 4)
            if (ld32(vt + k) == kDrain) { isQueue = true; break; }
        if (!isQueue) continue;
        st32(taken, 0);
        guest_call(c, kDrain, {q, 0x7FFFFFFFu, taken, 0});
        g_jobsStolen.fetch_add(ld32(taken), std::memory_order_relaxed);
        g_jobStealCalls.fetch_add(1, std::memory_order_relaxed);
    }
    *c = saved;
}

extern "C" void site_027596D4(Cpu* c) {
    // (a new wait: the jobs still queued run here first)
    if (std::chrono::steady_clock::now() - t_lastPass > std::chrono::milliseconds(1) && steal_on()) steal_jobs(c);
    const auto now = std::chrono::steady_clock::now();
    if (now - t_lastPass <= std::chrono::milliseconds(1))
        g_jobWaitNs.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now - t_lastPass).count()),
                              std::memory_order_relaxed);
    else
        g_jobWaits.fetch_add(1, std::memory_order_relaxed);
    if (!yields()) { t_lastPass = now; return; }
    if (now - t_lastPass > std::chrono::milliseconds(1)) t_passes = 0;  // (a new wait)
    t_lastPass = now;
    if (++t_passes <= 2) return;
#if !defined(__ANDROID__) && !defined(WWHD_STEAM_FRAME_NATIVE)
    // (Steam Frame - Native as the Quest, 2026-12-09: the Quest's improvements brought to the Steam Frame; the same mobile
    // chip family, where the spin took 46-71 % of the game thread's CPU on a Quest)
    // (a PC: a yield only. Windows sleeps a whole timer tick, 1 ms or more; on Linux the 20 us are 73, measured 2026-11-29,
    // and a wait of 50 us to 1 ms ended 20 to 70 us late. A PC has the cores; the sleep is for the Quest's three)
    std::this_thread::yield();
#else
    if (t_passes < 64) std::this_thread::yield();
    else std::this_thread::sleep_for(std::chrono::microseconds(20));
#endif
}

// The game thread's wait for the uniform uploads (PipelineFrameQueue::finishFrame, 027F9994): it queues a last message to
// the "update_ubo" thread, then takes the queue's lock (+0x1C), reads the finished flag (+0x388), releases the lock and
// starts again (027F99D8 .. 027F99F0) until that thread has set the flag, under the same lock. (2026-12-11, a Quest 3S
// player's log, v0.8.0+2418: 18 to 32 % of the game thread's CPU samples in this loop in the later part of the session,
// update_ubo running 2 to 3 % of the time and waiting 15 to 22 % for one of the game's three cores)
// The hook runs just before 027F99E0: the lock released, not yet taken again, so a thread that gives up its core here
// never keeps update_ubo from the flag. The first two passes of a wait run as before; from the third each yields, and
// from the 64th it sleeps 20 us, as the wait above. The game still waits until the uploads are done. A Quest only (the
// owner's choice): every other platform spins as the game did. WWHD_UBO_WAIT_SPIN=1 / 0: spins / yields anywhere
extern "C" void site_027F99E0(Cpu*) {
    static const bool on = [] {
        const char* e = std::getenv("WWHD_UBO_WAIT_SPIN");
#ifdef __ANDROID__
        const bool v = e && *e ? *e == '0' : quest_theater::device();
#else
        const bool v = e && *e == '0';
#endif
        if (v) LOG("[perf] the game's wait for its uniform uploads (027F9994): yields its core while update_ubo runs "
                   "(WWHD_UBO_WAIT_SPIN=1: spins as the game did)");
        return v;
    }();
    if (!on) return;
    thread_local std::chrono::steady_clock::time_point last{};
    thread_local uint32_t passes = 0;
    const auto now = std::chrono::steady_clock::now();
    if (now - last > std::chrono::milliseconds(1)) passes = 0;  // (a new wait)
    if (++passes > 2) {
        if (passes < 64) std::this_thread::yield();
        else std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
    last = std::chrono::steady_clock::now();  // (after the yield: it may keep this thread off its core for longer)
}
