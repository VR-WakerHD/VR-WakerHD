// How many refresh fills a game frame's slot has room for on a Quest 3 or Quest 3S (vr_vulkan.cpp fills_left;
// docs/VR_FRAME_RATE.md, "Quest 3: the fills that were never sent"). Pure: late_fills_test checks it.
//
// At Capped 30 on 90 Hz a game frame has a slot of three refreshes: its own and two that a fill (the last frame again,
// turned on by the stick's turn) can take. A fill holds the render thread for a refresh, so the next frame starts that
// much later: only as many as leave it time. The frame's time is its WORK: the first version (2026-11-26) took the whole
// time from the last fill to the frame's end, the waiting for the 30 fps slot in it, which is always the whole slot at a
// capped rate: no fill, for good, and the turn smoothing never ran (a Quest 3S player's "ghosting", 2026-12-13).
#pragma once
#include <algorithm>
#include <cstdint>

namespace vr::late_fills {

// (render thread) its time with no commands to run, summed while `measure` is on (gx2_core.cpp render_thread_main)
inline bool g_measure = false;
inline uint64_t g_idleNs = 0;

struct Planner {
    double work = 0;  // the render thread's work a frame, in refreshes, smoothed (0: not measured yet)
    int last = 0;     // the fills given to the last frame
    // the guard: real frames late while fills are given (over kJudged of them)
    static constexpr int kJudged = 60;
    static constexpr double kLateShare = 0.25, kPauseSeconds = 10, kPauseMost = 80;
    int judged = 0, late = 0;
    double pause = kPauseSeconds, pausedUntil = -1;

    // a frame's work (refreshes): up quickly, down slowly, so one heavy stretch is not filled into
    void measured(double refreshes) {
        if (!(refreshes >= 0)) return;
        work = work <= 0 ? refreshes : work + (refreshes - work) * (refreshes > work ? 0.4 : 0.1);
    }
    // the fills for this frame, of `planned` (its slot: planned + 1 refreshes). gpu: the GPU's time a frame (refreshes,
    // 0: not known). lead: from xrWaitFrame's return to that frame's display time (refreshes). now: seconds
    int fills(int planned, double gpu, double lead, double now) {
        int give = 0;
        if (planned > 0 && work > 0 && now >= pausedUntil) {
            const double slot = planned + 1;
            for (int k = planned; k > 0 && !give; --k) {
                const double more = k > last ? 0.1 : 0.0;  // (one fill more only with room to spare: no flapping)
                // the render thread: k refreshes held, then the next frame's work, done before its slot
                const bool cpu = k + work + 0.15 + more <= slot;
                // the GPU: started k refreshes later, done a refresh before the frame is shown (the runtime's own pass)
                const bool gpuFits = gpu <= 0 || (gpu <= 0.95 * slot && k + 0.2 + gpu + 1.0 + more <= slot + lead);
                if (cpu && gpuFits) give = k;
            }
        }
        return last = give;
    }
    // a real frame shown: late (more refreshes after the last than its slot) or not. True: fills just paused
    bool shown(bool wasLate, double now) {
        if (last <= 0) return false;
        ++judged, late += wasLate;
        if (judged < kJudged) return false;
        const bool tooLate = late > kJudged * kLateShare;
        judged = late = 0;
        if (tooLate) {
            pausedUntil = now + pause;
            pause = std::min(pause * 2, kPauseMost);
            last = 0;
        } else {
            pause = kPauseSeconds;
        }
        return tooLate;
    }
};

// The game's frames started earlier while some come late: their whole way (the game's step, then its draws) takes a
// little over the slot now and then. The hold shows a frame that is ready early on its slot all the same, so an earlier
// start only adds time. A millisecond more after kLate late of kJudged frames, one less after kCalm good rounds
struct Lead {
    static constexpr int kJudged = 60, kLate = 3, kCalm = 15, kMostMs = 5;  // (a round: 2 s at 30 fps)
    int judged = 0, late = 0, calm = 0, ms = 0;
    void frame(bool wasLate) {
        ++judged, late += wasLate;
        if (judged < kJudged) return;
        if (late >= kLate) ms = std::min(ms + 1, kMostMs), calm = 0;
        else if (late == 0 && ++calm >= kCalm) ms = std::max(ms - 1, 0), calm = 0;
        judged = late = 0;
    }
};

}  // namespace vr::late_fills
