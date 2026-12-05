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

extern "C" void site_027596D4(Cpu*) {
    if (!yields()) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - t_lastPass > std::chrono::milliseconds(1)) t_passes = 0;  // (a new wait)
    t_lastPass = now;
    if (++t_passes <= 2) return;
#ifndef __ANDROID__
    // (a PC: a yield only. Windows sleeps a whole timer tick, 1 ms or more; on Linux the 20 us are 73, measured 2026-11-29,
    // and a wait of 50 us to 1 ms ended 20 to 70 us late. A PC has the cores; the sleep is for the Quest's three)
    std::this_thread::yield();
#else
    if (t_passes < 64) std::this_thread::yield();
    else std::this_thread::sleep_for(std::chrono::microseconds(20));
#endif
}
