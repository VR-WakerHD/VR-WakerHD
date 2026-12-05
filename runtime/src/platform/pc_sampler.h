#pragma once
// Where the threads that make the frames spend their CPU time (Android and Linux; nothing elsewhere), always on: a
// Quest 3S player's logs had the game logic at 13 to 28 steps a second of 30 and the render thread at 25 to 38 us a
// draw, and no log said which code took the time. (2026-11-27, the owner: "make the game logic run better".)
//
// Each registered thread gets a timer on its own CPU-time clock (pthread_getcpuclockid): every 4 ms of the CPU time it
// uses, SIGPROF goes to that thread, and the handler copies the interrupted pc into a ring (no lock, no allocation).
// The timer runs only while the thread runs, so a thread waiting is not woken. Every 10 s a reporter thread of its own
// logs, per thread, the share of samples in each library (the game's libmain, the Vulkan driver, libc...) and the 25
// busiest 256-byte spots of libmain as offsets ("libmain+0x1A2B00 4.1%"). tools/android: those offsets name the game's
// functions offline with the build's symbol map (build/personal/<apk>.symbols.txt). WWHD_HOST_SAMPLER=0 turns it off.
namespace pc_sampler {
void add_current_thread(const char* tag);  // tag: "game", "render" (at most 4 threads)
// (2026-12-03) another thread of the process by its id (the busiest ones that are not ours: fast_cores.h): its CPU-time
// clock's timer signals that thread alone, so the frame threads do no work for it. At most 2; false when not taken
bool add_thread(long tid, const char* tag);
// a thread the sampler follows already
bool sampled(long tid);
}
