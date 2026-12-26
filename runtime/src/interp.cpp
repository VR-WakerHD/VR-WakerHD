#include <string>
#include <sched.h>
namespace perf_monitor { void start(); }
namespace threads { std::string take_main_waits(); }
#if __has_include(<sys/resource.h>)  // (Linux, Android, macOS: thread_switches; not on Windows)
#include <sys/resource.h>
#endif
#include <time.h>
#include "draw_census.h"
#include "platform/pc_sampler.h"
#include "mods/map_hud.h"
#include "mods/game_progress_host.h"
#include "mods/player_models.h"
#include "mods/achievements_host.h"
#include "interp.h"
#include "aspect.h"
#include "interp_prerun_cams.h"
#include "dsweep.h"
#include "mods/story_native_restore_resume.h"
namespace ax { void step_clock_release(); }  // hle/ax.cpp (WWHD_TEST_STEP_CLOCK)
namespace interp {class NativeResumeBoundaryIssuer {public:static void after_service(Cpu*c){story_native_restore_resume::LoadWindow::service_return(c);}};}
#include "countdown.h"
#include "mods/guest_mods.h"
#include "mods/mods.h"
#include "mods/vr_controls.h"
#include "mods/packages.h"
// Frame interpolation (60, 120 or 240 fps output, game logic unchanged at 30 steps per second).
//
// With interpolation on, the main loop body runs N+1 times per logic step (N in-between frames:
// 1 at 60 fps, 3 at 120, 7 at 240; the virtual vsync of gx2_core.cpp ticks fast enough for them)
// but the game logic only on the first pass of each step:
//   logic pass:  logic advances S -> S+1; everything is drawn at t = 1/(N+1) between S and S+1
//   hold pass k (k = 1..N): no logic (no execute/create/delete, scene management, counters, audio,
//                HD UI screen updates);
//                everything is drawn again at t = (k+1)/(N+1); the last one (k = N) draws S+1
//                exactly and records it as the "before" of the next step's blended frames
// The painter at the start of each pass renders the previous pass's draw lists, so at 60 fps the
// screen shows halfway(S,S+1), S+1, halfway(S+1,S+2), S+2, ... and at 120 fps
// S+1/4, S+1/2, S+3/4, S+1, ...
// Hold passes 1..N-1 are "blended hold passes": no logic, but drawn blended like the logic pass.
// Everything that blends (camera, model matrices here; effects in interp_fx.cpp) takes the
// fraction from pass_t(); at 60 fps (t = 1/2) the arithmetic is bit-identical to the original
// halfway code (lerp_f() and friends special-case 1/2).
//
// Main loop functions in WWHD: see tools/recomp/hooks.txt and docs/decomp-notes.md.
// Camera layout (camera_draw, 024FFC40): near +0xCC, far +0xD0, fovy +0xD4, aspect +0xD8,
// eye +0xDC, center +0xE8, up +0xF4, bank (s16) +0x100.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "framegen.h"
#include "interp_camera.h"
#include "interp_fade.h"
#include "interp_hold.h"
#include "interp_joints.h"
#include "interp_keep.h"
#include "interp_listener.h"
#include "interp_nodraw.h"
#include "interp_pacing.h"
#include "aspect.h"
#include "interp_sploosh.h"
#include "mods/fast_forward.h"
#include "guest_addr.h"
#include "render_prof.h"
#include "perf_metrics.h"
#include "runtime.h"
#include "savestate.h"
#include "game_hooks.h"
#if WWHD_DECOMP
#include "t60/t60.h"  // true 60 Hz logic, decomp build: its steps ride on these passes
#include "t60/t60_draw.h"  // (converted processes drawn at the interpolated world's phase)
#include "t60/t60_ui.h"  // (converted UI systems step on every step)
#include "t60/t60_audio.h"  // (the sound system: once per 30 Hz frame, starts from every step)
#endif
#include "gx2/gx2.h"
#include "gx2/gx2_cmd.h"
#include "write_watch.h"
#include "gfx/renderer.h"
#ifdef WWHD_DECOMP_FAST
#include "cheapib/cheapib.h"  // cheap in-between frames (decomp build, fast mode; WWHD_CHEAPIB)
#define CHEAPIB(x) cheapib::x
#define CHEAPIB_MODELS(x) interp::cheapib_models::x  // (stage 1's model patch: cheapib/cheapib_models.h)
#include "drawoff/drawoff.h"  // the DrawDone wait off the critical path (decomp build, fast mode; WWHD_DRAWOFF)
#define DRAWOFF(x) drawoff::x
#define DRAWOFF_LEAD(tick) ((tick) * (1 + drawoff::frames_in_flight()))  // (paced_pass_start)
#include "drawoff/gpu_cap.h"  // the plan counts the GPU's time per frame (WWHD_DRAWOFF_GPU_CAP)
#define DRAWOFF_GPU_CAP(n, step) drawoff::gpu_cap::cap(n, step)
#else
#define CHEAPIB(x) ((void)0)
#define CHEAPIB_MODELS(x) ((void)0)
#define DRAWOFF(x) ((void)0)
#define DRAWOFF_LEAD(tick) tick
#define DRAWOFF_GPU_CAP(n, step) (n)
#endif
#include "mods/link_appearance.h"
#include "mods/link_masks.h"
#ifdef WWHD_VR
#include "vr/vr_game.h"
#include "vr/vr.h"
#endif
#ifdef WWHD_VK_SMOOTH
#include "gfx/vulkan/frame_breakdown.h"
#include "gfx/vulkan/smooth_defaults.h"
#include "fade_hold.h"
#endif


extern "C" {
void f_025F172C_orig(Cpu* c);  // main loop body
void f_0203593C_orig(Cpu* c);  // per-frame function (HD systems around the loop body)
void f_020315CC_orig(Cpu* c);  // audio frame callback (JAIZelBasic::gframeProcess)
void f_0202FA3C_orig(Cpu* c);  // HD sound player update (updateSoundPlayer)
void f_02032FE8_orig(Cpu* c);
void f_020357CC_orig(Cpu* c);
void f_025EE048_orig(Cpu* c);
void f_02756170_orig(Cpu* c);
void f_02617AF4_orig(Cpu* c);
void f_02614F74_orig(Cpu* c);
void f_0273841C_orig(Cpu* c);
void f_0270870C_orig(Cpu* c);
void f_0255E854_orig(Cpu* c);
void f_02738438_orig(Cpu* c);
void f_0278FEBC_orig(Cpu* c);
void f_027199C0_orig(Cpu* c);
void f_02618940_orig(Cpu* c);
void f_02728A74_orig(Cpu* c);
void f_02039834_orig(Cpu* c);

void f_025D42EC(Cpu* c);       // fapGm_Execute
void f_025DE788_orig(Cpu* c);  // fpcEx_Handler
void f_025DE024_orig(Cpu* c);  // fpcDt_Handler
void f_025E0EE4_orig(Cpu* c);  // fpcPi_Handler
void f_025DDCEC_orig(Cpu* c);  // fpcCt_Handler
void f_025D42C4_orig(Cpu* c);  // fapGm_After
void f_0200E6EC_orig(Cpu* c);  // cCt_Counter
void f_024FFC40_orig(Cpu* c);  // camera_draw
void f_025E1B44_orig(Cpu* c);  // mDoAud_getCameraInfo
void f_02027754_orig(Cpu* c);  // JAIZelBasic::setCameraPolygonPos
void f_0201EBA0_orig(Cpu* c);
void f_025E1988_orig(Cpu* c);
void f_025E19CC_orig(Cpu* c);
void f_025E1A04_orig(Cpu* c);
void f_025E1A40_orig(Cpu* c);
void f_025E1A7C_orig(Cpu* c);
void f_025E1AA4_orig(Cpu* c);
void f_027F55FC_orig(Cpu* c);  // J3DModel::viewCalc
void f_027F5018_orig(Cpu* c);  // J3DModel UBO update

}

namespace test_aids { void logic_step(uint64_t step); uint64_t origin_step(); }

namespace interp {

// Keep periodic diagnostic I/O off the game thread unless requested. Model
// cleanup and the pacing counters still run regardless of whether logs are on.
static bool performance_reports() {
    static const bool on = getenv("WWHD_INTERP_PASS_STATS") || getenv("WWHD_LOG_FLIP_PACING") || getenv("WWHD_VK_STATS");
    return on;
}

// Output frame rate with interpolation: 40, 60, 90, 120 or 240 (in-between frames per step: fps/30 - 1;
// at 40 fps one per three steps, pacing::is_fps40; 90 fps: 2, on the 120 fps virtual vsync,
// pacing::is_fps90). WWHD_INTERP_FPS=40|60|90|120|240 sets it at start (and switches interpolation on); it wins over the
// saved choice and is not saved.
using pacing::valid_fps;
static const int g_env_fps = [] { const char* e = getenv("WWHD_INTERP_FPS"); return e ? valid_fps(atoi(e)) : 0; }();
static std::atomic<int> g_fps{g_env_fps ? g_env_fps : 60};
// WWHD_TRUE60=1 (True 60 was retired): starts 60 fps frame interpolation like WWHD_INTERP=1
static bool env_true60() {
    const char* e = getenv("WWHD_TRUE60");
    return e && atoi(e) != 0;
}
static std::atomic<bool> g_on{[] {
    const char* e = getenv("WWHD_INTERP");
    if (!e && env_true60()) {
        LOG("[interp] WWHD_TRUE60 is no longer supported (True 60 was retired): 60 fps frame interpolation instead");
        return true;
    }
    return e ? atoi(e) != 0 : g_env_fps != 0;
}()};
// VR (vr.frameRate, pacing::VrFrameMode): set each headset frame while a session runs; its 30 fps mode turns frame
// interpolation off for the session, without changing the saved choice
static std::atomic<int> g_vr_mode{pacing::kVrUnlocked};
// (set_vr_frame_mode; in effect from the next logic step. (tests) WWHD_INTERP_VR_MODE=0..6 sets it without a headset,
// with WWHD_INTERP_VR_HZ)
static std::atomic<int> g_vr_mode_next{[] {
    const char* e = getenv("WWHD_INTERP_VR_MODE");
    return e ? std::clamp(atoi(e), int(pacing::kVrUnlocked), int(pacing::kVrLastMode)) : int(pacing::kVrUnlocked);
}()};
// vr.frameRate=auto (pacing::auto_rate_step, game thread): its state while it is chosen
static bool g_auto_on = false;
static pacing::AutoRate g_auto;
static std::atomic<bool> g_vr_streamed{false};  // a streamed headset (set_vr_streamed): Auto's longer waits
static std::atomic<bool> g_vr_stream_rates{false};  // (set_vr_stream_rates)
static std::atomic<bool> g_vr_runtime_paced{false};  // (set_vr_runtime_paced)
static std::atomic<bool> g_vr_runtime_slow{false};   // (set_vr_runtime_slow)
// (note_vr_missed_refresh, render thread writes) misses in the current second, and until when one in-between frame is
// held back (steady clock ns; 0: none)
static int64_t g_vr_miss_window = 0;
static int g_vr_misses = 0;
// (2026-12-03, a Windows player's log, RTX 4090, PS VR2 through SteamVR, Capped 90) Capped's even half began on 3 late
// frames within one second: brief stalls (2 to 12 late frames in 10 s at 90, under 1.5 % of frames, each reaching
// xrWaitFrame after its slot had opened) sent the game to 45 fps for 5, 10, 20, 40, then 60 s at a time, most of the
// session, while at 45 that PC had no late frame at all. Now the even half needs the full rate not held over a stretch:
// kHalfMisses late frames within kHalfWindow (10 % of the frames late for 3 s at 90 Hz). The times of the last ones
constexpr int kHalfMisses = 27;
constexpr int64_t kHalfWindow = 3'000'000'000LL;
static int64_t g_capped_miss_at[kHalfMisses] = {};
static int g_capped_miss_next = 0;
static std::atomic<int64_t> g_vr_miss_hold_until{0};
static std::atomic<uint64_t> g_vr_miss_total{0};  // (every miss noted: the log)
// (2026-12-04, the owner's log: Auto went from 90 to 45 fps after a hitch whose late frames were of no normal play, 15 of
// them a shader made or a load, and judged its 3 s window at 69 %; Capped had left such misses out since 2026-12-02, Auto
// had not) the misses of normal play only: Auto Mode's share (auto_rate_after_step); and when the last of no normal play
// was, so the steps around it are not judged either (their in-between frames were held back by the same hitch)
static std::atomic<uint64_t> g_vr_miss_play{0};
static std::atomic<int64_t> g_vr_noplay_miss_at{0};
// (2026-12-01, the owner's audit: a PS VR2 player at Capped 90 judged at 61-64 fps, 2.1-2.2 frames a step all along)
// Capped at the full rate, misses that repeat no longer hold one in-between frame back (2 frames a step: 60 fps on a
// 90 Hz headset, a frame shown for 1 refresh and the next for 2, uneven by construction; and the hold's last step left
// misses of its own, so it began again at once). The game goes to an even half instead (45 at 90 Hz, every frame 2
// refreshes, the refreshes filled as at Capped 45) for a while, then tries the full rate again: 5 s, doubled each time
// it has to come back within 30 s of the last try, up to 60 s. WWHD_VR_CAPPED_FALLBACK=0: the hold as before
static std::atomic<int64_t> g_capped_half_until{0};   // steady clock ns: at half until then (0: not)
static std::atomic<int64_t> g_capped_half_ended{0};   // when the last stay at half ended (game thread)
static std::atomic<int64_t> g_capped_half_stay{0};    // its length (ns)
static std::atomic<uint64_t> g_capped_half_times{0};  // stays this session (the log)
static bool capped_fallback_on() {
    static const bool on = [] {
        const char* e = getenv("WWHD_VR_CAPPED_FALLBACK");
        return !(e && *e == '0');
    }();
    return on;
}
// (tests) WWHD_INTERP_VR_HZ=90: a headset's rate without one (desktop stereo runs at the headset's frame schedule: 3
// frames a step at 90 Hz); a VR session sets its headset's rate over it
static std::atomic<int> g_vr_hz{[] { const char* e = getenv("WWHD_INTERP_VR_HZ"); return e ? std::max(0, atoi(e)) : 0; }()};
int fps();
// a VR mode that draws 30 fps (the half cap at 60 Hz, at 72 Hz the closest below 36; the old 30 fps setting) turns frame
// interpolation off for the session, without changing the saved choice
static bool vr_original() {
    const int hz = g_vr_hz.load(std::memory_order_relaxed);
    return hz && pacing::cap_fps_vr_mode(fps(), hz, g_vr_mode.load(std::memory_order_relaxed),
                                         g_vr_stream_rates.load(std::memory_order_relaxed)) == 30;
}
bool interp_on() { return g_on.load(std::memory_order_relaxed) && !mods::fast_forward_active() && !vr_original(); }
// the pass structure below: logic passes and in-between "hold" passes (frame interpolation)
bool enabled() { return interp_on(); }
int fps() { return g_fps.load(std::memory_order_relaxed); }  // the chosen rate

// The display: refresh rate of the TV window's screen (hosts: gfx/display.mm, the SDL main loop;
// 0 = unknown) and whether presenting waits for its vsync (Metal; Vulkan FIFO). Frames beyond the
// refresh rate never reach the screen with vsync and would only slow the game down (or, paced, be
// dropped unevenly), so the drawn rate is capped to what the display shows (pacing::cap_fps: 240 fps
// on a 120 Hz display draws 120, on a 60 Hz display 60). WWHD_DISPLAY_HZ=n overrides the detected
// rate (0: no cap; tests and benchmarks with hidden windows).
static const int g_env_hz = getenv("WWHD_DISPLAY_HZ") ? atoi(getenv("WWHD_DISPLAY_HZ")) : -1;
static std::atomic<int> g_display_hz{0};
static std::atomic<bool> g_present_vsync{true};
int display_hz() { return g_env_hz >= 0 ? g_env_hz : g_display_hz.load(std::memory_order_relaxed); }
bool display_hz_overridden() { return g_env_hz >= 0; }
static std::atomic<int> g_display_hz_lo{0}, g_display_hz_hi{0}, g_requested_hz{-1};
static void note_display_hz_seen(int hz) {
    if (hz <= 0) return;
    int lo = g_display_hz_lo.load(std::memory_order_relaxed);
    while ((lo <= 0 || hz < lo) && !g_display_hz_lo.compare_exchange_weak(lo, hz)) {}
    int hi = g_display_hz_hi.load(std::memory_order_relaxed);
    while (hz > hi && !g_display_hz_hi.compare_exchange_weak(hi, hz)) {}
}
void display_hz_seen(int* lo, int* hi) {
    *lo = g_display_hz_lo.load(std::memory_order_relaxed);
    *hi = g_display_hz_hi.load(std::memory_order_relaxed);
}
void reset_display_hz_seen() {
    const int hz = g_display_hz.load(std::memory_order_relaxed);
    g_display_hz_lo = hz > 0 ? hz : 0;
    g_display_hz_hi = hz > 0 ? hz : 0;
}
void set_requested_display_hz(int hz) { g_requested_hz.store(hz, std::memory_order_relaxed); }
int requested_display_hz() { return g_requested_hz.load(std::memory_order_relaxed); }
bool present_vsync() { return g_present_vsync.load(std::memory_order_relaxed); }
int vr_display_hz() { return g_vr_hz.load(std::memory_order_relaxed); }
void set_vr_streamed(bool on) { g_vr_streamed.store(on, std::memory_order_relaxed); }
void set_vr_runtime_paced(bool on) {
    if (g_vr_runtime_paced.exchange(on, std::memory_order_relaxed) != on)
        LOG("[interp] VR paced by the runtime: %s", on ? "on (the passes timed by their work, the headset's waits left out)"
                                                       : "off");
}
bool vr_runtime_paced() { return g_vr_runtime_paced.load(std::memory_order_relaxed); }
void set_vr_runtime_slow(bool on) {
    if (g_vr_runtime_slow.exchange(on, std::memory_order_relaxed) != on)
        LOG("[interp] VR frame rate auto: %s", on ? "not judged while the runtime is in its slow state (its frames are late "
                                                     "whatever the game draws)"
                                                  : "judged again (the runtime's slow state ended; settling first)");
}
void note_vr_missed_refresh(bool fallback) {
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    // (during a hold the planner itself draws fewer frames than the refreshes, which show as late too: not counted, so
    // the hold ends after its second and the full rate is tried again)
    g_vr_miss_total.fetch_add(1, std::memory_order_relaxed);
    if (fallback) g_vr_miss_play.fetch_add(1, std::memory_order_relaxed);
    else g_vr_noplay_miss_at.store(now, std::memory_order_relaxed);
    // (2026-12-04, the owner: "i tried capped 90 it dropped", "remove you 90 fps fall back its horrible") Capped at the
    // full rate stays at it: a late frame is only late (the headset shows the last frame again for that refresh). The
    // owner's 16:13 log: every drop in Capped 90 began when its even half began ("27 frames a refresh late within 3 s ...
    // an even half the rate for 5 s", then 10 and 20 s), after 10 s windows with 0 to 16 late frames, and the half rate
    // drew 52 to 64 frames a second unevenly (its hands layer and their own eye images turned on with it); the hold it
    // replaced (one in-between frame held back for 1 s: 60 fps, uneven) is not used either. Auto decides its rate itself
    if (!g_auto_on && g_vr_mode_next.load(std::memory_order_relaxed) == pacing::kVrFull) return;
    if (now < g_vr_miss_hold_until.load(std::memory_order_relaxed)) return;
    if (now < g_capped_half_until.load(std::memory_order_relaxed)) return;  // (at half already: capped_fallback_on)
    // (2026-12-02, a PS VR2 player's logs: every stay at half began with a shader made, a save state loaded, the menu or
    // an event starting, 5 s doubling to 20 s, so the rate kept changing between 90 and 45 in play that held 90) those
    // misses are not the work's: at Capped (full rate) they start neither the even half nor the hold
    if (!fallback && capped_fallback_on() && g_vr_mode_next.load(std::memory_order_relaxed) == pacing::kVrFull) return;
    if (now - g_vr_miss_window > 1'000'000'000) g_vr_miss_window = now, g_vr_misses = 0;
    ++g_vr_misses;
    // (Capped at the full rate: the even half only when kHalfMisses fell within kHalfWindow: the oldest of the last
    // kHalfMisses no older than the window)
    bool sustained = false;
    if (capped_fallback_on() && g_vr_mode_next.load(std::memory_order_relaxed) == pacing::kVrFull) {
        g_capped_miss_at[g_capped_miss_next] = now;
        g_capped_miss_next = (g_capped_miss_next + 1) % kHalfMisses;
        const int64_t oldest = g_capped_miss_at[g_capped_miss_next];  // (the slot written kHalfMisses misses ago)
        sustained = oldest && now - oldest <= kHalfWindow;
        if (!sustained) {
            if (g_vr_misses >= 3) g_vr_misses = 0;  // (a burst: not the even half, and no hold at Capped either)
            return;
        }
    }
    if (sustained) {
        g_vr_misses = 0;
        for (auto& t : g_capped_miss_at) t = 0;
        const int64_t ended = g_capped_half_ended.load(std::memory_order_relaxed);
        const int64_t last = g_capped_half_stay.load(std::memory_order_relaxed);
        const int64_t stay = ended && now - ended < 30'000'000'000LL && last > 0 ? std::min<int64_t>(2 * last, 60'000'000'000LL)
                                                                                : 5'000'000'000LL;
        g_capped_half_stay.store(stay, std::memory_order_relaxed);
        g_capped_half_until.store(now + stay, std::memory_order_relaxed);
        g_capped_half_times.fetch_add(1, std::memory_order_relaxed);
        static int logged = 0;
        if (logged++ < 30)
            LOG("[interp] VR: %d frames a refresh late within %.0f s at Capped (full rate): an even half the rate for %.0f s, "
                "then the full rate again", kHalfMisses, double(kHalfWindow) / 1e9, double(stay) / 1e9);
        return;
    }
    if (g_vr_misses >= 3) {
        static int logged = 0;
        if (logged++ < 20) LOG("[interp] VR: 3 frames a refresh late within a second: one in-between frame held back for 1 s");
        g_vr_miss_hold_until.store(now + 1'000'000'000, std::memory_order_relaxed);
        g_vr_misses = 0;
    }
}
uint64_t vr_missed_refreshes() { return g_vr_miss_total.load(std::memory_order_relaxed); }
bool vr_capped_half() {
    if (g_vr_mode_next.load(std::memory_order_relaxed) != pacing::kVrFull) return false;
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    return now < g_capped_half_until.load(std::memory_order_relaxed);
}
uint64_t vr_capped_half_times() { return g_capped_half_times.load(std::memory_order_relaxed); }
// (planner) one in-between frame held back while misses repeat (note_vr_missed_refresh)
static int vr_miss_capped(int n) {
    // (Auto Mode decides the rate itself, from the misses: auto_rate_after_step)
    if (n <= 1 || !g_vr_runtime_paced.load(std::memory_order_relaxed) || g_auto_on) return n;
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    return now < g_vr_miss_hold_until.load(std::memory_order_relaxed) ? n - 1 : n;
}
// a streamed headset with vr.streamingOptimal on (docs/VR_STREAMING.md): 72 and 80 fps, a frame every refresh at 72
// and 80 Hz (pacing::is_fps_variable). Off: the rates of a wired headset there (60 fps at 72 Hz)
void set_vr_stream_rates(bool on) {
    if (g_vr_stream_rates.exchange(on) != on)
        LOG("[interp] streaming optimal: %s", on ? "on (a streamed headset at 72 or 80 Hz gets a frame every refresh)"
                                                 : "off");
}
void set_vr_display_hz(int hz) {
    hz = std::max(0, hz);
    if (g_vr_hz.exchange(hz) != hz && hz)
        LOG("[interp] VR headset at %d Hz: frame interpolation draws up to %d fps", hz,
            pacing::cap_fps_vr(240, hz, g_vr_stream_rates.load(std::memory_order_relaxed)));
}
void set_vr_frame_mode(int mode) {
    g_vr_mode_next.store(std::clamp(mode, int(pacing::kVrUnlocked), int(pacing::kVrLastMode)), std::memory_order_relaxed);
}
uint64_t logic_steps();
// (tests) WWHD_INTERP_VR_MODE_AT=step:mode: the mode changed to `mode` from that logic step on, as a choice in the
// menu during play does (with WWHD_INTERP_VR_HZ, without a headset)
static void test_vr_mode_change() {
    static unsigned long long at = 0;
    static int mode = -1;
    static const bool on = [] {
        const char* e = getenv("WWHD_INTERP_VR_MODE_AT");
        return e && sscanf(e, "%llu:%d", &at, &mode) == 2 && mode >= 0;
    }();
    if (on && mode >= 0 && logic_steps() >= at) {
        set_vr_frame_mode(mode);
        mode = -1;
    }
}
// (tests) WWHD_INTERP_TEST_HITCH=step:ms: that logic pass takes `ms` longer, once (a hitch: a load, a stall)
static void test_hitch() {
    static unsigned long long at = 0;
    static int ms = 0;
    static const bool on = [] {
        const char* e = getenv("WWHD_INTERP_TEST_HITCH");
        return e && sscanf(e, "%llu:%d", &at, &ms) == 2 && ms > 0;
    }();
    if (on && ms > 0 && logic_steps() >= at) {
        LOG("[interp] test hitch: %d ms at step %llu", ms, (unsigned long long)logic_steps());
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        ms = 0;
    }
}
// (game thread, before a logic pass) a new mode starts with a step: a step's passes keep the schedule they began with
static void apply_vr_frame_mode() {
    test_vr_mode_change();
    test_hitch();
    int mode = g_vr_mode_next.load(std::memory_order_relaxed);
    // auto: unlocked or half, as auto_rate_step decided at the last step's end
    const bool wasAuto = g_auto_on;
    g_auto_on = mode == pacing::kVrAuto;
    if (g_auto_on && !wasAuto) {
        g_auto = {};
        pacing::auto_rate_settle(g_auto);  // (just picked: the first 3 s not judged)
    }
    // (docs/VR_STREAMING.md) the streamed waits too only with Streaming optimal: off, Auto is wired optimal throughout
    // (asked for, 2026-11-05: "when auto mode is selected and streaming optimal isn't you should get the wired optimal")
    g_auto.streamed = g_vr_stream_rates.load(std::memory_order_relaxed);
    // Auto's profile: streamed optimal on a streamed headset with Streaming optimal, else wired optimal
    {
        const bool streamOptimal = g_vr_stream_rates.load(std::memory_order_relaxed);
        if (g_auto_on && streamOptimal != g_auto.streamOptimal)
            LOG("[interp] VR frame rate auto: %s", streamOptimal
                    ? "streamed optimal (a frame every refresh, judged over 6 s, half the rate below 85 % of its frames)"
                    : "wired optimal (judged over 1.5 s, half the rate below 90 % of its frames)");
        g_auto.streamOptimal = streamOptimal;
    }
    if (g_auto_on) mode = g_auto.half ? pacing::kVrHalf : pacing::kVrFull;
    // (capped_fallback_on) Capped at the full rate, at an even half while its misses repeat
    {
        static bool wasHalf = false;
        const bool half = !g_auto_on && mode == pacing::kVrFull && vr_capped_half();
        if (half != wasHalf) {
            wasHalf = half;
            if (!half) {
                g_capped_half_ended.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch()).count(),
                                          std::memory_order_relaxed);
                g_capped_half_until.store(0, std::memory_order_relaxed);  // (Auto or another mode picked meanwhile too)
            }
        }
        if (half) mode = pacing::kVrHalf;
    }
    if (g_vr_mode.exchange(mode) != mode || g_auto_on != wasAuto) {
        char why[160] = "";
        if (g_auto_on && mode == pacing::kVrHalf && g_auto.lastShare >= 0)
            snprintf(why, sizeof why, " (auto: unlocked drew %.0f%% of its in-between frames; the full rate tried again in %lld s)", 100.0 * g_auto.lastShare, (long long)((g_auto.tryAt - g_auto.steps) / 30));
        char capped[160] = "";
        const int hz = g_vr_hz.load(std::memory_order_relaxed);
        if (const int cap = pacing::vr_mode_cap(mode, hz)) {
            const bool streamed = g_vr_stream_rates.load(std::memory_order_relaxed);
            const int drawn = pacing::cap_fps_vr_mode(fps(), hz, mode, streamed);
            char how[96] = "";
            // (pacing::vr_even_fps) at half the rate, a lower one the headset shows evenly; else said when it is uneven
            // (Capped 30 FPS at a rate that is not a multiple of 30: the half cap, pacing::vr_mode_resolved)
            const int resolved = pacing::vr_mode_resolved(mode, hz);
            const bool evenPick = resolved == pacing::kVrHalf && drawn != pacing::vr_drawable_fps(cap, streamed);
            if (drawn != cap)
                snprintf(how, sizeof how, ", drawn at %d fps (%s)", drawn,
                         drawn == 30 ? "frame interpolation off"
                         : evenPick  ? "shown evenly: a whole number of refreshes each"
                         : pacing::even_on_display(drawn, hz) ? "no schedule for its own rate"
                                                               : "no schedule for its own rate; shown unevenly");
            snprintf(capped, sizeof capped, "capped at %d fps (%s the headset's %d Hz)%s", cap,
                     mode == pacing::kVrFull ? "all of" : resolved == pacing::kVrHalf ? "half" : "for", hz, how);
            if (resolved != mode)
                LOG("[interp] Capped 30 FPS needs the headset at a multiple of 30 Hz (90, 120); at %d Hz it is capped at "
                    "half instead (%d fps), every frame a whole number of refreshes", hz, cap);
            // (a streamed headset shown unevenly: the stream's encoder gets frames on some refreshes only, seen as lag over
            // Wi-Fi; docs/VR_STREAMING.md)
            if (g_vr_streamed.load(std::memory_order_relaxed) && !pacing::even_on_display(drawn, hz))
                LOG("[interp] a streamed headset at %d Hz with %d fps drawn: the stream gets frames unevenly (lag over "
                    "Wi-Fi). Smooth: Streaming optimal on (72 / 80 Hz), the headset at 90 or 120 Hz, or the frame rate at "
                    "half (Capped %d)", hz, drawn, hz / 2);
        }
        LOG("[interp] VR frame rate%s: %s%s", g_auto_on ? " auto" : "",
            capped[0]                   ? capped
            : mode == pacing::kVrHalf   ? "half the headset's rate (its rate not known yet)"
                                        : g_auto_on && g_auto.trial ? "the full rate again, on trial"
                                                                    : "unlocked (up to the headset's rate)",
            why);
    }
}
int vr_frame_mode() { return g_vr_mode.load(std::memory_order_relaxed); }
// (tests) WWHD_INTERP_FORCE_45=1: the 45 fps schedule without a headset (desktop runs of the VR mode's passes)
static const bool g_force45 = [] { const char* e = getenv("WWHD_INTERP_FORCE_45"); return e && atoi(e) != 0; }();
static bool display_any_rate();
int output_fps() {
    if (g_force45) return 45;
    if (const int vr = g_vr_hz.load(std::memory_order_relaxed))
        return pacing::cap_fps_vr_mode(fps(), vr, g_vr_mode.load(std::memory_order_relaxed),
                                       g_vr_stream_rates.load(std::memory_order_relaxed));
    // (no headset: upstream's rule, 90 fps only where the display shows it evenly)
    const int f = fps();
    return pacing::cap_fps(f, display_hz(), present_vsync(), pacing::is_fps90(f) && display_hz() > 0 && display_any_rate());
}
static void note_display_40();
static bool display_any_rate();
static bool fps90();
void set_display_hz(int hz) {
    if (hz < 0) hz = 0;
    note_display_hz_seen(hz);
    const int old = g_display_hz.exchange(hz);
    if (old == hz) return;
    if (g_env_hz >= 0) LOG("[interp] display refresh rate %d Hz (WWHD_DISPLAY_HZ=%d is used)", hz, g_env_hz);
    else LOG("[interp] display refresh rate %d Hz: frame interpolation draws up to %d fps", hz, pacing::cap_fps(240, hz, present_vsync()));
    note_display_40();
}
// 90 fps (pacing::is_fps90) needs a display that shows 3 frames a step evenly: one whose refresh is a whole multiple
// of 90 Hz (90, 180, 270), or one that refreshes when a frame comes (VRR: Android's adaptive refresh rate,
// display_rate.cpp; FreeSync / G-Sync / Adaptive-Sync, which Vulkan and macOS do not report: the player says so in the
// settings, set_vrr_chosen; a Mac's ProMotion screen shows frames on its 120 Hz grid, gfx/display.mm). Elsewhere (a fixed 60, 120 or 144 Hz screen) 90 fps would be shown for 1 and 2
// refreshes in turn, so 60 fps are drawn (pacing::cap_fps) and the settings say so. WWHD_DISPLAY_VRR=0/1 overrides
// what is detected and chosen; WWHD_INTERP_UNEVEN_90=1 ([dev]) draws 90 on any display of 90 Hz or more (uneven).
static const int g_env_vrr = [] { const char* e = getenv("WWHD_DISPLAY_VRR"); return e && *e ? (atoi(e) != 0) : -1; }();
static std::atomic<bool> g_host_vrr{false}, g_vrr_chosen{false};
// (read at its first use, after settings.ini's [dev] section is in the environment)
static bool uneven_90() {
    static const bool on = [] {
        const char* e = getenv("WWHD_INTERP_UNEVEN_90");
        const bool v = e && atoi(e) != 0;
        if (v) LOG("[interp] WWHD_INTERP_UNEVEN_90: 90 fps allowed on a fixed-refresh display too (uneven frame times)");
        return v;
    }();
    return on;
}
bool display_vrr() {
    if (g_env_vrr >= 0) return g_env_vrr != 0;
    return g_host_vrr.load(std::memory_order_relaxed) || g_vrr_chosen.load(std::memory_order_relaxed);
}
bool display_vrr_detected() { return g_host_vrr.load(std::memory_order_relaxed); }
bool display_vrr_overridden() { return g_env_vrr >= 0; }
void set_display_vrr(bool on) {
    if (g_host_vrr.exchange(on) != on) {
        LOG("[interp] display VRR %s%s", on ? "on (the screen refreshes when a frame comes: 90 fps is shown evenly)" : "off",
            g_env_vrr >= 0 ? " (WWHD_DISPLAY_VRR is used)" : "");
        note_display_40();
    }
}
bool vrr_chosen() { return g_vrr_chosen.load(std::memory_order_relaxed); }
void set_vrr_chosen(bool on) {
    if (g_vrr_chosen.exchange(on) != on) {
        LOG("[interp] display VRR (FreeSync / G-Sync / Adaptive-Sync) %s by the player", on ? "on" : "off");
        note_display_40();
    }
}
static bool display_any_rate() { return display_vrr() || uneven_90(); }
// 90 fps frame interpolation runs (3 frames a step on the 120 fps virtual vsync, spaced evenly where presented)
static bool fps90() { return interp_on() && pacing::is_fps90(output_fps()); }
void set_present_vsync(bool on) {
    if (g_present_vsync.exchange(on) != on) {
        LOG("[interp] presentation %s the display's vsync", on ? "waits for" : "does not wait for");
        note_display_40();
    }
}
// 40 fps frame interpolation runs (3 steps over 4 frames: pacing::is_fps40)
bool fps40() { return interp_on() && pacing::is_fps40(output_fps()); }
// 45 fps frame interpolation runs (VR: 2 steps over 3 frames, pacing::is_fps45)
bool fps45() { return interp_on() && pacing::is_fps45(output_fps()); }
// a rate whose frames are not a whole number per step (40 and 45 fps): the step slots say which steps get two
// 36 fps frame interpolation runs (VR at half of 72 Hz: 5 steps over 6 frames, pacing::is_fps36)
bool fps36() { return interp_on() && pacing::is_fps36(output_fps()); }
bool fractional() { return fps40() || fps45() || fps36(); }
// 72 and 80 fps (a streamed headset at 72 or 80 Hz, pacing::is_fps_variable): steps of 2 and 3 frames, each ending
// on its record pass, every frame one refresh apart
bool fps_variable() { return interp_on() && pacing::is_fps_variable(output_fps()); }
// in-between frames per logic step of the current mode (40 fps: at most
// one, in one step of three)
int in_between() {
    return interp_on() ? (fractional() ? 1 : fps_variable() ? 2 : output_fps() / 30 - 1) : 0;
}
// frames drawn per logic step: 1 (30 fps), 2 (60 fps), 4 (120 fps), 8 (240 fps); at 40 fps
// the most a step has (2; 4 frames per 3 steps: frame_ns, vsync_granule_ticks)
int frames_per_step() { return in_between() + 1; }
// the drawn frame interval: two 59.94 Hz vsyncs over the frames of a step (16.68 ms at 60 fps), 1.5
// vsyncs at 40 fps (25.03 ms)
int64_t frame_ns() {
    const int64_t vsync = gx2::vsync_period_ns();  // (59.94 Hz, or the headset's: gx2::lock_vsync_to_display)
    if (fps45()) return pacing::frame_45(2 * vsync);  // (1 1/3 vsyncs: 22.24 ms; on a 90 Hz headset 22.22)
    if (fps36()) return pacing::frame_36(2 * vsync);  // (1 2/3 vsyncs; on a 72 Hz headset 2 refreshes, 27.78 ms)
    if (fps_variable()) return pacing::frame_variable(output_fps(), 2 * vsync);  // (a refresh at 72 or 80 Hz)
    return fps40() ? pacing::frame_40(2 * vsync) : vsync * 2 / std::max(1, frames_per_step());
}
// the virtual vsync's ticks (quarter 59.94 Hz vsyncs) per drawn frame: 4 (30/60 fps), 6 (40),
// 2 (120), 1 (240)
// (ticks are twelfths of a 59.94 Hz vsync, gx2_core.cpp: a logic step is 24, so 1, 2, 3, 4 and 8 frames a step
// (30, 60, 90, 120, 240 fps) are whole granules: 24, 12, 8, 6, 3; 40 fps 18)
uint32_t vsync_granule_ticks() {
    return fps45() ? 16 : fps40() ? 18 : fps36() ? 20 : fps_variable() ? pacing::granule_variable(output_fps())
         : interp_on() ? uint32_t(24 / std::max(2, frames_per_step())) : 12;
}
static const char* fps_name(int f) {
    return f == 240 ? "240 fps" : f == 120 ? "120 fps" : f == 90 ? "90 fps" : f == 80 ? "80 fps" : f == 72 ? "72 fps"
         : f == 45 ? "45 fps" : f == 40 ? "40 fps" : "60 fps";
}
// 40 fps looks even only on a 40, 80 or 120 Hz display (pacing::even_on_display); elsewhere the
// frames are shown for 1 and 2 refreshes in turn. They are still drawn (the game logic is the same);
// the log and the settings say so. Logged once per display rate while 40 fps is chosen.
static void note_display_40() {
    // 90 fps: whether this display shows it (else 60 fps are drawn: pacing::cap_fps); logged once per display state
    // while 90 fps is chosen
    static int logged90 = -1;
    if (interp_on() && pacing::is_fps90(fps()) && display_hz() > 0 && present_vsync()) {
        const int hz = display_hz(), out = output_fps(), key = hz * 4 + (display_vrr() ? 2 : 0) + (out == 90);
        if (logged90 != key) {
            logged90 = key;
            if (out == 90)
                LOG("[interp] 90 fps: 3 frames a step, 11.1 ms apart, on a %d Hz display%s", hz,
                    display_vrr() ? " with VRR (shown evenly)"
                    : pacing::even_on_display(90, hz) ? " (a multiple of 90 Hz: shown evenly)"
                                                      : " (WWHD_INTERP_UNEVEN_90: uneven frame times)");
            else
                LOG("[interp] 90 fps needs a 90 / 180 Hz display or one with VRR (Adaptive-Sync, FreeSync, "
                    "G-Sync) at 90 Hz or more; this one runs at %d Hz%s: 60 fps are drawn (even)", hz,
                    display_vrr() ? " (VRR, but below 90 Hz)" : " without VRR, where 90 fps would be shown unevenly");
        }
    }
    static int logged = -1;
    const int hz = display_hz();
    if (!interp_on() || !pacing::is_fps40(fps()) || hz <= 0 || pacing::even_on_display(40, hz)) return;
    if (logged == hz) return;
    logged = hz;
    LOG("[interp] 40 fps needs a 40, 80 or 120 Hz display; this one runs at %d Hz, so the frames are shown unevenly "
        "(for 1 and 2 refreshes in turn). 30 or 60 fps are even here.", hz);
}
void set_enabled(bool v) {
    g_on = v;
    LOG("[interp] frame interpolation %s", v ? (fps() == 240 ? "on (240 fps)" : fps() == 120 ? "on (120 fps)" : fps() == 90 ? "on (90 fps)" : fps() == 40 ? "on (40 fps)" : "on (60 fps)") : "off");
    note_display_40();
}
void set_fps(int f) {
    f = valid_fps(f);
    if (g_fps.exchange(f) != f && interp_on()) LOG("[interp] frame interpolation at %s", fps_name(f));
    note_display_40();
}
// the 60 fps mode: 0 off, 1 frame interpolation (at fps()). 2 was True 60 (game logic at 60 steps
// per second, retired): a saved 2 or a test's mode 2 becomes 60 fps frame interpolation.
int mode() { return g_on.load(std::memory_order_relaxed) ? 1 : 0; }
void set_mode(int m) {
    if (m == 2) {
        static bool logged = false;
        if (!logged) LOG("[interp] True 60 was retired: 60 fps frame interpolation instead");
        logged = true;
        set_fps(60);
        m = 1;
    }
    if (m) framegen::set_chosen(false);  // (one 60 fps mode at a time: 60 fps (generated) goes)
    g_on = false;
    if (m == 1) set_enabled(true);
}
// menus and the 6 key: frame interpolation at f on, or off if it is on at f already
void toggle_fps(int f) {
#if WWHD_DECOMP
    if (t60::requested_n() > 1) {
        t60::request_n(1);
        set_fps(f);
        set_mode(1);
        return;
    }
#endif
    if (mode() == 1 && fps() == valid_fps(f)) {
        set_mode(0);
        return;
    }
    set_fps(f);
    set_mode(1);
}
#if WWHD_DECOMP
void set_true_logic(int n) {
    t60::request_n(n);
    if (n <= 1) return;
    framegen::set_chosen(false);
    set_fps(30 * n);
    set_mode(1);
}
#endif
// the frame rate shown in titles and the overlay: "30 fps", "60 fps", "90 fps", "120 fps", "240 fps"
// (with the rate capped to the display: "240 fps (120 shown)")
const char* mode_name() {
    if (mode() != 1) return "30 fps";
    const int f = fps(), out = output_fps();
    if (out == 45 && f != 45) return f == 240 ? "240 fps (45 shown)" : f == 120 ? "120 fps (45 shown)" : "60 fps (45 shown)";
    if (out < f) return f == 240 ? (out == 120 ? "240 fps (120 shown)" : out == 90 ? "240 fps (90 shown)" : "240 fps (60 shown)")
                 : f == 90 ? "90 fps (60 shown)" : out == 90 ? "120 fps (90 shown)" : "120 fps (60 shown)";
    return fps_name(f);
}

// GX2SetSwapInterval: N+1 paints per logic step. At 60 fps the interval is halved; at 120/240 fps
// the virtual vsync itself ticks 2/4 times as fast (vsync_granule_ticks(), gx2_core.cpp) and the interval is
// halved in those ticks, so every mode keeps the formula (and 30/60 fps their exact timing).
uint32_t effective_swap_interval(uint32_t game) { return enabled() ? std::max<uint32_t>(1, game / 2) : game; }
// a logic step on the virtual vsync, in ticks: the frames of a step at their swap interval (8 for the
// game's swap interval of 2; at 40 fps 8 as well, not frames x granule)
uint64_t step_ticks(uint32_t game) {
    return fractional() || fps_variable() ? 24ull * effective_swap_interval(game)
                                          : uint64_t(frames_per_step()) * effective_swap_interval(game) * vsync_granule_ticks();
}

namespace {
constexpr uint32_t kEye = 0xDC, kCenter = 0xE8, kUp = 0xF4, kFovy = 0xD4, kBank = 0x100;
// the camera process's dCamera_c (+0x248): letterbox height mTrimHeight +0x5FC (eased by CalcTrimSize
// 024FF8A0 in the camera's execute, used as the scissor by camera_draw), mTrimSize +0x600, the
// cinema-scope height of its setup (mCamSetup +0x73C, +0x6C)
constexpr uint32_t kCamBody = 0x248, kTrimHeight = 0x5FC, kTrimSize = 0x600, kCinemaTrim = 0x73C + 0x6C;

using camera::CamState;

CamState read_cam(uint32_t cam) {
    CamState s;
    for (int i = 0; i < 3; i++) {
        s.eye[i] = (float)ldf32(cam + kEye + 4 * i);
        s.center[i] = (float)ldf32(cam + kCenter + 4 * i);
        s.up[i] = (float)ldf32(cam + kUp + 4 * i);
    }
    s.fovy = (float)ldf32(cam + kFovy);
    s.bank = (int16_t)ld16(cam + kBank);
    return s;
}

void write_cam(uint32_t cam, const CamState& s) {
    for (int i = 0; i < 3; i++) {
        stf32(cam + kEye + 4 * i, s.eye[i]);
        stf32(cam + kCenter + 4 * i, s.center[i]);
        stf32(cam + kUp + 4 * i, s.up[i]);
    }
    stf32(cam + kFovy, s.fovy);
    st16(cam + kBank, (uint16_t)s.bank);
}

// The blend fraction t of a pass: 1/(N+1) on the logic pass, (k+1)/(N+1) on blended hold pass k;
// 1 = exact. The blends (interp_pacing.h) keep the original halfway arithmetic at t = 1/2, so 60 fps
// draws bit-identical frames to the halfway-only code (0.5f * (a + b), nlerp, integer halving).
using pacing::lerp_f;
using pacing::lerp_s16;

// Blended camera between the last exact step (a) and the new one (b).
// - Snaps (re-centring behind Link, doors, mode changes, cutscene cuts) are not blended: a step is a
//   snap when it is far larger than the camera's recent motion, or larger than an absolute limit.
//   Decided once per step, on the logic pass (cam_snap updates the camera's recent motion, kept per
//   camera process: Prev::last_step); the step's blended hold passes reuse the decision.
// - Orbits around the look-at point blend the eye's direction and distance separately, so the
//   blended eye stays on the arc instead of cutting the corner towards the target.
bool step_is_cut(const CamState& a, const CamState& b, float& last_step) {
    static const float kCut = getenv("WWHD_INTERP_CUT") ? (float)atof(getenv("WWHD_INTERP_CUT")) : 800.0f;
    return camera::cam_snap(a, b, last_step, kCut);
}
// the 10 % distance rule (interp_camera.h): debug WWHD_INTERP_CAM_DIST_RULE=0 off, 2 on every step
int dist_rule_mode() {
    static const int m = getenv("WWHD_INTERP_CAM_DIST_RULE") ? atoi(getenv("WWHD_INTERP_CAM_DIST_RULE")) : camera::kDistCollision;
    return m;
}
// along walls (#585): blended at the nearer distance; debug WWHD_INTERP_CAM_WALL=0 cuts them again
bool wall_blend() {
    static const bool on = !getenv("WWHD_INTERP_CAM_WALL") || atoi(getenv("WWHD_INTERP_CAM_WALL")) != 0;
    return on;
}
// what the camera's logic did this step (bumpCheck hook), per camera process
struct CamStep {
    uint32_t cam = 0;
    uint64_t step = ~0ull;
    camera::StepInfo info;
};
CamStep g_cam_step[4];
camera::StepInfo step_info(uint32_t cam, uint64_t step) {
    for (const auto& s : g_cam_step)
        if (s.cam == cam && s.step == step) return s.info;
    return {};
}

std::atomic<uint64_t> g_executed_steps{0};
uint64_t g_logic_steps = 0; // full logic steps (all passes without a 60 fps mode)
uint64_t g_passes = 0;      // every pass of the per-frame function
bool g_hold = false;        // hold pass: draw only, no logic
bool g_cam_blended = false; // camera_draw is drawing the blended camera
uint32_t g_drawing_cam = 0; // the camera process camera_draw is drawing (zoom_ease)
// exact culling on blended logic passes (exact_cull, below camera_draw)
bool g_cam_prerun = false;          // camera_draw runs with the exact camera for the culling view
uint64_t g_view_pass = ~0ull;       // the pass whose camera_draw set j3dSys's view (view_drawn_this_pass)
uint64_t g_prerun_pass = ~0ull;     // the pass whose camera_draw had that run
uint32_t g_exact_view[12];          // j3dSys's view matrix (104B45F8) of the exact camera, as drawn at 30 fps
bool g_logic_pass = false;  // logic pass with interpolation on: camera drawn blended
bool g_blend_draw = false;  // inside the loop body of a blended pass (logic pass or blended hold pass)
bool g_hold_next = false;   // the next pass is a hold pass
bool g_hold_frame = false;  // inside the per-frame function on a hold pass
bool g_in_frame = false;  // inside the per-frame function (pass_t() is the current pass's)
// The step's pass structure: in-between frames planned for this step (N; fewer when paced
// interpolation sees that they do not fit, 1 on an exact step) and the current pass (0 logic pass,
// k = hold pass k). Hold pass N is the record pass (exact, recorded for the next step).
int g_step_n = 1;
int g_phase = 0;
uint64_t g_record_passes = 0;  // counts record passes (record generation of the step-stamped histories)
// paced interpolation: a logic pass that does not follow a record pass draws its step exactly.
// The previous states the blended frames blend from (camera, model joints, effects) are recorded on
// the record pass; without one they are steps old (camera trailing behind Link, models jumping,
// a head blended from another step than its body).
bool g_exact_step = false;
// this pass is a blended hold pass (no logic, drawn at pass_t())
bool blended_hold() { return g_hold && g_phase < g_step_n; }
// last camera state that was drawn normally, per camera process; the snap decision of the step
// (slots: camera::history_slot, interp_camera.h)
struct Prev {
    uint32_t cam = 0; CamState s{}; bool valid = false; bool snap = true; uint64_t snap_step = ~0ull;
    uint64_t used = 0;         // when the slot was last asked for (history_slot; 0 = unused)
    float last_step = 0;       // the camera's movement over its previous step (cam_snap)
    int dist_mode = camera::kDistSnap;  // what the step's 10 % distance rule does (decided with the snap)
    float trim = 0;            // letterbox height (dCamera_c mTrimHeight) at the exact step
    CamState drawn{};          // the camera as camera_draw drew it on pass drawn_pass (blended or exact)
    uint64_t drawn_pass = ~0ull;
    camera::Shake shake;       // the shake offset the exact step was drawn with (interp_camera.h)
    fade::FloatsGate<1> zoom;  // the HD projection zoom camera_draw eases (zoom_ease)
};
constexpr int kCamSlots = 4;
Prev g_prev[kCamSlots];
uint64_t g_prev_clock = 0;

// The shake offset the camera's store (024F8430) added to the drawn camera (interp_camera.h Shake):
// dCamera_c (camera +0x248) mCenter +0x10, mEye +0x1C, mCenterShake +0x56C, mEyeShake +0x578,
// mFovYShake +0x584, mBankShake +0x588. The store adds it unless a demo camera or event flag 1 draws
// the camera: it was added when the drawn eye and centre are the body's plus the offset.
// debug: WWHD_INTERP_CAM_SHAKE=0 blends the shaken cameras as before
camera::Shake read_shake(uint32_t cam) {
    static const bool off = getenv("WWHD_INTERP_CAM_SHAKE") && !atoi(getenv("WWHD_INTERP_CAM_SHAKE"));
    camera::Shake k;
    if (off) return k;
    const uint32_t body = cam + kCamBody;
    bool any = false;
    for (int i = 0; i < 3; i++) {
        k.eye[i] = (float)ldf32(body + 0x578 + 4 * i);
        k.center[i] = (float)ldf32(body + 0x56C + 4 * i);
        any |= k.eye[i] != 0.0f || k.center[i] != 0.0f;
    }
    k.fovy = (float)ldf32(body + 0x584);
    k.bank = (int16_t)ld16(body + 0x588);
    if (!any && k.fovy == 0.0f && k.bank == 0) return k;
    bool added = true;
    for (int i = 0; i < 3; i++) {
        const float e = (float)ldf32(body + 0x1C + 4 * i) + k.eye[i], c = (float)ldf32(body + 0x10 + 4 * i) + k.center[i];
        added &= e == (float)ldf32(cam + kEye + 4 * i) && c == (float)ldf32(cam + kCenter + 4 * i);
    }
    k.on = added;
    return k;
}

// debug: WWHD_INTERP_CAM_SLOT_TRACE=n logs n cameras taking a history slot (and the camera that had it)
Prev* prev_for(uint32_t cam) {
    static int trace = getenv("WWHD_INTERP_CAM_SLOT_TRACE") ? atoi(getenv("WWHD_INTERP_CAM_SLOT_TRACE")) : 0;
    bool known = trace <= 0;
    uint32_t had = 0;
    if (!known) {
        uint64_t oldest = ~0ull;
        for (const auto& q : g_prev) {
            known |= q.cam == cam;
            if (q.used < oldest) oldest = q.used, had = q.cam;
        }
    }
    Prev& p = camera::history_slot(g_prev, cam, g_prev_clock);
    if (!known) {
        trace--;
        LOG("[interp] camera %08X takes a history slot (it had camera %08X)", cam, had);
    }
    return &p;
}
}  // namespace

// 40 fps: the logic pass's fraction (pacing::Fractions40), set by plan_step_40 (g_step40: this
// step was planned at 40 fps)
bool g_step40 = false;
float g_t40 = 1.0f;
pacing::Fractions40 g_frac40;
// blend fraction of this pass: 1/(N+1) on a logic pass, (k+1)/(N+1) on blended hold pass k, 1 on
// the record pass, an exact step and without interpolation (40 fps logic passes: Fractions40)
static float planned_pass_t() {
    if (fps45()) return pacing::pass_fraction_45(g_hold ? g_phase : 0, g_step_n, g_exact_step);
    if (g_step40 && !g_hold) return g_t40;
    return pacing::pass_fraction(g_hold ? g_phase : 0, g_step_n, g_exact_step);
}
static float display_blend(float planned);  // (below: the display-time blend, VR)
float pass_t() {
    if (!enabled()) return 1.0f;
    return display_blend(planned_pass_t());
}
#if WWHD_DECOMP
// true 60 (t60_draw.h): the time the interpolated world is drawn at on this pass, in 30 Hz frames on the step clock
double t60_world_time() { return (double)g_logic_steps - 1.0 + pass_t(); }
// true 60 (the flyer's magic gauge): the world time the aligned camera was drawn at on this pass (the actor draws; code after them, the HD
// UI's layout picture, can see another pass fraction), else t60_world_time()
double g_t60_cam_w = 0.0;
uint64_t g_t60_cam_w_pass = ~0ull;
double t60_camera_world_time() { return g_t60_cam_w_pass == g_passes ? g_t60_cam_w : t60_world_time(); }
#endif
// At 40 fps the logic pass of a step without an in-between frame also records its step (g_record_logic):
// - after a record pass it is a blended record pass: drawn blended (pass_t()), and what it draws is
//   recorded as it is at the step (exact) for the next step's frames (record_blended());
// - an exact step (no record pass before it) is drawn exactly and recorded like a record pass.
bool g_record_logic = false;
// the step's exact state is drawn and recorded (the "before" of the next step's blended frames): the
// record pass, or an exact record logic pass at 40 fps
bool record_pass() { return (g_hold && g_phase >= g_step_n) || (g_record_logic && g_exact_step); }
bool view_drawn_this_pass() { return g_view_pass == g_passes; }  // j3dSys's view is this pass's camera's
// a blended record pass (40 fps): drawn blended, its step recorded for the next step's frames. Its
// records are stamped hold_pass_count() + 1 (record_stamp): the count goes up when the next pass
// starts (g_record_pending), so that this pass's blends still see the records from before it.
bool record_blended() { return g_record_logic && !g_exact_step; }
bool g_record_pending = false;
uint64_t record_stamp() { return g_record_passes + (record_blended() ? 1 : 0); }
// Gates that step a value once per logic step and leave the pass's blend of it in guest memory
// (fade::fader_call, bytes_call: their next call takes it back) rely on the step's last pass, the
// record pass, showing it exactly before the next step's logic runs. After a blended record pass the
// next pass is a logic pass: the step's exact values go back into guest memory when it starts
// (after the blended pass has been painted), so the game's logic never sees a blended one.
// exact_after_pass(ea, value, size): put back `size` (1 or 4) bytes at ea; only on blended record passes.
struct ExactWrite { uint32_t ea, value; int size; };
std::vector<ExactWrite> g_exact_writes;
void exact_after_pass(uint32_t ea, uint32_t value, int size) {
    if (record_blended()) g_exact_writes.push_back({ea, value, size});
}
static void put_back_exact() {
    for (auto it = g_exact_writes.rbegin(); it != g_exact_writes.rend(); ++it) {
        if (it->size == 1) st8(it->ea, (uint8_t)it->value);
        else st32(it->ea, it->value);
    }
    g_exact_writes.clear();
}

// A sight point follows the camera's draw fraction, including camera cuts. A
// blend can also snap internally (a >45 degree turn or abrupt collision zoom).
float reticle_t() {
    if (!g_blend_draw) return 1.0f;
    const uint32_t view = ld32(GD(0x1046F0B0) + GI(0x5FA4)); // mDoLib_project's active view
    for (const auto& p : g_prev) {
        if (!p.cam || p.cam != view || p.drawn_pass != g_passes) continue;
        if (p.snap_step == g_logic_steps && p.snap) return 1.0f;
        CamState cur = read_cam(p.cam);
        bool moved = false, exact = true;
        for (int i = 0; i < 3; ++i) {
            moved |= p.s.eye[i] != cur.eye[i] || p.s.center[i] != cur.center[i];
            exact &= p.drawn.eye[i] == cur.eye[i] && p.drawn.center[i] == cur.center[i];
        }
        if (moved && exact) return 1.0f;
    }
    return pass_t();
}

}  // namespace interp

// debug: WWHD_INTERP_CAM_TRACE=n logs n camera draws: logic step, pass fraction, eye and center as drawn
static void cam_trace(uint32_t cam, const char* what) {
    static int left = getenv("WWHD_INTERP_CAM_TRACE") ? atoi(getenv("WWHD_INTERP_CAM_TRACE")) : 0;
    if (left <= 0 || !interp::enabled()) return;
    left--;
    interp::CamState s = interp::read_cam(cam);
    LOG("[interp] camera %08X step %llu t %.3f %-7s eye %.3f %.3f %.3f center %.3f %.3f %.3f", cam, (unsigned long long)interp::g_logic_steps,
        interp::pass_t(), what, s.eye[0], s.eye[1], s.eye[2], s.center[0], s.center[1], s.center[2]);
}

// debug: WWHD_T60_PASSLOG=path: one line per pass (the talk hitch measurements, 2026-11-23): pass, 30 Hz step, hold,
// phase, passes per step, t60 N / tick30 / step k, pass_t, the world time, the camera's draw path (t: true 60 aligned,
// b: blended, e: exact, -: no camera drawn) with its drawn eye and centre, Link's drawn root (the model with the most
// joints his process drew on the pass; - none), the event mode / message status, and the host time in ms
namespace interp { uint32_t fx_jointlog_particles(std::vector<uint8_t>& buf); }  // interp_fx.cpp (WWHD_T60_JOINTLOG)
namespace passlog {
FILE* const g_f = getenv("WWHD_T60_PASSLOG") ? fopen(getenv("WWHD_T60_PASSLOG"), "w") : nullptr;
char g_cam_path = '-';
interp::CamState g_cam{};
uint32_t g_link_n = 0;
float g_link[3] = {0, 0, 0};
// debug: WWHD_T60_PASSLOG_JOINTS=1 adds the drawn 3x4 matrices of the same model's joints
// 15 (head) to 29 (26 / 27 / 28: HATA / HATB / HATC) to each line (J then 15 x 12 floats)
const bool g_joints = getenv("WWHD_T60_PASSLOG_JOINTS") != nullptr;
constexpr int kJ0 = 15, kJn = 15;
float g_jm[kJn][12] = {};
// debug: WWHD_T60_JOINTLOG=path: a binary per-pass dump (little endian) of every
// J3DModel's joint matrices as drawn (at viewCalc) with its drawing process, and (interp_fx.cpp fx_jointlog_particles)
// every JPA emitter's translation and its particles' drawn positions. WWHD_T60_JOINTLOG_START=n: from logic step n on.
// Per pass: 'P' header (pass, step, n, kind, k, t, w, camera eye / centre, record count), then the pass's records:
// 'M' model, jnt block, joints, process, profile name, process id, model data, lr, joints x 12 f32; 'E' emitter, group,
// translation, callback, its executeAfter, particle count, then per particle its address and drawn position. Reader:
// a stair-sweep script. Debug only: nothing changes without the variable.
FILE* const g_jl = [] {
    const char* e = getenv("WWHD_T60_JOINTLOG");
    FILE* o = e ? fopen(e, "wb") : nullptr;
    if (o) setvbuf(o, nullptr, _IOFBF, 1 << 22);
    return o;
}();
const uint64_t g_jl_start = getenv("WWHD_T60_JOINTLOG_START") ? strtoull(getenv("WWHD_T60_JOINTLOG_START"), nullptr, 10) : 0;
std::vector<uint8_t> g_jbuf;
uint32_t g_jrec = 0;
template <class T> void jput(const T& v) {
    const uint8_t* p = (const uint8_t*)&v;
    g_jbuf.insert(g_jbuf.end(), p, p + sizeof v);
}
void jl_model(Cpu* c) {
    if (!g_jl || interp::g_logic_steps < g_jl_start) return;
    const uint32_t model = c->r[3];
    const uint32_t jnt = ld32(model + 0x2C);
    const uint32_t mtx = jnt ? ld32(jnt + 0x10) : 0;
    const uint32_t n = jnt ? ld16(jnt + 0x2C) : 0;
    if (!mtx || n == 0 || n > 1024) return;
#if WWHD_DECOMP
    const uint32_t proc = t60::draw::drawing();
#else
    const uint32_t proc = 0;
#endif
    jput<uint8_t>('M');
    jput(model), jput(jnt), jput(n), jput(proc);
    jput<int16_t>(proc ? (int16_t)ld16(proc + 0xE) : (int16_t)-1);
    jput(proc ? ld32(proc + 0x4) : 0u), jput(ld32(model + 0xAC)), jput((uint32_t)c->lr);
    const uint32_t* w = (const uint32_t*)ppc_ptr(mtx);
    for (uint32_t i = 0; i < 12 * n; i++) jput(u32_as_f32(__builtin_bswap32(w[i])));
    g_jrec++;
}
// debug: WWHD_T60_PASSLOG_GLIDE=1 adds the drawn joint matrices of Link's models (the CL
// body, the Deku Leaf parachute, the gust) and his glide words (newest step) to each line: " G" then per model drawn
// "<tag> <n> <12 n floats>" (tags c / f / g), then " W m34F2 m34F4 waistZ waistY m355E m3600 proc fanWindTimer"
const bool g_glide = getenv("WWHD_T60_PASSLOG_GLIDE") != nullptr;
std::vector<float> g_gm[3];
uint32_t g_gw_proc = 0;
std::vector<std::pair<uint32_t, std::vector<float>>> g_go;  // Link's other models drawn: (model, root 3x4)
bool on() { return g_f != nullptr; }
void cam(char path, const interp::CamState& s) {
    if (!g_f && !g_jl) return;
    g_cam_path = path;
    g_cam = s;
}
void viewcalc(Cpu* c) {  // J3DModel::viewCalc as drawn (the matrices in place are the drawn ones)
    jl_model(c);
#if WWHD_DECOMP
    const uint32_t play = GD(0x1046F0B0);
    const uint32_t proc = t60::draw::drawing();
    if (!proc || proc != ld32(play + 0x5B34)) return;
#else
    return;
#endif
    const uint32_t model = c->r[3];
    const uint32_t jnt = ld32(model + 0x2C);  // (interp kMdlJoints / kJntMtx / kJntNum)
    const uint32_t mtx = jnt ? ld32(jnt + 0x10) : 0;
    const uint32_t n = jnt ? ld16(jnt + 0x2C) : 0;
#if WWHD_DECOMP
    if (g_glide && mtx && n) {
        const uint32_t morf = ld32(proc + 0x44D0);
        const int tag = model == ld32(proc + 0x448) ? 0 : (morf && model == ld32(morf + 0x90)) ? 1 : model == ld32(proc + 0x53F0) ? 2 : -1;
        if (tag >= 0) {
            const uint32_t* w = (const uint32_t*)ppc_ptr(mtx);
            g_gm[tag].resize(12 * n);
            for (uint32_t k = 0; k < 12 * n; k++) g_gm[tag][k] = u32_as_f32(__builtin_bswap32(w[k]));
            g_gw_proc = proc;
        } else if (g_go.size() < 16) {
            const uint32_t* w = (const uint32_t*)ppc_ptr(mtx);
            std::vector<float> r(12);
            for (int k = 0; k < 12; k++) r[k] = u32_as_f32(__builtin_bswap32(w[k]));
            g_go.emplace_back(model, std::move(r));
        }
    }
#endif
    if (!mtx || n <= g_link_n) return;
    g_link_n = n;
    const uint32_t* w = (const uint32_t*)ppc_ptr(mtx);
    for (int i = 0; i < 3; i++) g_link[i] = u32_as_f32(__builtin_bswap32(w[3 + 4 * i]));
    if (g_joints && n >= kJ0 + kJn)
        for (int j = 0; j < kJn; j++)
            for (int k = 0; k < 12; k++) g_jm[j][k] = u32_as_f32(__builtin_bswap32(w[12 * (kJ0 + j) + k]));
}
void end_pass(uint64_t pass, uint64_t step, bool hold, int phase, int passes, float t, double w) {
    if (g_jl && interp::g_logic_steps >= g_jl_start) {
        g_jrec += interp::fx_jointlog_particles(g_jbuf);
#if WWHD_DECOMP
        const uint8_t jn = (uint8_t)wwhd_t60_steps, jk = (uint8_t)wwhd_t60_stepk;
        const uint8_t jkind = t60::tick30() ? 'T' : t60::sub_step() ? 'S' : 'h';
#else
        const uint8_t jn = 1, jk = 1, jkind = hold ? 'h' : 'T';
#endif
        const uint8_t hd = 'P';
        fwrite(&hd, 1, 1, g_jl);
        fwrite(&pass, 8, 1, g_jl), fwrite(&step, 8, 1, g_jl);
        fwrite(&jn, 1, 1, g_jl), fwrite(&jkind, 1, 1, g_jl), fwrite(&jk, 1, 1, g_jl);
        fwrite(&t, 4, 1, g_jl), fwrite(&w, 8, 1, g_jl);
        fwrite(g_cam.eye, 4, 3, g_jl), fwrite(g_cam.center, 4, 3, g_jl);
        const uint32_t nb = (uint32_t)g_jbuf.size();
        fwrite(&g_jrec, 4, 1, g_jl), fwrite(&nb, 4, 1, g_jl);
        if (nb) fwrite(g_jbuf.data(), 1, nb, g_jl);
        if (pass % 120 == 0) fflush(g_jl);
    }
    g_jbuf.clear();
    g_jrec = 0;
    if (!g_f) {
        g_cam_path = '-';
        g_link_n = 0;
        return;
    }
    static const auto t0 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    const uint32_t play = GD(0x1046F0B0);
#if WWHD_DECOMP
    const unsigned n = wwhd_t60_steps;
    const int kind = t60::tick30() ? 'T' : t60::sub_step() ? 'S' : 'h';
    const unsigned k = wwhd_t60_stepk;
#else
    const unsigned n = 1, k = 1;
    const int kind = hold ? 'h' : 'T';
#endif
    fprintf(g_f, "%llu %llu %d %d %d %u %c%u %.4f %.4f %c %.3f %.3f %.3f %.3f %.3f %.3f", (unsigned long long)pass,
            (unsigned long long)step, hold ? 1 : 0, phase, passes, n, kind, k, t, w, g_cam_path, g_cam.eye[0], g_cam.eye[1],
            g_cam.eye[2], g_cam.center[0], g_cam.center[1], g_cam.center[2]);
    if (g_link_n) fprintf(g_f, " L %.3f %.3f %.3f", g_link[0], g_link[1], g_link[2]);
    else fputs(" L - - -", g_f);
    fprintf(g_f, " ev %u %u %.3f", (unsigned)ld8(play + 0x5292), (unsigned)ld8(play + GI(0x5BB2)), ms);
    if (g_joints && g_link_n >= kJ0 + kJn) {
        fputs(" J", g_f);
        for (int j = 0; j < kJn; j++)
            for (int k = 0; k < 12; k++) fprintf(g_f, " %.5f", g_jm[j][k]);
    }
    if (g_glide && g_gw_proc) {
        fputs(" G", g_f);
        for (int t = 0; t < 3; t++) {
            if (g_gm[t].empty()) continue;
            fprintf(g_f, " %c %u", "cfg"[t], (unsigned)(g_gm[t].size() / 12));
            for (float v : g_gm[t]) fprintf(g_f, " %.4f", v);
            g_gm[t].clear();
        }
        for (const auto& o : g_go) {
            fprintf(g_f, " o %08X", o.first);
            for (float v : o.second) fprintf(g_f, " %.4f", v);
        }
        g_go.clear();
        const uint32_t p = g_gw_proc;
        fprintf(g_f, " W %d %d %d %d %d %.4f %d %d", (int16_t)ld16(p + 0x6942), (int16_t)ld16(p + 0x6944), (int16_t)ld16(p + 0x6928),
                (int16_t)ld16(p + 0x692C), (int16_t)ld16(p + 0x69AE), u32_as_f32(ld32(p + 0x6A58)), (int)ld32(p + 0x65F0),
                (int16_t)ld16(p + 0x6984));
        g_gw_proc = 0;
    }
    fputc('\n', g_f);
    if (pass % 120 == 0) fflush(g_f);
    g_cam_path = '-';
    g_link_n = 0;
}
}  // namespace passlog

namespace editor { void camera_drawn(uint32_t camera); }  // editor/editor_game.cpp: the editor's overlays project with it
static void camera_draw(Cpu* c);
// camera_draw(camera_process_class*)
static std::atomic<uint32_t> g_last_camera{0};
uint32_t interp::last_camera() { return g_last_camera.load(std::memory_order_relaxed); }
// the eye camera_draw drew last (interp::drawn_eye), published at each p->drawn
static std::atomic<float> g_drawn_eye[3];
static std::atomic<bool> g_drawn_eye_valid{false};
static void publish_drawn_eye(const interp::camera::CamState& s) {
    for (int i = 0; i < 3; i++) g_drawn_eye[i].store(s.eye[i], std::memory_order_relaxed);
    g_drawn_eye_valid.store(true, std::memory_order_release);
}
bool interp::drawn_eye(float eye[3]) {
    if (!g_drawn_eye_valid.load(std::memory_order_acquire)) return false;
    for (int i = 0; i < 3; i++) eye[i] = g_drawn_eye[i].load(std::memory_order_relaxed);
    return true;
}
extern "C" void hook_024FFC40(Cpu* c) {
    const uint32_t cam = c->r[3];
    g_last_camera.store(cam, std::memory_order_relaxed);
    camera_draw(c);
    editor::camera_drawn(cam);
    // 60 fps (generated, framegen.h; only while WWHD_FRAMEGEN=1): the camera this frame's scene is drawn
    // with; the renderer makes no in-between frame while another mode already does
    if (framegen::requested())
        framegen::camera_drawn(cam, (interp::interp_on() ? framegen::kInterp : 0u) |
                                        (mods::fast_forward_active() ? framegen::kFastForward : 0u));
}
// The original camera_draw; with VR (vr/vr_game.h) it draws the head-tracked camera, the game's own camera
// state is put back afterwards.
static void camera_draw_orig(Cpu* c) {
#ifdef WWHD_VR
    vr::game::CameraOverride head(c->r[3]);
#endif
    f_024FFC40_orig(c);
}
static void camera_draw_body(Cpu* c);
// Exact culling. Which actors a pass draws decides game logic: a drawn actor's draw takes random
// numbers (the candle and torch flicker of plightcol_plus, one per light per actor), and other draws
// that take them later in the pass (the HUD meter) get other values when that count differs. At 30 fps
// the step is drawn with the exact camera; the logic pass of frame interpolation draws with the
// blended one, so while the camera turned, actors at the screen's edge were drawn or culled
// differently and the game's random sequence left the 30 fps one within seconds (a 120 fps run of the
// Windfall route at step 285). On blended logic passes camera_draw now runs once with the exact camera
// first (its focus lines and the sound listener left out, the zoom ease not advanced twice) and keeps
// j3dSys's view matrix; the culling checks of the pass (fopAcM_cullingCheck 025D6CE8,
// fopAcM_checkCullingBox 025D6B70, J3DUClipper::clip 02838148 on j3dSys's view) see that matrix, so the pass draws the actors the 30 fps frame
// draws, while everything is drawn with the blended camera. Actors drawn before the camera process
// cull with the view the previous pass left: exact after a record pass; after a 40 fps blended record
// pass its pre-run's. (Their second test, the shadow cascades: shadow_cascades_launch.) Passes without
// logic cull with the camera they draw with; what their draws decide does not reach the game's logic
// (fopAc_Draw keeps actor_condition).
// debug: WWHD_INTERP_EXACT_CULL=0 culls with the blended camera as before
std::vector<uint8_t> g_exact_cam_img, g_cam_blended_img;
// j3dSys words camera_draw writes (view matrix +0x38..+0x67, projection words +0x14C +0x160 +0x174 +0x178)
constexpr uint32_t kJ3dCamWords[] = {0x38, 0x3C, 0x40, 0x44, 0x48, 0x4C, 0x50, 0x54, 0x58, 0x5C, 0x60, 0x64, 0x14C, 0x160, 0x174, 0x178};
uint32_t g_exact_j3d_words[16];
uint32_t g_exact_cam_addr = 0;
// The step's camera is drawn exactly by its record pass, the step's last pass, at 30/60/120 fps. Two
// cases leave the camera's last draw before the next step's logic blended: a 40 fps blended record
// pass (no exact pass in its step), and a step whose later passes do not draw the camera at all (the
// fade-out of a scene change: the logic pass drew it blended, the record pass draws no scene). What a
// blended camera_draw wrote (the camera process: view and projection matrices; j3dSys's view; the
// play window's scissor) then stayed in place for the next step's logic: the camera's execute reads
// the scissor (the lock-on camera's sight angle, 40 fps Z-target) and the process kept the blended
// matrices (the camera's process hash at the scene change, 60 fps). The words a blended draw changed
// go back to the exact pre-run's before the next step's logic, unless a later pass of the step drew
// the camera exactly. debug: WWHD_INTERP_CAM_EXACT_BACK=0 does it only after a 40 fps blended record
// pass (as before)
bool g_cam_exact_pending = false;  // the camera's last draw was blended: exact again before the next logic
uint64_t g_exact_img_step = ~0ull;  // the logic step whose pre-run g_exact_cam_img holds
static bool cam_exact_back_on() {
    static const bool off = getenv("WWHD_INTERP_CAM_EXACT_BACK") && !atoi(getenv("WWHD_INTERP_CAM_EXACT_BACK"));
    return !off;
}
// The play window (dComIfGp's dDlst_window_c 10474B7C, 0x2C bytes: view port, scissor +0x18..+0x27,
// camera id): camera_draw sets its scissor from the letterbox height (dCamera_c mTrimHeight), and the
// camera's next execute reads it; it goes back with the camera (above).
// debug: WWHD_INTERP_WINDOW_EXACT=0 leaves the blended scissor in place
static uint32_t window_ea() { return GD(0x10474B7C); }
constexpr int kWindowWords = 0x2C / 4;
uint32_t g_exact_window[kWindowWords], g_blended_window[kWindowWords];
static bool window_exact_on() {
    static const bool off = getenv("WWHD_INTERP_WINDOW_EXACT") && !atoi(getenv("WWHD_INTERP_WINDOW_EXACT"));
    return !off;
}
namespace interp {
bool exact_cull_on() {
    // (VR fork) off in a start that tries VR (mods/vr_controls.h): the view is the head's, never the 30 fps game's
    // camera, so its parity cannot be kept there; off is the culling, shadow cascades and actor conditions as before
    // the upstream merge, in first and third person, without the camera's second draw on blended logic passes
    static const bool off = (getenv("WWHD_INTERP_EXACT_CULL") && !atoi(getenv("WWHD_INTERP_EXACT_CULL"))) || mods::vr_controls();
    return !off;
}
// More than one camera process drawn on a pass (the sea: two, 47C6CE10 then 47C6C2D8 on the ocean route): at 30 fps
// the culls after a camera's draw see that camera's view in j3dSys, so the logic pass's culls after the last camera
// see the last camera's exact view. Only the pass's first camera had the pre-run, and the culls after the second
// camera saw the first camera's exact view (M0-RT-09: a barrel culled differently at N 2, its execute_sub in one run
// only; the first camera moving, the second still). Each further camera of the pass gets a pre-run of its own for
// the culling view (and its zoom ease, which advances on the pre-run); the rest of the pre-run's state (the camera
// image put back, the shadow cascades' camera) stays the first camera's. debug: WWHD_INTERP_CULL_ALL_CAMS=0 keeps
// the first camera's view for the whole pass (as before)
static bool cull_all_cams_on() {
    static const bool off = getenv("WWHD_INTERP_CULL_ALL_CAMS") && !atoi(getenv("WWHD_INTERP_CULL_ALL_CAMS"));
    return !off;
}
prerun_cams::Cams g_prerun_cams;
// true60 (magic bar placement, decomp d_meter_t60_project.h): the HD renderer's 3D camera as the exact pre-run
// left it (*101F95D0 -> cameras[count > 1 ? 1 : 0], the camera mDoLib_projectScreen 025F0EA4 reads): its view matrix
// (0x30) and projection state (sead ProjectionState, 0xAC). The pass's shown camera_draw then builds the blended
// in-between camera into the same objects; a logic reader of the projection (the HUD meter's fly-gauge move, in the play
// scene's draw after camera_draw) takes these back for its call (wwhd_t60_exact_hdcam).
static uint32_t g_exact_hd_view_ea = 0, g_exact_hd_proj_ea = 0;
static uint8_t g_exact_hd_view[0x30], g_exact_hd_proj[0xAC];
static void exact_hdcam_take() {
    g_exact_hd_view_ea = g_exact_hd_proj_ea = 0;
    const uint32_t sys = ld32(GD(0x101F95D0));
    if (!sys) return;
    const uint32_t count = ld32(sys + 0x1020), cams = ld32(sys + 0x1024);
    if (!cams) return;
    const uint32_t cam = ld32(cams + (count > 1 ? 4 : 0));
    if (!cam) return;
    const uint32_t flags = ld32(cam + 0x50);
    const uint32_t view = (flags & 0xC0u) == 0xC0u ? cam + 0x84 : ld32(cam + 0x48);
    const uint32_t proj = (flags & 0x1000u) ? ld32(cam + 0x164) : ld32(cam + 0x4C);
    if (view) { memcpy(g_exact_hd_view, ppc_ptr(view), sizeof g_exact_hd_view); g_exact_hd_view_ea = view; }
    if (proj) { memcpy(g_exact_hd_proj, ppc_ptr(proj), sizeof g_exact_hd_proj); g_exact_hd_proj_ea = proj; }
}
void exact_prerun(Cpu* c) {
    if (!exact_cull_on() || !interp_on()) return;
    const auto kind = g_prerun_cams.take(g_prerun_pass == g_passes, c->r[3], cull_all_cams_on());
    if (kind == prerun_cams::Kind::None) return;
    if (kind == prerun_cams::Kind::More) {  // a further camera: its culling view (and zoom ease) only
        const Cpu saved = *c;
        g_cam_prerun = true;
        g_cam_blended = true;
        f_024FFC40_orig(c);
        memcpy(g_exact_view, ppc_ptr(GD(0x104B45F8)), sizeof g_exact_view);
        g_cam_prerun = false;
        g_cam_blended = false;
        *c = saved;
        return;
    }
    const Cpu saved = *c;
    g_cam_prerun = true;
    g_cam_blended = true;  // (the sound engine keeps the record pass's camera)
    f_024FFC40_orig(c);
    memcpy(g_exact_view, ppc_ptr(GD(0x104B45F8)), sizeof g_exact_view);
    exact_hdcam_take();
    {   // (the exact camera's process for the shadow cascades of a 40 fps blended record pass)
        g_exact_cam_addr = saved.r[3];
        // (the process's size from its profile, +0x10 -> +0x10, as WWHD_PROC_DIGEST takes it)
        const uint32_t prof = ld32(g_exact_cam_addr + 0x10);
        uint32_t size = prof >= 0x10000000 && prof < 0x50000000 ? ld32(prof + 0x10) : 0;
        if (size < 0x100 || size > 0x8000) size = 0;
        g_exact_cam_img.assign((uint8_t*)ppc_ptr(g_exact_cam_addr), (uint8_t*)ppc_ptr(g_exact_cam_addr) + size);
        for (int i = 0; i < 16; i++) g_exact_j3d_words[i] = ld32(GD(0x104B45C0) + kJ3dCamWords[i]);
        for (int i = 0; i < kWindowWords; i++) g_exact_window[i] = ld32(window_ea() + 4 * i);
        g_exact_img_step = g_logic_steps;
    }
    g_cam_prerun = false;
    g_cam_blended = false;
    g_prerun_pass = g_passes;
    *c = saved;
}
// true60 (logic must not read the in-between picture; decomp f_op_actor_mng_t60_cull.h):
// the frame-end view the decomp's culling copy takes on a frame's first step. j3dSys's live view there is the one the
// last draw left, i.e. the blended in-between camera of the tick30 pass's draw; the exact camera's view of that pass
// (exact_prerun, the 30 fps frame's) is the one A's execute reads. Returns 1 and the 0x30 bytes when this or a recent
// pass had the pre-run, 0 otherwise (the decomp keeps the live view). debug: WWHD_T60_CULL_EXACT=0 off
// the HD 3D camera of the exact pre-run (above): its view / projection object addresses and bytes (0x30 / 0xAC); returns 1
// when this or a recent pass had the pre-run (as wwhd_t60_exact_view), 0 otherwise (the reader keeps the live camera); an
// address 0 = that part was not there. debug: WWHD_T60_CULL_EXACT=0 off (with the exact view)
extern "C" __attribute__((visibility("default"))) int wwhd_t60_exact_hdcam(uint32_t* view_ea, void* view, uint32_t* proj_ea, void* proj) {
    static const bool off = getenv("WWHD_T60_CULL_EXACT") && !atoi(getenv("WWHD_T60_CULL_EXACT"));
    if (off || !exact_cull_on() || !interp_on() || g_prerun_pass == ~0ull || g_prerun_pass + 4 < g_passes) return 0;
    // a pass that drew its camera without a pre-run of its own drew it exactly: an exact logic pass of paced interpolation
    // (g_exact_step: drawn unblended), or the first draw of a camera without a history (a state load's
    // ss_reset, a fast-forward switch, a new camera process); the copy in the window is then an earlier step's camera and
    // the live one is this pass's exact draw: no copy. Readers before this pass's camera_draw keep the window.
    // debug: WWHD_T60_HDCAM_THIS_PASS=0 serves the window as before
    static const bool any_pass = getenv("WWHD_T60_HDCAM_THIS_PASS") && !atoi(getenv("WWHD_T60_HDCAM_THIS_PASS"));
    if (!any_pass && g_view_pass == g_passes && g_prerun_pass != g_passes) return 0;
    *view_ea = g_exact_hd_view_ea; *proj_ea = g_exact_hd_proj_ea;
    memcpy(view, g_exact_hd_view, sizeof g_exact_hd_view);
    memcpy(proj, g_exact_hd_proj, sizeof g_exact_hd_proj);
    return 1;
}
extern "C" __attribute__((visibility("default"))) int wwhd_t60_exact_view(void* out) {
    static const bool off = getenv("WWHD_T60_CULL_EXACT") && !atoi(getenv("WWHD_T60_CULL_EXACT"));
    if (off || !exact_cull_on() || !interp_on() || g_prerun_pass == ~0ull || g_prerun_pass + 4 < g_passes) return 0;
    memcpy(out, g_exact_view, sizeof g_exact_view);
    return 1;
}
// the culling view of this pass: the exact camera's on a blended logic pass
struct ExactCullView {
    uint32_t saved[12];
    bool on = false;
    ExactCullView() {
        // debug: WWHD_INTERP_CULL_TRACE=n logs the first n culling checks of logic passes
        static int trace = getenv("WWHD_INTERP_CULL_TRACE") ? atoi(getenv("WWHD_INTERP_CULL_TRACE")) : 0;
        if (trace > 0 && !g_hold && enabled()) {
            trace--;
            LOG("[interp] cull step %llu pass %llu: logic pass %d, exact view %s", (unsigned long long)g_logic_steps, (unsigned long long)g_passes,
                g_logic_pass, g_prerun_pass == g_passes ? "of this pass" : g_prerun_pass + 1 == g_passes ? "of the pass before" : "in memory");
        }
        // (actors drawn before the camera process cull with the view the previous pass left: exact
        // after a record pass, as at 30 fps; after a 40 fps blended record pass, its exact view)
        if (!g_logic_pass || g_hold || (g_prerun_pass != g_passes && g_prerun_pass + 1 != g_passes)) return;
        memcpy(saved, ppc_ptr(GD(0x104B45F8)), sizeof saved);
        memcpy(ppc_ptr(GD(0x104B45F8)), g_exact_view, sizeof g_exact_view);
        on = true;
    }
    ~ExactCullView() { if (on) memcpy(ppc_ptr(GD(0x104B45F8)), saved, sizeof saved); }
};
// The culling frustum (mDoLib_clipper: J3DUClipper mClipper 1048CFF0, mSystemFar 1048D04C, mFovyRate
// 1048D050) is set up by the camera's execute (view_setup 024F8068) with the step's exact fovy, while
// the blended frames are drawn with the blended fovy: during a zoom (telescope, events) things at the
// edge of the screen popped in and out. Passes without logic cull with a frustum set up from the fovy
// they draw with (mDoLib_clipper::setup 025F11AC), the exact one is back at the start of the next pass;
// the logic pass keeps the exact frustum for its culling (the 30 fps game's) and its edge draws
// (edge_draw) test with the blended one. debug: WWHD_INTERP_CLIPPER=0 keeps the exact frustum
// The blended frustum takes the fovy and aspect as view_setup's setup calls do (aspect::clipper_setup_args: Vert+, the
// gameplay FOV scale, the stereo margin). It took the camera's authored fovy as it was: with a gameplay FOV scale above
// 100 % the in-between passes of 120 / 240 fps culled with the narrower original view while drawing the wider one, so
// tall grass, bushes and flowers near the picture's edges (mDoLib_clipper::clip per patch) were drawn on some passes
// and dropped on others (#656; 60 fps has no blended pass without logic). Paced 120 / 240 fps blends at t = k/(n+1)
// with n the in-between frames that fit; lerp_f's (1-t)a + tb then misses even a constant fovy by its last bit, so the
// blended frustum is in use on most steps, not only during zooms. debug: WWHD_INTERP_CLIPPER_FOV=0 as before
constexpr uint32_t kClipperBytes = 0x64;
uint8_t g_clipper_exact[kClipperBytes], g_clipper_blended[kClipperBytes];
uint64_t g_clipper_pass = ~0ull;  // the pass that has a blended frustum
bool g_clipper_in_memory = false; // the blended frustum is in guest memory (a pass without logic)
bool clipper_on() {
    // (VR fork) off in a start that tries VR: the headset's field of view sets the frustum (aspect.cpp), as before
    static const bool off = (getenv("WWHD_INTERP_CLIPPER") && !atoi(getenv("WWHD_INTERP_CLIPPER"))) || mods::vr_controls();
    return !off;
}
static bool clipper_fov_on() {
    static const bool off = getenv("WWHD_INTERP_CLIPPER_FOV") && !atoi(getenv("WWHD_INTERP_CLIPPER_FOV"));
    return !off;
}
void clipper_put_back() {
    if (g_clipper_in_memory) memcpy(ppc_ptr(GD(0x1048CFF0)), g_clipper_exact, kClipperBytes);
    g_clipper_in_memory = false;
}
// with the blended frustum (an edge draw's test on a logic pass)
struct BlendedClipper {
    bool on = false;
    BlendedClipper() {
        if (g_clipper_pass != g_passes || g_clipper_in_memory) return;
        memcpy(ppc_ptr(GD(0x1048CFF0)), g_clipper_blended, kClipperBytes);
        on = true;
    }
    ~BlendedClipper() { if (on) memcpy(ppc_ptr(GD(0x1048CFF0)), g_clipper_exact, kClipperBytes); }
};
}  // namespace interp
extern "C" void f_025F11AC(Cpu* c);  // mDoLib_clipper::setup(fovy, aspect, near, far)
namespace interp {
// camera_draw drew camera `cam` blended with fovy `fovy` (its exact one `exact`)
void clipper_blend(Cpu* c, uint32_t cam, float fovy, float exact) {
    if (!clipper_on() || !(fovy == fovy) || fovy == exact || g_clipper_pass == g_passes) return;
    const uint32_t a = GD(0x1048CFF0);
    memcpy(g_clipper_exact, ppc_ptr(a), kClipperBytes);
    const float far_plane = (float)ldf32(GD(0x1048D04C));  // (the far view_setup chose: the stage's cull point or the camera's)
    const Cpu saved = *c;
    c->f[1].ps0 = fovy;
    c->f[2].ps0 = (float)ldf32(cam + 0xD8);
    c->f[3].ps0 = (float)ldf32(cam + 0xCC);
    c->f[4].ps0 = far_plane;
    if (clipper_fov_on()) aspect::clipper_setup_args(c);  // (as view_setup's calls: the frustum of the view drawn)
    f_025F11AC(c);
    *c = saved;
    memcpy(g_clipper_blended, ppc_ptr(a), kClipperBytes);
    g_clipper_pass = g_passes;
    g_clipper_in_memory = g_hold;
    if (!g_hold) memcpy(ppc_ptr(a), g_clipper_exact, kClipperBytes);
    static int trace = getenv("WWHD_INTERP_CAM_TRACE") ? atoi(getenv("WWHD_INTERP_CAM_TRACE")) : 0;
    if (trace > 0) {
        trace--;
        LOG("[interp] culling frustum step %llu t %.3f: fovy %.3f (exact %.3f), %s", (unsigned long long)g_logic_steps, pass_t(), fovy, exact,
            g_hold ? "this pass culls with it" : "edge draws test with it");
    }
}
}  // namespace interp
// Light state of drawn things (dKy_tevstr_c, 0x1C8 bytes: actors +0x110, other processes and models
// their own). settingTevStruct (025626A4, from the draws) eases it towards the lights around it and
// counts its own timers on every call: with frame interpolation 2x/4x/8x per logic step. Its light
// handling then ran ahead (a light reaching an object a step early), and with it the candle flicker's
// random numbers, which are game logic (the sea route: from step 309). On passes without logic each
// tevstr is saved before its first settingTevStruct of the pass and put back at the start of the next
// pass (after it has been painted), so it advances once per step, on the logic pass, as at 30 fps.
// debug: WWHD_INTERP_TEV_KEEP=0 lets the draws of passes without logic keep it
namespace interp {
struct TevKeep { uint32_t addr; uint8_t bytes[0x1C8]; };
std::vector<TevKeep> g_tev_kept;
void tevstr_put_back() {
    for (auto it = g_tev_kept.rbegin(); it != g_tev_kept.rend(); ++it) memcpy(ppc_ptr(it->addr), it->bytes, sizeof it->bytes);
    g_tev_kept.clear();
}
}  // namespace interp
void interp_tevstr_keep(uint32_t tevstr) {
    using namespace interp;
    static const bool off = getenv("WWHD_INTERP_TEV_KEEP") && !atoi(getenv("WWHD_INTERP_TEV_KEEP"));
    if (off || !g_hold || !enabled() || tevstr < 0x10000000 || tevstr >= 0x50000000) return;
#if WWHD_DECOMP
    // true 60 (an actor's light): the frame-level work on a frame's first step (WWHD_T60_SCENE_FIRST:
    // process creation, the decomp's t60_frame_work_begin sets wwhd_t60_tick30 while it runs) is the 30 Hz frame's logic
    // although the pass is a hold pass: a create's settingTevStruct (daBL_Create's draw_SUB, any create that sets its
    // light) is A's one call of that frame and stays. Kept and put back, the tevStr fell back to dKy_tevstr_init's state
    // (mInitType 123, light position 0) and the actor's light eased in from the origin (Earth Temple room 13 Bubbles, el
    // pairs). N = 1 / the tick30 step: never here (g_tick: unchanged). Negative control WWHD_T60_TEVKEEP_NEGCTRL=1.
    static const bool negctrl = getenv("WWHD_T60_TEVKEEP_NEGCTRL") && atoi(getenv("WWHD_T60_TEVKEEP_NEGCTRL"));
    if (!negctrl && wwhd_t60_tick30 && !t60::tick30()) return;
#endif
    for (const auto& k : g_tev_kept)
        if (k.addr == tevstr) return;
    if (g_tev_kept.size() >= 4096) return;
    g_tev_kept.emplace_back();
    g_tev_kept.back().addr = tevstr;
    memcpy(g_tev_kept.back().bytes, ppc_ptr(tevstr), sizeof g_tev_kept.back().bytes);
}
void interp_exact_cull(Cpu* c, void (*orig)(Cpu*)) {
    // debug: WWHD_INTERP_CULL_ACTOR=hex logs that actor's culling checks on logic passes with hashes of the
    // view matrix, the clipper (f_op_actor_mng) and the shadow cascades
    static const uint32_t who = getenv("WWHD_INTERP_CULL_ACTOR") ? (uint32_t)strtoul(getenv("WWHD_INTERP_CULL_ACTOR"), nullptr, 16) : 0;
    const uint32_t actor = c->r[3];
    interp::ExactCullView v;
    if (who && actor == who && !interp::g_hold) {
        auto h = [](uint32_t a, uint32_t n) { uint64_t x = 1469598103934665603ull; for (uint32_t i = 0; i < n; i++) x = (x ^ ld8(a + i)) * 1099511628211ull; return (unsigned long long)x; };
        uint32_t casc = 0, cn = 0;
        const uint32_t root = ld32(GD(0x101F95D0));
        if (root) { const uint32_t pp = ld32(root + 0x1024); const uint32_t sv = pp ? ld32(pp) : 0; if (sv) { cn = ld32(sv + 0x610 + 0x254); casc = ld32(sv + 0x610 + 0x2C0); } }
        LOG("[interp] cull %08X step %llu: view %016llx swapped %d, clipper %016llx, cascades %u %016llx", actor, (unsigned long long)interp::g_logic_steps,
            h(GD(0x104B45F8), 0x30), v.on, h(GD(0x1048CFF0), 0x80), cn, cn <= 8 && casc ? h(casc, cn * 0x5B4) : 0ull);
    }
    orig(c);
}
namespace interp {
// The shadow cascades. Culling counts an actor as drawn when it is in the camera's view or in one of
// the shadow cascades, which a worker job (setup 027C93A8, from per-frame child 10) computes from the
// camera's view matrix and projection, reading them through pointers while the main thread already
// draws the next pass. The logic pass after a record pass then culled with cascades from whatever
// camera the next pass had written by then, and after a 40 fps blended record pass (no exact pass in
// the step) from the blended camera. On passes followed by a logic pass (the record pass, a 40 fps
// blended record pass) the job gets a copy of the step's exact view and projection taken when the
// pass starts it (the exact camera pre-run's on a blended pass), so the next logic pass culls with
// the cascades the 30 fps frame of the step had. Other passes keep the camera they draw with.
std::atomic<uint32_t> g_shadow_view_src{0}, g_shadow_proj_src{0};
std::atomic<bool> g_shadow_sub{false};
constexpr uint32_t kShadowView = 0x30, kShadowProj = 0x80;
void shadow_cascades_launch() {
    g_shadow_sub = false;
    if (!exact_cull_on() || !interp_on() || !(record_pass() || record_blended())) return;
    const uint32_t v = g_shadow_view_src, pr = g_shadow_proj_src, slot = mem::fixed_slot(mem::kFixShadowCam);
    if (!v || !pr) return;
    if (record_pass()) {  // drawn exactly: the camera as it is now
        memcpy(ppc_ptr(slot), ppc_ptr(v), kShadowView);
        memcpy(ppc_ptr(slot + kShadowView), ppc_ptr(pr), kShadowProj);
    } else {  // a blended pass: the exact camera of its pre-run
        const uint32_t lo = g_exact_cam_addr, hi = lo + (uint32_t)g_exact_cam_img.size();
        if (g_prerun_pass != g_passes || v < lo || v + kShadowView > hi || pr < lo || pr + kShadowProj > hi) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                LOG("[interp] shadow cascades: camera %08X/%08X not in the camera process %08X..%08X: not taken from the exact camera", v, pr, lo, hi);
            }
            return;
        }
        memcpy(ppc_ptr(slot), g_exact_cam_img.data() + (v - lo), kShadowView);
        memcpy(ppc_ptr(slot + kShadowView), g_exact_cam_img.data() + (pr - lo), kShadowProj);
    }
    g_shadow_sub = true;
}
}  // namespace interp
// the cascade setup (worker thread): view r5, projection r6
extern "C" void f_027C93A8_orig(Cpu* c);
extern "C" void hook_027C93A8(Cpu* c) {
    using namespace interp;
    g_shadow_view_src = c->r[5];
    g_shadow_proj_src = c->r[6];
    if (g_shadow_sub) {
        const uint32_t slot = mem::fixed_slot(mem::kFixShadowCam);
        c->r[5] = slot;
        c->r[6] = slot + kShadowView;
    }
    f_027C93A8_orig(c);
}
// dCamera_c::Draw (024FFC18, end of camera_draw): the focus lines, drawn once per pass (not in the
// exact pre-run, which would draw them, and take their random numbers, a second time)
extern "C" void f_024FFC18_orig(Cpu* c);
extern "C" void hook_024FFC18(Cpu* c) {
    if (interp::g_cam_prerun) { c->r[3] = 1; return; }
#ifdef WWHD_DECOMP_FAST
    if (cheapib::replaying()) { c->r[3] = 1; return; }  // (cheapib's camera patch on a replayed pass: no 2D lists recorded)
#endif
    f_024FFC18_orig(c);
}
extern "C" void f_025D6CE8_orig(Cpu* c);
extern "C" void f_025D4654(Cpu* c);
// Actors the step's logic pass did not draw (culled with the exact camera, as the 30 fps frame culls
// them) but a later pass draws (its blended camera shows them; or the edge draws below): their draw
// leaves draw-side state in their memory (animation caches, line buffers, rope point counts) that the
// 30 fps game, which did not draw them, does not have. Their memory is saved before such a draw and
// put back at the start of the next pass (after the pass has been painted), except the links of their
// packets that a draw list still holds.
// The same holds for actors the logic pass did draw: their draw runs once per step at 30 fps, on every
// pass with interpolation, and some draws hand state on to the next execute. The grass cutter
// (daNpc_Ym1_c::_draw, 022F8F30; Outset) moves mKariFlag (+0xA0B, set through the mass area check
// after the executes) into +0xA0C and clears it: a second draw in the step cleared +0xA0C, the next
// execute (kari_1) saw no grass and stopped cutting; the cut sound, its particle and the random
// numbers after it went missing at 60 fps, and every random number after that differed. Every actor
// a pass without logic draws is therefore kept and put back, so the next logic step sees what the
// 30 fps game's single draw left. (VR fork) opt-in: WWHD_INTERP_KEEP_DRAWN=1; off, only
// the actors the logic pass did not draw are kept (as before)
namespace interp {
// (VR fork) off by default, VR or not: WWHD_INTERP_KEEP_DRAWN=1 turns it on (flat starts only: exact culling, which it
// needs, is off in any VR start)
bool keep_drawn_on() {
    static const bool on = getenv("WWHD_INTERP_KEEP_DRAWN") && atoi(getenv("WWHD_INTERP_KEEP_DRAWN"));
    return on;
}
struct ActorKeep { uint32_t actor; std::vector<uint32_t> words; };
// the process manager's part of an actor (f_pc_base.h, f_op_actor.h): base_process_class (+0 .. +0xB8:
// state, layer, line, delete and priority tags), leafdraw_class (.. +0xC4: draw method and priority),
// fopAc_ac_c's actor_type, actor_tag, draw_tag (+0xDC: the draw list's link), sub_method, heap (.. +0xF8)
constexpr uint32_t kProcessTags = 0xF8;
std::vector<ActorKeep> g_actor_kept;
// The models such a draw calcs (J3DModel::calc 027F4D5C: the joint world matrices, model +0x2C ->
// block +0x10, block +0x2C count) live outside the actor, and its next execute may read them: the
// harbour boat (ikada) places its crane rope from joint 1's matrix (setRopePos). A boat the step's
// logic pass culled but the 120 fps record pass drew had its matrices calced a step early and its
// rope moved off the 30 fps one. Their matrices are saved before the calc and put back with the
// actor. debug: WWHD_INTERP_KEEP_MODELS=0 leaves them calced
uint32_t g_keep_drawing = 0;  // the kept actor whose draw is running
struct ModelKeep { uint32_t mtx; std::vector<uint32_t> words; };
std::vector<ModelKeep> g_model_kept;
void model_calc_before(uint32_t model) {
    static const bool off = getenv("WWHD_INTERP_KEEP_MODELS") && !atoi(getenv("WWHD_INTERP_KEEP_MODELS"));
    if (!g_keep_drawing || off) return;
    const uint32_t jnt = ld32(model + 0x2C), mtx = jnt ? ld32(jnt + 0x10) : 0, n = jnt ? ld16(jnt + 0x2C) : 0;
    if (mtx < 0x10000000 || mtx >= 0x50000000 || n == 0 || n > 1024 || g_model_kept.size() >= 512) return;
    for (const auto& k : g_model_kept)
        if (k.mtx == mtx) return;
    g_model_kept.push_back({mtx, std::vector<uint32_t>(12 * n)});
    memcpy(g_model_kept.back().words.data(), ppc_ptr(mtx), 48 * n);
}
// The draws' GPU buffer selectors (interp_keep.h, issue #446): the put-back leaves them as the last
// draw left them.
DrawSideWords g_draw_side;
void keep_draw_side(uint32_t ea) { g_draw_side.add(ea); }
void actor_keep(uint32_t actor) {
    for (const auto& k : g_actor_kept)
        if (k.actor == actor) return;
    const uint32_t prof = ld32(actor + 0x10);
    uint32_t size = prof >= 0x10000000 && prof < 0x50000000 ? ld32(prof + 0x10) : 0;
    if (size < 0x3AC || size > 0x20000 || g_actor_kept.size() >= 4096) return;
    g_actor_kept.push_back({actor, std::vector<uint32_t>(size / 4)});
    memcpy(g_actor_kept.back().words.data(), ppc_ptr(actor), size & ~3u);
}
void actors_put_back() {
    for (auto it = g_actor_kept.rbegin(); it != g_actor_kept.rend(); ++it) {
        const uint32_t actor = it->actor, n = (uint32_t)it->words.size();
        uint32_t* cur = (uint32_t*)ppc_ptr(actor);
        auto entered = [&](uint32_t i) {  // J3DPacket in the actor: +0x94 its draw-list slot, +0x10 the next packet
            if (i * 4 < 0x94) return false;
            const uint32_t slot = __builtin_bswap32(cur[i]);
            if (slot < 0x10000000 || slot >= 0x50000000 || (slot & 3)) return false;
            const uint32_t pkt = actor + 4 * i - 0x94;
            uint32_t q = ld32(slot);
            for (int k = 0; q && k < 4096; k++) {
                if (q == pkt) return true;
                if (q < 0x10000000 || q >= 0x50000000 || (q & 3)) return false;
                q = ld32(q + 0x10);
            }
            return false;
        };
        std::vector<uint32_t> keep;
        for (uint32_t i = 0x94 / 4; i < n; i++)
            if (cur[i] != it->words[i] && entered(i)) { keep.push_back(i); keep.push_back(i - (0x94 - 0x10) / 4); }
        // (the process manager's part, +0 .. kProcessTags: its state and queue tags. Logic after the draw
        // in the same pass changes them: a scene change queues the room's actors for deletion (state,
        // layer, line, delete, priority and draw tags). Put back, the actor left the delete queue's view
        // of it (delete tag cleared, still linked in the queue) and the next pass's deletion crashed on
        // a null layer (fpcLy_DeletedMesg, 40/120 fps, a scene change at sea); its draw tag went back
        // into use. No draw writes them: left alone. debug: WWHD_INTERP_KEEP_PROCESS_TAGS=0 puts them
        // back too, as before)
        static const bool tags_too = getenv("WWHD_INTERP_KEEP_PROCESS_TAGS") && !atoi(getenv("WWHD_INTERP_KEEP_PROCESS_TAGS"));
        g_draw_side.indices_in(actor, n, keep);  // (the draws' GPU buffer selectors: as the last draw left them)
        put_back_words(cur, it->words.data(), n, tags_too ? 0 : kProcessTags / 4, keep);
    }
    g_actor_kept.clear();
    for (auto it = g_model_kept.rbegin(); it != g_model_kept.rend(); ++it)
        memcpy(ppc_ptr(it->mtx), it->words.data(), 4 * it->words.size());
    g_model_kept.clear();
}
}  // namespace interp
// Edge of the screen on blended logic passes: an actor the exact camera culls (so the 30 fps frame does
// not draw it) but the blended camera of the frame shows would be missing from that one frame while
// the camera turns. It is drawn a second time with the pass's own camera, as on a pass without logic
// (g_hold for the call: its random numbers, light state, animations, per-draw state and culling
// result do not reach the game's logic; see the hold-pass hooks). debug: WWHD_INTERP_EDGE_DRAW=0
bool cull_too_small(uint32_t actor);  // hooks_cull.cpp
namespace interp {
void edge_draw(const Cpu& call, Cpu* c, uint32_t actor) {
    static const bool off = getenv("WWHD_INTERP_EDGE_DRAW") && !atoi(getenv("WWHD_INTERP_EDGE_DRAW"));
    if (off || g_hold || !g_logic_pass || !exact_cull_on() || (g_prerun_pass != g_passes && g_prerun_pass + 1 != g_passes)) return;
    if (!(ld32(actor + 0x2E4) & 0x04) || !(ld32(actor + 0x2E0) & 0x100)) return;  // drawn, or not by culling
    const Cpu result = *c;
    *c = call;
    bool culled;
    {
        BlendedClipper blended;
        f_025D6CE8_orig(c);  // (the check with the pass's own camera)
        culled = c->r[3] != 0 || ::cull_too_small(actor);
    }
    if (!culled) {
        static int trace = getenv("WWHD_INTERP_CULL_TRACE") ? atoi(getenv("WWHD_INTERP_CULL_TRACE")) : 0;
        if (trace > 0) {
            trace--;
            LOG("[interp] step %llu: actor %08X culled by the exact camera, drawn with the pass's", (unsigned long long)g_logic_steps, actor);
        }
        const uint32_t status = ld32(actor + 0x2E0), condition = ld32(actor + 0x2E4);
        actor_keep(actor);  // (put back after the pass has been painted)
        *c = call;
        g_hold = true;
        f_025D4654(c);  // (through the hooks: as on a pass without logic)
        g_hold = false;
        st32(actor + 0x2E0, status);
        st32(actor + 0x2E4, condition);
    }
    *c = result;
}
}  // namespace interp
// fopAcM_checkCullingBox (025D6B70): the other culling check on j3dSys's view
extern "C" void f_025D6B70_orig(Cpu* c);
extern "C" void hook_025D6B70(Cpu* c) { interp_exact_cull(c, f_025D6B70_orig); }
// J3DUClipper::clip(clipper, view, pos, radius) (02838148) with j3dSys's view: draws that test their
// own visibility (bombs, before they set up their light; the particle system's simple emitters; the
// trees' clip state)
extern "C" void f_02838148_orig(Cpu* c);
// debug: WWHD_INTERP_CLIP_STATS=from-to logs, for each pass of logic steps from..to, how many of these checks ran and
// how many culled (tall grass, flowers and trees check each patch here: #656's in-between frustum)
static void clip_stats(bool culled) {
    static uint64_t from = 0, to = 0;
    static const bool on = [] {
        const char* e = getenv("WWHD_INTERP_CLIP_STATS");
        return e && sscanf(e, "%llu-%llu", (unsigned long long*)&from, (unsigned long long*)&to) == 2;
    }();
    if (!on) return;
    static uint64_t pass = ~0ull, step = 0;
    static double t = 0;
    static bool hold = false;
    static unsigned calls = 0, cut = 0;
    if (pass != interp::g_passes) {
        if (calls && step >= from && step <= to)
            LOG("[interp] clip stats step %llu pass %llu t %.3f %s: %u checks, %u culled", (unsigned long long)step, (unsigned long long)pass, t,
                hold ? "hold" : "logic", calls, cut);
        pass = interp::g_passes, step = interp::g_logic_steps, t = interp::pass_t(), hold = interp::g_hold, calls = cut = 0;
    }
    calls++;
    cut += culled;
}
extern "C" void hook_02838148(Cpu* c) {
    static const uint32_t view = GD(0x104B45F8);
    if (c->r[4] != view) { f_02838148_orig(c); return; }
    interp::ExactCullView v;
    f_02838148_orig(c);
    clip_stats(c->r[3] != 0);
}
#if WWHD_DECOMP
// true 60 (t60_draw.h): a converted camera process is drawn at the interpolated world's phase: the camera of its step at
// the world's time (between two of its steps: blended), drawn as an exact camera; the logic pass's culling view stays
// the one of its newest step (the logic's, as the exact camera's pre-run gives it). false: not aligned
static bool t60_camera(Cpu* c, uint32_t cam, interp::Prev* p) {
    using namespace interp;
    if (!enabled()) return false;
    const CamState cur = read_cam(cam);
    CamState drawn;
    const double cam_w = t60_world_time();
    if (!t60::draw::camera(cam, cur, read_shake(cam), cam_w, drawn)) return false;
    g_t60_cam_w = cam_w, g_t60_cam_w_pass = g_passes;  // (the flyer's magic gauge)
    if (g_blend_draw && !g_hold && p->valid) exact_prerun(c);
    write_cam(cam, drawn);
    p->drawn = drawn;
    p->drawn_pass = g_passes;
    publish_drawn_eye(drawn);
    passlog::cam('t', drawn);
    cam_trace(cam, "t60");
    f_024FFC40_orig(c);
    g_view_pass = g_passes;
    write_cam(cam, cur);
    p->s = cur;  // (the record the normal path blends from, should the alignment end)
    p->shake = read_shake(cam);
    p->trim = (float)ldf32(cam + kCamBody + kTrimHeight);
    p->valid = true;
    return true;
}
#endif
static void camera_draw(Cpu* c) {
    const uint32_t saved = interp::g_drawing_cam;
    interp::g_drawing_cam = c->r[3];
    camera_draw_body(c);
    interp::g_drawing_cam = saved;
}
static void camera_draw_body(Cpu* c) {
    using namespace interp;
    uint32_t cam = c->r[3];
    mods::moon_jump_camera(cam);
    Prev* p = prev_for(cam);
#if WWHD_DECOMP
    if (t60_camera(c, cam, p)) return;  // (true 60: a converted camera)
#endif
    if (g_blend_draw) {  // blended between the step drawn last (S) and the new one (S+1)
        if (!g_hold && p->valid) exact_prerun(c);  // (logic pass: the exact camera's culling view first)
        CamState cur = read_cam(cam);
        float trim_drawn = NAN;  // the exact letterbox height, when it was drawn blended
        if (p->valid) {
            if (!g_hold) {  // logic pass: the step's snap decision
                p->snap = step_is_cut(p->s, cur, p->last_step);
                if (p->snap) render::note_view_cut();  // (nothing unless DLSS runs: view_cuts_wanted)  // (a camera cut: DLSS starts new histories, docs/VR_DLSS.md)
                p->snap_step = g_logic_steps;
                const float la = camera::dist(p->s.eye, p->s.center), lb = camera::dist(cur.eye, cur.center);
                const camera::StepInfo info = step_info(cam, g_logic_steps);
                p->dist_mode = camera::distance_mode(info, dist_rule_mode(), wall_blend(), la, lb);
                static int dist_trace = getenv("WWHD_INTERP_CAM_DIST_TRACE") ? atoi(getenv("WWHD_INTERP_CAM_DIST_TRACE")) : 0;
                if (dist_trace > 0 && !p->snap && camera::distance_jump(la, lb)) {
                    dist_trace--;
                    LOG("[interp] camera %08X step %llu: distance %.1f -> %.1f (%s)", cam, (unsigned long long)g_logic_steps, la, lb,
                        p->dist_mode == camera::kDistSnap   ? "drawn exactly: collision pull-in or event camera"
                        : p->dist_mode == camera::kDistNear ? "blended at the nearer distance: along a wall"
                                                            : "blended");
                }
            }
            if (p->snap_step == g_logic_steps && !p->snap) {
                // (a shaking camera: the base camera blended, the new step's shake on top)
                const camera::Shake shake = read_shake(cam);
                write_cam(cam, camera::blend_shaken(p->s, p->shake, cur, shake, pass_t(), p->dist_mode));
                static int shake_trace = getenv("WWHD_INTERP_CAM_TRACE") ? atoi(getenv("WWHD_INTERP_CAM_TRACE")) : 0;
                if (shake_trace > 0 && (shake.on || p->shake.on)) {
                    shake_trace--;
                    LOG("[interp] camera shake step %llu t %.3f: eye offset y %.2f -> %.2f, drawn eye y %.2f (exact %.2f)",
                        (unsigned long long)g_logic_steps, pass_t(), p->shake.on ? p->shake.eye[1] : 0.0f, shake.on ? shake.eye[1] : 0.0f,
                        (float)ldf32(cam + kEye + 4), cur.eye[1]);
                }
            }
            // letterbox bars (interp_camera.h trim_blends): between the steps' heights
            const uint32_t body = cam + kCamBody;
            const float trim = (float)ldf32(body + kTrimHeight);
            if (p->snap_step == g_logic_steps && !p->snap &&
                camera::trim_blends((int32_t)ld32(body + kTrimSize), p->trim, trim, (float)ldf32(body + kCinemaTrim)))
            {
                trim_drawn = trim;
                stf32(body + kTrimHeight, lerp_f(p->trim, trim, pass_t()));
                static int trim_trace = getenv("WWHD_INTERP_CAM_TRACE") ? atoi(getenv("WWHD_INTERP_CAM_TRACE")) : 0;
                if (trim_trace > 0) {
                    trim_trace--;
                    LOG("[interp] letterbox step %llu t %.3f: %.2f -> %.2f, drawn %.2f", (unsigned long long)g_logic_steps, pass_t(), p->trim, trim,
                        (float)ldf32(body + kTrimHeight));
                }
            }
        }
        p->drawn = read_cam(cam);
        p->drawn_pass = g_passes;
        publish_drawn_eye(p->drawn);
        passlog::cam(p->valid && p->snap_step == g_logic_steps && p->snap ? 's' : p->valid ? 'b' : 'n', p->drawn);
        // (also on a snap: the sound listener keeps following only the record pass's camera)
        g_cam_blended = p->valid;
        cam_trace(cam, "blended");
        camera_draw_orig(c);
        g_cam_blended = false;
        g_view_pass = g_passes;
        if (p->valid) clipper_blend(c, cam, (float)ldf32(cam + kFovy), cur.fovy);
        write_cam(cam, cur);
        if (trim_drawn == trim_drawn) stf32(cam + kCamBody + kTrimHeight, trim_drawn);  // (exact back)
        if (record_blended()) {  // 40 fps blended record pass: the step's camera for the next step's frames
            p->s = cur;
            p->shake = read_shake(cam);
            p->trim = (float)ldf32(cam + kCamBody + kTrimHeight);
            p->valid = true;
        }
        // (what this camera_draw wrote goes back to the step's exact pre-run's before the next step's
        // logic unless a later pass draws the camera exactly: g_cam_exact_pending)
        const bool back = cam_exact_back_on() ? g_exact_img_step == g_logic_steps : record_blended() && g_prerun_pass == g_passes;
        if (back && g_exact_cam_addr == cam && !g_exact_cam_img.empty()) {
            g_cam_exact_pending = true;
            g_cam_blended_img.assign((uint8_t*)ppc_ptr(cam), (uint8_t*)ppc_ptr(cam) + g_exact_cam_img.size());
            for (int i = 0; i < kWindowWords; i++) g_blended_window[i] = ld32(window_ea() + 4 * i);
        }
        return;
    }
    if (cam == g_exact_cam_addr) g_cam_exact_pending = false;  // (drawn exactly: nothing to put back)
    p->s = read_cam(cam);  // exact step: remember it for the next step's blended frames
    p->shake = read_shake(cam);
    p->trim = (float)ldf32(cam + kCamBody + kTrimHeight);
    p->valid = true;
    p->drawn = p->s;
    p->drawn_pass = g_passes;
    publish_drawn_eye(p->drawn);
    passlog::cam('e', p->drawn);
    cam_trace(cam, "exact");
    static const bool dbg = getenv("WWHD_T60_CAMDRAWLOG") != nullptr;  // debug: statics camera_draw writes
    if (dbg && g_hold) {
        static std::vector<uint32_t> before;
        static std::unordered_map<uint32_t, int> cnt;
        static int n = 0;
        const uint32_t lo = GD(0x10100000), hi = 0x10500000;
        before.assign((uint32_t*)ppc_ptr(lo), (uint32_t*)ppc_ptr(hi));
        camera_draw_orig(c);
        const uint32_t* cur = (const uint32_t*)ppc_ptr(lo);
        for (size_t i = 0; i < before.size(); i++)
            if (cur[i] != before[i]) cnt[lo + 4 * (uint32_t)i]++;
        if (++n % 200 == 0) {
            std::vector<std::pair<uint32_t, int>> v(cnt.begin(), cnt.end());
            std::sort(v.begin(), v.end());
            std::string o;
            uint32_t start = 0, last = 0; int c0 = 0;
            for (auto& [a, k] : v) {
                if (start && a == last + 4) { last = a; continue; }
                if (start) { char t[48]; snprintf(t, sizeof t, " %08X-%08X:%d", start, last + 3, c0); o += t; }
                start = last = a; c0 = k;
            }
            if (start) { char t[48]; snprintf(t, sizeof t, " %08X-%08X:%d", start, last + 3, c0); o += t; }
            LOG("[camdrawlog]%s", o.c_str());
        }
        return;
    }
    camera_draw_orig(c);
    g_view_pass = g_passes;
}

// The HD projection zoom (dCamera_c +0x730 mScale, +0x734 mTarget): camera_draw, which runs on every
// drawn pass, eases it towards 1 with cLib_addCalc (0.2, at most 0.3, at least 0.1 per call) after
// the cinema-scope display mode (trim sizes 2/3 set 4:3, 1.333) ends, so the ease ran 2x/4x/8x per
// logic step. The call (returning to 0250018C) is gated (interp_fade.h floats_call): the zoom eases
// once per logic step and every pass shows it at its fraction. game_hooks.cpp hook_0200ECD4 hands the
// call here. debug: WWHD_INTERP_ZOOM_EASE=0 turns the gate off
namespace interp {
bool zoom_ease(Cpu* c, void (*orig)(Cpu*)) {
    static const bool off = getenv("WWHD_INTERP_ZOOM_EASE") && !atoi(getenv("WWHD_INTERP_ZOOM_EASE"));
    if (!interp_on() || off || !g_drawing_cam) return false;
    Prev* p = prev_for(g_drawing_cam);
    const uint32_t v = c->r[3];
    float x = (float)ldf32(v), before = x;
    double ret = 0;
    // (the exact pre-run of a logic pass advanced it: the blended run after it only shows it)
    const bool advance = !g_hold && (g_cam_prerun || g_prerun_pass != g_passes);
    fade::floats_call(p->zoom, g_drawing_cam, g_logic_steps, advance, g_cam_prerun ? 1.0f : pass_t(), 1u, &x, [&](float* y) {
        stf32(v, y[0]);
        orig(c);
        y[0] = (float)ldf32(v);
        ret = c->f[1].ps0;
    });
    stf32(v, x);
    c->f[1].ps0 = ret;
    // (camera_draw stores the drawn zoom in mScale/mTarget, dCamera_c +0x730/+0x734: exact again before
    // the next step's logic after a 40 fps blended record pass)
    if (x != p->zoom.after[0])
        for (uint32_t o : {0x730u, 0x734u}) exact_after_pass(g_drawing_cam + kCamBody + o, f32_as_u32(p->zoom.after[0]), 4);
    static int trace = getenv("WWHD_INTERP_CAM_TRACE") ? atoi(getenv("WWHD_INTERP_CAM_TRACE")) : 0;
    if (trace > 0 && (before != 1.0f || x != 1.0f)) {
        trace--;
        LOG("[interp] zoom ease step %llu t %.3f: %.4f -> %.4f, drawn %.4f", (unsigned long long)g_logic_steps, pass_t(), p->zoom.before[0],
            p->zoom.after[0], x);
    }
    return true;
}
}  // namespace interp

// dCamera_c::bumpCheck (024FD11C, from dCamera_c::Run in the camera's execute): the collision check
// that pulls the eye in front of walls, trees and bushes. dCamera_c +0 is its camera process (the
// one camera_draw draws), +0x510 mEventFlags: Run clears 0x80 and 0x80000 just before the call, and
// bumpCheck sets 0x80 (wall hit, eye placed in front of it) or 0x80000 (corner). The step's
// camera_draw applies the 10 % distance rule (interp_camera.h) only on such steps, and for event and
// demo cameras (style algorithm 11: mCamParam +4 -> +4; the demo object's active camera,
// dDemo_object_c +0x84). Whether the camera's previous step had a hit too (pulled_before) tells a
// camera following a wall from a sudden pull-in (#585).
extern "C" void f_024FD11C_orig(Cpu* c);
extern "C" void hook_024FD11C(Cpu* c) {
    using namespace interp;
    const uint32_t dcam = c->r[3];
    f_024FD11C_orig(c);
    if (!enabled()) return;
    const uint32_t cam = ld32(dcam);
    camera::StepInfo info;
    info.pulled = (ld32(dcam + 0x510) & 0x80080u) != 0;
    const uint32_t param = ld32(dcam + 0x8A8);
    info.event = param && ld32(param + 4) == 11;
    const uint32_t demo = ld32(GD(0x101D5FFC));
    info.event = info.event || (demo && ld32(demo + 0x84) != 0);
    CamStep* slot = nullptr;
    for (auto& s : g_cam_step)
        if (s.cam == cam) slot = &s;
    if (!slot) {  // a new camera process: the slot used longest ago
        slot = &g_cam_step[0];
        for (auto& s : g_cam_step)
            if (s.step == ~0ull || (slot->step != ~0ull && s.step < slot->step)) slot = &s;
    }
    if (slot->cam == cam && slot->step == g_logic_steps) {
        info.pulled = info.pulled || slot->info.pulled;  // (called again on the same step)
        info.event = info.event || slot->info.event;
        info.pulled_before = slot->info.pulled_before;
    } else {
        info.pulled_before = slot->cam == cam && slot->step + 1 == g_logic_steps && slot->info.pulled;
    }
    slot->cam = cam;
    slot->step = g_logic_steps;
    slot->info = info;
    static int trace = getenv("WWHD_INTERP_CAM_TRACE") ? atoi(getenv("WWHD_INTERP_CAM_TRACE")) : 0;
    if (trace > 0 && (info.pulled || info.event)) {
        trace--;
        LOG("[interp] camera %08X step %llu: %s%s", cam, (unsigned long long)g_logic_steps, info.pulled ? "collision pull-in " : "",
            info.event ? "event/demo camera" : "");
    }
}

// Models. J3DModel::calc (027F4D5C, actor Execute or Draw) writes the world (joint) matrices:
// model +0x2C -> joint matrix block, block +0x10 -> world matrices (3x4, row-major), block +0x2C
// u16 count. In actor Draw, J3DModel::viewCalc (027F55FC, via mDoExt_modelUpdateDL /
// modelEntryDL) computes view-space draw matrices (027DE8A0) and queues the model for the
// "update_ubo" job thread, whose UBO update (027F5018) copies the world matrices into the uniform
// buffers the painter uses, concurrently with the rest of the main thread's draw.
// Record pass: record each model's world matrices (step S+1, keyed by the joint matrix block).
// Logic pass and blended hold passes: viewCalc and the UBO update run on blend(recorded step,
// current step, pass_t()), both on the main thread inside the viewCalc hook (the job skips the
// model); right after, the exact matrices are back in place, so game logic and attachments
// (swords, carried bombs, the boat's parts) keep reading the exact step.
// (The UBO update used to stay on the job thread, with the blended matrices written into the
// model's world matrices around it: that put them in guest memory while the main thread was still
// drawing, and whatever it attached to the model in that window - an item in Link's hand, parts of
// the boat - was placed from the blended matrices and then blended a second time: random one-frame
// jumps of carried and attached models (issue #68).)
namespace interp {
float pass_t();
namespace {
constexpr uint32_t kMdlJoints = 0x2C, kJntMtx = 0x10, kJntNum = 0x2C;
constexpr int kMaxJoints = 1024;

const SplooshMarkers* g_sploosh_markers = nullptr;  // scoped to the board draw, main thread only

struct ModelPrev {
    uint8_t marker_cell = 0;
    uint32_t mtx = 0;
    uint64_t pass = 0;  // hold pass it was recorded on
    std::vector<uint32_t> w;  // raw guest words, 12 per matrix
    std::vector<uint8_t> stale;  // per joint: hidden and not updated on that record pass (interp_joints.h)
    std::vector<float> turn;     // (looping spins only, loop_spin_model) per joint: its turn from the step before, axis * radians
};
std::unordered_map<uint32_t, ModelPrev> g_models;
// 40 fps blended record pass: the records it replaced, which its blends use (cleared every pass)
std::unordered_map<uint32_t, ModelPrev> g_models_before;
// shown: joints of blended models drawn at the current step (hidden pose joints coming back)
struct ModelStats { uint32_t blended = 0, fresh = 0, cut = 0, shown = 0; } g_mstats;

// Does joint `j` of `model` draw nothing? True when the joint has shapes of its own and every one is
// hidden. HD J3D layout (as in daPy_lk_c::setDrawHandModel): model +0xAC model data; data +4 joint
// count, +8 joint nodes (0x1C each); node +0x10 the first material of its mesh, material +4 the next
// one, +8 its shape; shape +4 visible (u8). Joints without shapes (bones) count as drawn.
bool joint_hidden(uint32_t data, uint32_t j) {
    uint32_t mat = ld32(ld32(data + 8) + j * 0x1C + 0x10);
    if (!mat) return false;
    for (int guard = 0; mat && guard < 256; mat = ld32(mat + 4), guard++) {
        const uint32_t shape = ld32(mat + 8);
        if (!shape || ld8(shape + 4)) return false;
    }
    return !mat;
}
// models whose UBO update of this pass already ran on the main thread (blended), per model: the
// update_ubo job skips that many of its updates
std::mutex g_ubo_mu;
std::unordered_map<uint32_t, uint32_t> g_ubo_done;

float wf(uint32_t w) { return u32_as_f32(__builtin_bswap32(w)); }
// ---- (2026-12-02, a PS VR2 player's video: the Earth Temple's sun emblems' rays "jumping, resetting their spin
// cycle") daObjSwLight (d_a_obj_swlight.cpp) spins its 8 rays, 45 degrees apart, with a looping joint animation. At
// the loop the joints turn back to the loop's start, the same picture to the eye, and the in-between frames blended
// that turn the short way: the rays swung back for a step. The emblem's draw (02395ED4, wrapped through the
// dispatch table: install_loop_spin_wrap) names its model; on that model's in-between frames a joint whose turn
// reverses and is over 1.5 times its turn the step before (at least half a degree) is turned on forward from the
// last step by that step's turn instead (its position blended). Any model's joints that turn in place are checked the
// same way (the giant sun heads), the turn back at least 8 degrees. WWHD_INTERP_LOOP_SPIN=0: blended as before
std::unordered_map<uint32_t, uint64_t> g_loopSpinModels;  // model -> the record pass its draw was last seen on
PpcFunc g_swlightDrawOrig = nullptr;
struct { uint64_t steps = 0, resets = 0; float maxDeg = 0; } g_spin;
bool loop_spin_model(uint32_t model) { return !g_loopSpinModels.empty() && g_loopSpinModels.count(model); }
// the turn from world matrix a to b (guest words, 3x4), as axis * radians (false: a degenerate matrix)
bool joint_turn(const uint32_t* pa, const uint32_t* pb, float out[3]) {
    float A[3][3], B[3][3];
    for (int j = 0; j < 3; ++j) {
        float sa = 0, sb = 0;
        for (int i = 0; i < 3; ++i) {
            A[i][j] = wf(pa[4 * i + j]), B[i][j] = wf(pb[4 * i + j]);
            sa += A[i][j] * A[i][j], sb += B[i][j] * B[i][j];
        }
        if (!(sa > 1e-12f) || !(sb > 1e-12f)) return false;
        sa = 1.0f / std::sqrt(sa), sb = 1.0f / std::sqrt(sb);
        for (int i = 0; i < 3; ++i) A[i][j] *= sa, B[i][j] *= sb;
    }
    float D[3][3];  // B * A^T
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) D[i][k] = B[i][0] * A[k][0] + B[i][1] * A[k][1] + B[i][2] * A[k][2];
    const float c = std::clamp((D[0][0] + D[1][1] + D[2][2] - 1.0f) * 0.5f, -1.0f, 1.0f);
    const float ang = std::acos(c), s = std::sin(ang);
    if (!(ang > 1e-5f) || !(s > 1e-4f)) return out[0] = out[1] = out[2] = 0, true;
    const float k = ang / (2.0f * s);
    out[0] = (D[2][1] - D[1][2]) * k, out[1] = (D[0][2] - D[2][0]) * k, out[2] = (D[1][0] - D[0][1]) * k;
    return true;
}
// joint matrix a turned on by `turn * t` (world space, about its own position), position blended to b: guest words out
void turn_on(const uint32_t* pa, const uint32_t* pb, const float turn[3], float t, uint32_t* po) {
    const float ang = std::sqrt(turn[0] * turn[0] + turn[1] * turn[1] + turn[2] * turn[2]) * t;
    float R[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    if (ang > 1e-6f) {
        const float inv = t / ang, x = turn[0] * inv, y = turn[1] * inv, z = turn[2] * inv;
        const float c = std::cos(ang), s = std::sin(ang), C = 1 - c;
        const float r[3][3] = {{c + x * x * C, x * y * C - z * s, x * z * C + y * s},
                               {y * x * C + z * s, c + y * y * C, y * z * C - x * s},
                               {z * x * C - y * s, z * y * C + x * s, c + z * z * C}};
        std::memcpy(R, r, sizeof R);
    }
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            const float v = R[i][0] * wf(pa[j]) + R[i][1] * wf(pa[4 + j]) + R[i][2] * wf(pa[8 + j]);
            po[4 * i + j] = __builtin_bswap32(f32_as_u32(v));
        }
        const float a = wf(pa[4 * i + 3]), b = wf(pb[4 * i + 3]);
        po[4 * i + 3] = __builtin_bswap32(f32_as_u32(a + (b - a) * t));
    }
}
bool loop_spin_on() {
    static const bool on = [] {
        const char* e = getenv("WWHD_INTERP_LOOP_SPIN");
        return !(e && *e == '0');
    }();
    return on;
}
void swlight_draw(Cpu* c) {
    const uint32_t model = ld32(c->r[3] + 0x3B4);  // daObjSwlight::Act_c::m298 (the emblem's J3DModel)
    if (model) g_loopSpinModels[model] = g_record_passes;
    g_swlightDrawOrig(c);
}
uint32_t fw(float f) { return __builtin_bswap32(f32_as_u32(f)); }

// debug: WWHD_INTERP_MODEL_TRACE=n logs n draws of one model (the first with at least
// WWHD_INTERP_MODEL_TRACE_JOINTS joints, default 40): root joint translation as drawn
// _ALL=1 follows every eligible model; _START=n starts at logic step n. _FILE=path
// also writes CSV: step,t,decision,joint-block,joint-count,joint-index,12 matrix floats.
// _SPLOOSH=1 restricts it to the board markers (use _JOINTS=1).
void trace_model(const char* what, uint32_t jnt, uint32_t n, const uint32_t* w) {
    static int left = getenv("WWHD_INTERP_MODEL_TRACE") ? atoi(getenv("WWHD_INTERP_MODEL_TRACE")) : 0;
    static const uint32_t min_joints = getenv("WWHD_INTERP_MODEL_TRACE_JOINTS") ? atoi(getenv("WWHD_INTERP_MODEL_TRACE_JOINTS")) : 40;
    static const bool all = getenv("WWHD_INTERP_MODEL_TRACE_ALL") != nullptr;
    static const uint64_t start = getenv("WWHD_INTERP_MODEL_TRACE_START") ? strtoull(getenv("WWHD_INTERP_MODEL_TRACE_START"), nullptr, 10) : 0;
    static const bool sploosh = getenv("WWHD_INTERP_MODEL_TRACE_SPLOOSH") != nullptr;
    if (sploosh) {
        bool marker = false;
        if (g_sploosh_markers) for (const auto& m : *g_sploosh_markers)
            if (m.model && ld32(m.model + kMdlJoints) == jnt) { marker = true; break; }
        if (!marker) return;
    }
    static uint32_t which = 0;
    if (left <= 0 || g_logic_steps < start || n < min_joints || (!all && which && which != jnt)) return;
    which = jnt;
    left--;
    static FILE* matrices = [] {
        const char* path = getenv("WWHD_INTERP_MODEL_TRACE_FILE");
        return path ? fopen(path, "w") : nullptr;
    }();
    if (matrices) {
        for (uint32_t joint = 0; joint < n; ++joint) {
            fprintf(matrices, "%llu,%.6f,%s,%08X,%u,%u", (unsigned long long)g_logic_steps,
                    pass_t(), what, jnt, n, joint);
            for (int k = 0; k < 12; ++k) fprintf(matrices, ",%.9g", wf(w[joint * 12 + k]));
            fputc('\n', matrices);
        }
        fflush(matrices);
    }
    LOG("[interp] model %08X (%u joints, mtx %08X) step %llu t %.3f %-7s root %.2f %.2f %.2f", jnt, n, ld32(jnt + kJntMtx),
        (unsigned long long)g_logic_steps, pass_t(), what, wf(w[3]), wf(w[7]), wf(w[11]));
}

// rotation part of a 3x4 matrix (columns = scaled axes) to a unit quaternion; false if it is not a
// rotation times a positive scale per axis (shear, mirror, degenerate)
bool to_quat(const float* m, float* s, float* q) {
    float r[3][3];
    for (int j = 0; j < 3; j++) {
        s[j] = std::sqrt(m[j] * m[j] + m[4 + j] * m[4 + j] + m[8 + j] * m[8 + j]);
        if (s[j] < 1e-6f) return false;
        for (int i = 0; i < 3; i++) r[i][j] = m[4 * i + j] / s[j];
    }
    for (int a = 0; a < 3; a++)
        for (int b = a + 1; b < 3; b++)
            if (std::fabs(r[0][a] * r[0][b] + r[1][a] * r[1][b] + r[2][a] * r[2][b]) > 0.02f) return false;
    float det = r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) - r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) +
                r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);
    if (det < 0.9f) return false;
    float tr = r[0][0] + r[1][1] + r[2][2];
    if (tr > 0) {
        float k = 0.5f / std::sqrt(tr + 1.0f);
        q[0] = 0.25f / k; q[1] = (r[2][1] - r[1][2]) * k; q[2] = (r[0][2] - r[2][0]) * k; q[3] = (r[1][0] - r[0][1]) * k;
    } else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) {
        float k = 2.0f * std::sqrt(1.0f + r[0][0] - r[1][1] - r[2][2]);
        q[0] = (r[2][1] - r[1][2]) / k; q[1] = 0.25f * k; q[2] = (r[0][1] + r[1][0]) / k; q[3] = (r[0][2] + r[2][0]) / k;
    } else if (r[1][1] > r[2][2]) {
        float k = 2.0f * std::sqrt(1.0f + r[1][1] - r[0][0] - r[2][2]);
        q[0] = (r[0][2] - r[2][0]) / k; q[1] = (r[0][1] + r[1][0]) / k; q[2] = 0.25f * k; q[3] = (r[1][2] + r[2][1]) / k;
    } else {
        float k = 2.0f * std::sqrt(1.0f + r[2][2] - r[0][0] - r[1][1]);
        q[0] = (r[1][0] - r[0][1]) / k; q[1] = (r[0][2] + r[2][0]) / k; q[2] = (r[1][2] + r[2][1]) / k; q[3] = 0.25f * k;
    }
    return true;
}

// between two 3x4 matrices at t: translation and scale linear, rotation slerp (nlerp at 1/2 is
// exact, and keeps the original halfway arithmetic); anything that is not rotation x scale is
// blended element-wise
void blend_mtx(const float* a, const float* b, float* out, float t) {
    float sa[3], sb[3], qa[4], qb[4];
    for (int i = 0; i < 3; i++) out[4 * i + 3] = lerp_f(a[4 * i + 3], b[4 * i + 3], t);
    if (!to_quat(a, sa, qa) || !to_quat(b, sb, qb)) {
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) out[4 * i + j] = lerp_f(a[4 * i + j], b[4 * i + j], t);
        return;
    }
    float d = qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3];
    float sg = d < 0 ? -1.0f : 1.0f, q[4], n = 0;
    float wa, wb;
    pacing::slerp_weights(std::fabs(d), t, wa, wb);  // slerp the short way (|d|); nlerp at t = 1/2
    wb *= sg;
    for (int k = 0; k < 4; k++) { q[k] = wa * qa[k] + wb * qb[k]; n += q[k] * q[k]; }
    n = 1.0f / std::sqrt(n);
    float w = q[0] * n, x = q[1] * n, y = q[2] * n, z = q[3] * n;
    const float r[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)},
                           {2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)},
                           {2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)}};
    for (int j = 0; j < 3; j++) {
        float s = lerp_f(sa[j], sb[j], t);
        for (int i = 0; i < 3; i++) out[4 * i + j] = r[i][j] * s;
    }
}
}  // namespace
void blend_world_matrix(const float* a, const float* b, float* out, float t) { blend_mtx(a, b, out, t); }
#if WWHD_DECOMP
// true 60 (t60_draw.h): a model of a converted process, drawn with its joint matrices at the interpolated world's phase
// (its UBO update here and now on them, as for a blended model); false: not aligned, drawn as before
static bool t60_model(Cpu* c, uint32_t model, uint32_t jnt, uint32_t mtx, uint32_t n) {
    const uint32_t words = 12 * n;
    static std::vector<uint32_t> out;
    out.resize(words);
    if (!t60::draw::model(model, jnt, mtx, n, t60_world_time(), out.data())) return false;
    uint32_t* cur = (uint32_t*)ppc_ptr(mtx);
    if (memcmp(cur, out.data(), 4 * words) == 0) {  // (its newest step: drawn as it is)
        ::passlog::viewcalc(c), f_027F55FC_orig(c);
        return true;
    }
    const std::vector<uint32_t> saved(cur, cur + words);
    {
        std::lock_guard<std::mutex> lk(g_ubo_mu);
        g_ubo_done[model]++;
    }
    memcpy(cur, out.data(), 4 * words);
    ::passlog::viewcalc(c), f_027F55FC_orig(c);
    const uint32_t r3 = c->r[3];
    c->r[3] = model;
    f_027F5018_orig(c);
    c->r[3] = r3;
    memcpy(cur, saved.data(), 4 * words);
    return true;
}
#endif
}  // namespace interp

// The board assigns its pooled J3D hit/miss models by scanning cells at +0x598
// (021C4F34), so an earlier cell inserted by a shot shifts later assignments.
// Carry that cell identity into the matrix history. The board, cursor, ships and
// models whose assignment stayed the same retain normal camera/model blending.
extern "C" void f_021C4BB4_orig(Cpu* c);
extern "C" void hook_021C4BB4(Cpu* c) {
    using namespace interp;
    if (!enabled()) { f_021C4BB4_orig(c); return; }
    const uint32_t board = c->r[3];
    const auto cells = sploosh_marker_cells(static_cast<const uint8_t*>(ppc_ptr(board + 0x598)));
    SplooshMarkers markers{};
    for (unsigned i = 0; i < markers.size(); ++i)
        if (cells[i]) markers[i] = {ld32(board + 0x3BC + 4 * i), cells[i]};
    const auto* previous = g_sploosh_markers;
    g_sploosh_markers = &markers;
    f_021C4BB4_orig(c);
    g_sploosh_markers = previous;
}

namespace {
// VR (vr_game.h frame_correct): the matrices a pass draws for Link's arms, hands and what he holds, at the
// controllers this frame. When it
// changes them they are drawn as the blended ones are: written in, viewCalc and the UBO update now, then put back
bool draw_turned(Cpu* c, uint32_t model, uint32_t mtx, uint32_t n, const uint32_t* drawn, float t) {
#ifdef WWHD_VR
    std::vector<uint32_t> w(drawn, drawn + 12 * n);
    if (!vr::game::frame_correct(model, n, w.data(), t)) return false;
    const uint32_t* cur = (const uint32_t*)ppc_ptr(mtx);
    std::vector<uint32_t> saved(cur, cur + 12 * n);
    {
        std::lock_guard<std::mutex> lk(interp::g_ubo_mu);
        interp::g_ubo_done[model]++;
    }
    memcpy(ppc_ptr(mtx), w.data(), 4 * 12 * n);
    f_027F55FC_orig(c);
    const uint32_t r3 = c->r[3];
    c->r[3] = model;
    f_027F5018_orig(c);
    c->r[3] = r3;
    memcpy(ppc_ptr(mtx), saved.data(), 4 * 12 * n);
    return true;
#else
    (void)c, (void)model, (void)mtx, (void)n, (void)drawn, (void)t;
    return false;
#endif
}
}  // namespace

// Model particles (pot shards, rock and barrel debris: dPa_modelEmitterDraw 025A4204) take a model from
// a pool for each particle on every draw and place it from the particle, which is already drawn
// blended (interp_fx.cpp). Blending those models again would mix two particles' matrices (the pool
// hands its models out in particle order, which changes as particles are born and die) and blend a
// blended value a second time: they are drawn as placed. debug: WWHD_INTERP_PTCL_MODELS=1 blends them
namespace interp { bool g_ptcl_model_draw = false; }
extern "C" void f_025A4204_orig(Cpu* c);
extern "C" void hook_025A4204(Cpu* c) {
    static const bool blend = getenv("WWHD_INTERP_PTCL_MODELS") && atoi(getenv("WWHD_INTERP_PTCL_MODELS"));
    if (blend) { f_025A4204_orig(c); return; }
    const bool saved = interp::g_ptcl_model_draw;
    interp::g_ptcl_model_draw = true;
    f_025A4204_orig(c);
    interp::g_ptcl_model_draw = saved;
}
#ifdef WWHD_DECOMP_FAST
#include "cheapib/cheapib_models.h"  // cheapib stage 1: replayed passes re-run the logic pass's viewCalcs
#endif
// J3DModel::viewCalc(J3DModel*)
extern "C" void hook_027F55FC(Cpu* c) {
    using namespace interp;
    static const bool off = getenv("WWHD_INTERP_MODELS") && !atoi(getenv("WWHD_INTERP_MODELS"));  // debug
    if (!enabled() || off || g_ptcl_model_draw || (!g_hold && !g_record_logic && g_exact_step)) {
        // (an exact frame: Link's arms still at the controllers this frame, frame_correct; with interpolation off
        // the job thread's UBO update would draw the exact matrices again, so not then)
        // (VR, 2026-11-12: with interpolation off too, a steady 30 fps (Steady 30, a Quest's default): the body hiding,
        // the head and the arms at the controllers are all frame_correct's, and a headset run at 30 fps showed Link's
        // body; every run of the day that stayed at 30 fps had it shown, every one that reached 45 or 90 hid it. The
        // UBO update that would undo it is skipped for the model as with interpolation on: hook_027F5018)
#ifdef WWHD_VR
        // (WWHD_VR_BODY30=0: not at 30 fps, as before, for comparison)
        static const bool vrCorrect = [] { const char* e = getenv("WWHD_VR_BODY30"); return !(e && *e == '0'); }();
#else
        const bool vrCorrect = false;
#endif
        if ((enabled() || vrCorrect) && !off) {
            const uint32_t m = c->r[3], j = ld32(m + kMdlJoints);
            const uint32_t x = j ? ld32(j + kJntMtx) : 0, cnt = j ? ld16(j + kJntNum) : 0;
            if (x && cnt && cnt <= kMaxJoints && draw_turned(c, m, x, cnt, (const uint32_t*)ppc_ptr(x), 1.0f)) return;
        }
        passlog::viewcalc(c), f_027F55FC_orig(c);
        return;
    }
    CHEAPIB_MODELS(note(c));
    const bool record = record_pass();
    uint32_t model = c->r[3];
    const uint8_t marker_cell = sploosh_marker_cell(g_sploosh_markers, model);
    uint32_t jnt = ld32(model + kMdlJoints);
    uint32_t mtx = jnt ? ld32(jnt + kJntMtx) : 0;
    uint32_t n = jnt ? ld16(jnt + kJntNum) : 0;
    if (!mtx || n == 0 || n > kMaxJoints) {
        passlog::viewcalc(c), f_027F55FC_orig(c);
        return;
    }
#if WWHD_DECOMP
    if (t60::draw::follow_exact()) {  // (true 60, the Z-target arrow: placed at its converted target's W: drawn as placed)
        passlog::viewcalc(c), f_027F55FC_orig(c);
        return;
    }
    if (t60_model(c, model, jnt, mtx, n)) return;  // (true 60: a converted process's model)
    if (t60::draw::sky_placed()) {  // (the sky dome, placed at the drawn eye: drawn as placed)
        passlog::viewcalc(c), f_027F55FC_orig(c);
        return;
    }
#endif
    const uint32_t words = 12 * n;
    const uint32_t* cur = (const uint32_t*)ppc_ptr(mtx);  // guest (big-endian) words
    // 40 fps blended record pass: this step is recorded (stamped for the next pass) and drawn blended
    // from the record it replaces
    const bool blendRecord = record_blended();
    const uint64_t stamp = record_stamp();
    if (blendRecord) {
        auto old = g_models.find(jnt);
        if (old != g_models.end() && old->second.pass != stamp) g_models_before[jnt] = old->second;
    }
    if (record || blendRecord) {  // exact step: remember it for the next step's blended frames
        ModelPrev& p = g_models[jnt];
        // joints hidden and not written since the last record pass: drawn at the next step instead of
        // blended from here (interp_joints.h; a model drawn twice in a pass keeps its first decision)
        if (p.pass != stamp || p.stale.size() != n) {
            const bool before = p.pass + 1 == stamp && p.mtx == mtx && p.w.size() == words;
            const uint32_t data = ld32(model + 0xAC);
            const bool layout = data && ld32(data + 4) == n && ld32(data + 8);
            p.stale.assign(n, 0);
            for (uint32_t j = 0; layout && j < n; j++)
                p.stale[j] = joints::stale(joint_hidden(data, j), cur + 12 * j, before ? p.w.data() + 12 * j : nullptr);
        }
        // debug: WWHD_INTERP_MULTIDRAW=n logs n models whose joint block is drawn again on the same
        // record pass with other matrices (one model placed several times per pass: only the last
        // placement is recorded, so the next step's first placement would blend from another one)
        static int multidraw = getenv("WWHD_INTERP_MULTIDRAW") ? atoi(getenv("WWHD_INTERP_MULTIDRAW")) : 0;
        if (multidraw > 0 && p.pass == stamp && p.w.size() == words && memcmp(p.w.data(), cur, 4 * words) != 0) {
            multidraw--;
            const float dx = wf(p.w[3]) - wf(cur[3]), dy = wf(p.w[7]) - wf(cur[7]), dz = wf(p.w[11]) - wf(cur[11]);
            LOG("[interp] step %llu: model %08X (joints %08X, %u) drawn again on the record pass, root %.1f away (vtable caller %08X)",
                (unsigned long long)g_logic_steps, model, jnt, n, std::sqrt(dx * dx + dy * dy + dz * dz), c->lr);
        }
        // (loop_spin_model) a looping spin's turn from the step before, per joint, for the next step's blends: every
        // joint of a named emblem, and on any model the joints that turned in place (their position the same: the
        // giant sun heads too, 2026-12-02, whatever their actor)
        if (loop_spin_on() && p.pass != stamp) {
            const bool prevStep = p.pass + 1 == stamp && p.mtx == mtx && p.w.size() == words;
            const bool named = loop_spin_model(model);
            bool any = false;
            for (uint32_t j = 0; prevStep && j < n; j++) {
                const uint32_t* a = p.w.data() + 12 * j;
                const uint32_t* b = cur + 12 * j;
                if (!named) {
                    if (!std::memcmp(a, b, 48)) continue;
                    const float dx = wf(a[3]) - wf(b[3]), dy = wf(a[7]) - wf(b[7]), dz = wf(a[11]) - wf(b[11]);
                    if (!(dx * dx + dy * dy + dz * dz < 0.01f * 0.01f)) continue;  // (moved: not a spin in place)
                }
                float r[3];
                if (!joint_turn(a, b, r) || !(r[0] * r[0] + r[1] * r[1] + r[2] * r[2] > 0.0087f * 0.0087f)) continue;
                if (!any) p.turn.assign(3 * n, 0.0f), any = true;
                std::memcpy(&p.turn[3 * j], r, sizeof r);
            }
            if (!any) p.turn.clear();
        }
        p.marker_cell = marker_cell;
        p.mtx = mtx;
        p.pass = stamp;
        p.w.assign(cur, cur + words);
        if (!blendRecord) {
            trace_model("exact", jnt, n, cur);
            if (!draw_turned(c, model, mtx, n, cur, 1.0f)) passlog::viewcalc(c), f_027F55FC_orig(c);
            return;
        }
    }
    // logic pass or blended hold pass: between the step drawn last and the new one, at pass_t()
    auto& from = blendRecord ? g_models_before : g_models;
    auto it = from.find(jnt);
    if (it == from.end() || it->second.mtx != mtx || it->second.w.size() != words ||
        it->second.pass + 1 < g_record_passes) {  // new model, or not drawn on the last record pass
        g_mstats.fresh++;
        trace_model("new", jnt, n, cur);
        if (!draw_turned(c, model, mtx, n, cur, 1.0f)) passlog::viewcalc(c), f_027F55FC_orig(c);
        return;
    }
    if (it->second.marker_cell != marker_cell) {  // a pooled marker now represents another cell
        g_mstats.fresh++;
        trace_model("reassigned", jnt, n, cur);
        passlog::viewcalc(c), f_027F55FC_orig(c);
        return;
    }
    const std::vector<uint32_t>& prev = it->second.w;
    if (memcmp(prev.data(), cur, 4 * words) == 0) {  // not moving
        trace_model("still", jnt, n, cur);
        if (!draw_turned(c, model, mtx, n, cur, 1.0f)) passlog::viewcalc(c), f_027F55FC_orig(c);
        return;
    }
    static const float kCut = getenv("WWHD_INTERP_MODEL_CUT") ? (float)atof(getenv("WWHD_INTERP_MODEL_CUT")) : 400.0f;
    const float t = pass_t();
    std::vector<uint32_t> saved(cur, cur + words);
    std::vector<uint32_t> mid(words);
    const auto r = joints::blend(prev.data(), saved.data(), it->second.stale.size() == n ? it->second.stale.data() : nullptr, n,
                                 kCut, t, mid.data(), blend_mtx);
    // debug: WWHD_INTERP_JOINT_TRACE=1 logs (on the logic pass) the hidden joints drawn at the current
    // step and the joint that made a model's cut
    static const bool joint_trace = getenv("WWHD_INTERP_JOINT_TRACE") != nullptr;
    if (r.cut) {  // teleport (or NaN): show the new step
        if (joint_trace && !g_hold) {
            const uint32_t* a = prev.data() + 12 * r.cut_joint;
            const uint32_t* b = saved.data() + 12 * r.cut_joint;
            LOG("[interp] step %llu: model %08X (%u joints) cut by joint %u: %.1f %.1f %.1f -> %.1f %.1f %.1f",
                (unsigned long long)g_logic_steps, model, n, r.cut_joint, wf(a[3]), wf(a[7]), wf(a[11]), wf(b[3]), wf(b[7]), wf(b[11]));
        }
        g_mstats.cut++;
        trace_model("cut", jnt, n, cur);
        if (!draw_turned(c, model, mtx, n, cur, 1.0f)) passlog::viewcalc(c), f_027F55FC_orig(c);
        return;
    }
    // (loop_spin_model) a joint whose turn reverses, larger than its last step's: the spin's loop, turned on forward
    if (loop_spin_on() && it->second.turn.size() == 3 * n) {
        ++g_spin.steps;
        for (uint32_t j = 0; j < n; j++) {
            const float* r0 = &it->second.turn[3 * j];
            if (r0[0] == 0 && r0[1] == 0 && r0[2] == 0) continue;
            float r1[3];
            if (!joint_turn(prev.data() + 12 * j, saved.data() + 12 * j, r1)) continue;
            const float a0 = std::sqrt(r0[0] * r0[0] + r0[1] * r0[1] + r0[2] * r0[2]);
            const float a1 = std::sqrt(r1[0] * r1[0] + r1[1] * r1[1] + r1[2] * r1[2]);
            g_spin.maxDeg = std::max(g_spin.maxDeg, a0 * 57.29578f);
            if (a0 > 0.0087f && r0[0] * r1[0] + r0[1] * r1[1] + r0[2] * r1[2] < 0 && a1 > 1.5f * a0 && a1 > 0.1396f) {  // (8 degrees: a snap back, not a sway's turn)
                turn_on(prev.data() + 12 * j, saved.data() + 12 * j, r0, t, mid.data() + 12 * j);
                if (!g_hold) {
                    static int logged = 0;
                    if (logged++ < 10)
                        LOG("[interp] a spin's loop (model %08X joint %u%s): %.1f degrees back after %.1f a step: "
                            "turned on forward, not blended back (WWHD_INTERP_LOOP_SPIN=0: blended)",
                            model, j, loop_spin_model(model) ? ", a sun emblem" : "", a1 * 57.29578f, a0 * 57.29578f);
                    ++g_spin.resets;
                }
            }
        }
    }
    g_mstats.blended++;
    g_mstats.shown += r.shown;
    // (WWHD_INTERP_JOINT_TRACE: how far the blend from their stale matrix would have moved them)
    if (joint_trace && r.shown && !g_hold)
        for (uint32_t j = 0; j < n; j++) {
            const uint32_t* a = prev.data() + 12 * j;
            const uint32_t* b = saved.data() + 12 * j;
            if (!it->second.stale[j] || memcmp(a, b, 48) == 0) continue;
            const float dx = wf(a[3]) - wf(b[3]), dy = wf(a[7]) - wf(b[7]), dz = wf(a[11]) - wf(b[11]);
            LOG("[interp] step %llu: model %08X joint %u hidden on the last step, shown at %.1f %.1f %.1f (was %.1f away)",
                (unsigned long long)g_logic_steps, model, j, wf(b[3]), wf(b[7]), wf(b[11]), std::sqrt(dx * dx + dy * dy + dz * dz));
        }
    trace_model("blended", jnt, n, mid.data());
#ifdef WWHD_VR
    vr::game::frame_correct(model, n, mid.data(), t);  // (Link's arms at the controllers this frame: frame_correct)
#endif
    {
        std::lock_guard<std::mutex> lk(g_ubo_mu);
        g_ubo_done[model]++;  // (before viewCalc queues the model for the job)
    }
    memcpy(ppc_ptr(mtx), mid.data(), 4 * words);
    passlog::viewcalc(c), f_027F55FC_orig(c);
    const uint32_t r3 = c->r[3];
    c->r[3] = model;
#ifdef WWHD_DECOMP_FAST
    interp::cheapib_models::ubo_update(c);  // (cheapib's patch: the matrices only, cheapib_models.h)
#else
    f_027F5018_orig(c);  // the model's UBO update, here and now on the blended matrices
#endif
    c->r[3] = r3;
    memcpy(ppc_ptr(mtx), saved.data(), 4 * words);
}

// J3DModel UBO update (027F5018), run by the "update_ubo" job thread while the main thread is
// still drawing: copies the world matrices into the model's uniform buffers. A model blended by
// the viewCalc hook had its update there already (on the blended matrices): skipped here.
extern "C" void hook_027F5018(Cpu* c) {
    using namespace interp;
    const uint32_t model = c->r[3];
#ifdef WWHD_VR
    // (diagnostics, docs/VR_HANDS_LAYER_PLAN.md: "[vr body] (10 s)") Link's body's UBO updates: skipped (the hidden body
    // drawn ahead by draw_turned stands) or run (drawn again from his unhidden joints: the body shows)
    static uint64_t bodySkipped = 0, bodyRun = 0;
    static auto bodySince = std::chrono::steady_clock::now();
    const bool isBody = model && model == vr::game::link_body_model();
#endif
    {
        std::lock_guard<std::mutex> lk(g_ubo_mu);
#ifndef WWHD_VR
        if (!enabled()) g_ubo_done.clear();  // switched off since viewCalc
#else
        // (VR: draw_turned also runs with interpolation off, and each of its UBO updates done ahead is matched by this
        // one being skipped. A model whose skipped update never came, a count left over, is not skipped twice)
        if (g_ubo_done.size() > 256) g_ubo_done.clear();
#endif
        auto it = g_ubo_done.find(model);
        if (it != g_ubo_done.end()) {
            if (--it->second == 0) g_ubo_done.erase(it);
#ifdef WWHD_VR
            if (isBody) ++bodySkipped;
#endif
            return;
        }
    }
#ifdef WWHD_VR
    if (isBody) ++bodyRun;
    if (const auto now = std::chrono::steady_clock::now(); now - bodySince >= std::chrono::seconds(10)) {
        if (bodySkipped || bodyRun)
            LOG("[vr body] (10 s): Link's body's UBO updates %llu skipped (hidden kept), %llu run (drawn again unhidden)",
                (unsigned long long)bodySkipped, (unsigned long long)bodyRun);
        bodySkipped = bodyRun = 0;
        bodySince = now;
    }
#endif
    f_027F5018_orig(c);
}

// Per-frame function (0203593C): WWHD's own per-frame systems (HD menus, system UI, lighting setup)
// around the loop body. On hold passes the whole frame is held back and only redrawn, so these
// systems stay in step with the game logic at 30 steps per second.
namespace interp {
void fx_pass_start();          // interp_fx.cpp: puts back the values drawn blended
void kankyo_pass_start();      // interp_kankyo.cpp: puts back the environment state the last hold pass's draw wrote
void fx_anm_settle(Cpu* c);    // interp_fx.cpp: material animations exact again before a logic pass
void fx_hold_blend(float t);   // interp_fx.cpp: blended hold pass: logic-time effect blends at t
void fx_hold_blend_deferred(float t);  // interp_fx.cpp: the same when the play scene's draw starts (true 60 steps)
void fx_ss_reset();
void nodraw_reset();          // fopAc_Draw hook: the step's one-shot no-draw requests
void reticle_reset();
// a save state was loaded: nothing may blend across the jump
void ss_reset() {
    mods::moon_jump_reset();
    mods::jump_reset();
    mods::walk_doors_reset();
    countdown::reset();
    for (auto& p : g_prev) p = Prev{};
    g_models.clear();
    {
        std::lock_guard<std::mutex> lk(g_ubo_mu);
        g_ubo_done.clear();
    }
    g_record_passes += 8;  // step-stamped histories (models, effects) no longer match
    g_hold_next = false;
    g_phase = 0;
    g_step_n = 1;
    fx_ss_reset();
    nodraw_reset();
    reticle_reset();
    game_hooks::ss_reset();
}
// Paced interpolation (WWHD_INTERP_PACED=1, the default on Android, Windows on ARM64 and at 120/240
// fps): an in-between pass is drawn only when it fits before the next logic step is due (33.3 ms
// after the last one, measured with the passes' recent durations); otherwise the rest of the step's
// in-between passes are dropped and the next step waits for its time. The game then always advances
// 30 steps a second, and the picture gets 60/120/240 frames a second where the device draws (and
// the display shows) them fast enough and fewer where it does not. Without pacing, every logic step
// is followed by all its in-between passes, and a device that draws fewer frames a second runs the
// whole game slower than real time (at 120/240 fps on a 60 Hz display with vsync: half or a quarter
// of the speed), which is why pacing is on by default there.
// At 120/240 fps the logic pass also plans how many in-between frames the step gets (as many as
// fit at the recent pass duration, at least one) and spaces them evenly over the step
// (t = k/(n+1)): a 60 Hz display then gets clean 60 fps blending instead of uneven frames and a
// dropped exact frame every step. A step whose passes all fit gets the full N (t = k/(N+1)).
// The settings overlay switches it ("Keep game speed", saved with the graphics options, one value
// for 60 fps and one for 120/240 fps); the variable sets both at start and wins over the saved
// values.
static const char* const g_env_paced = getenv("WWHD_INTERP_PACED");
// Windows on ARM64 (Snapdragon X) draws 60 fps only where the Adreno driver's per-draw CPU cost
// allows: unpaced, the Outset save-state benchmark ran 16 logic steps a second (half speed, and the
// audio, which follows the game's speed, crackled)
static std::atomic<bool> g_paced{[] {
#if defined(__ANDROID__) || (defined(_WIN32) && (defined(_M_ARM64) || defined(__aarch64__)))
    return !g_env_paced || atoi(g_env_paced) != 0;
#else
    return g_env_paced && atoi(g_env_paced) != 0;
#endif
}()};
static std::atomic<bool> g_paced_hi{!g_env_paced || atoi(g_env_paced) != 0};  // 120/240 fps
static std::atomic<bool>& paced_flag(int f) { return f > 60 ? g_paced_hi : g_paced; }
// (true 60, decomp build: Keep game speed works too. Its in-between passes are logic steps, so they are paced per 30 Hz
// frame: all of a frame's steps or none, after_pass t60_pacing)
static bool paced() { return paced_flag(fps()).load(std::memory_order_relaxed); }
bool paced_interpolation() { return paced(); }  // at the current frame rate
// the step schedule of paced interpolation is in use (gx2_core.cpp step slots): Keep game speed on
// at the current rate and frame interpolation on
bool paced_step_schedule() { return paced() && interp_on(); }
bool paced_interpolation_at(int f) { return paced_flag(f).load(std::memory_order_relaxed); }
// Where each value came from, for the log (players' logs show which one they play with): the
// platform's default, WWHD_INTERP_PACED, the saved setting or a change in the settings overlay.
enum PacedSource : int { kPacedDefault, kPacedEnv, kPacedSaved, kPacedChanged };
static std::atomic<int> g_paced_src{g_env_paced ? kPacedEnv : kPacedDefault}, g_paced_hi_src{g_env_paced ? kPacedEnv : kPacedDefault};
static std::atomic<int>& paced_src(int f) { return f > 60 ? g_paced_hi_src : g_paced_src; }
static const char* paced_src_name(int src) {
    switch (src) {
    case kPacedEnv: return "WWHD_INTERP_PACED";
    case kPacedSaved: return "saved setting";
    case kPacedChanged: return "changed in the settings";
    default: return "default on this platform";
    }
}
static std::atomic<bool> g_paced_start_logged{false};
// the start values, once (the first frame, after the hosts loaded the saved settings)
static void log_paced_start() {
    if (g_paced_start_logged.exchange(true)) return;
    LOG("[interp] keep game speed at 60 fps %s (%s), at 90/120/240 fps %s (%s)", g_paced.load() ? "on" : "off",
        paced_src_name(g_paced_src.load()), g_paced_hi.load() ? "on" : "off", paced_src_name(g_paced_hi_src.load()));
}
static void set_paced(int f, bool on, int src) {
    const bool changed = paced_flag(f).exchange(on) != on;
    paced_src(f) = src;
    // a saved value that equals the default is logged with the start values; any other change now
    if (changed || (src != kPacedSaved && g_paced_start_logged.load()))
        LOG("[interp] keep game speed at %s %s (%s)", f > 60 ? "90/120/240 fps" : "60 fps", on ? "on" : "off", paced_src_name(src));
}
void set_paced_interpolation_at(int f, bool on) { set_paced(f, on, kPacedChanged); }
void load_paced_interpolation_at(int f, bool on) { set_paced(f, on, kPacedSaved); }
void set_paced_interpolation(bool on) { set_paced_interpolation_at(fps(), on); }
// share of in-between frames drawn over the last 60 steps (performance overlay), -1 before any
static std::atomic<float> g_paced_share{-1};
float paced_drawn_share() { return paced() && interp_on() ? g_paced_share.load(std::memory_order_relaxed) : -1; }
// The decision is taken at the end of each pass, before the frame's controller read: that read
// repeats the previous sample when an in-between pass follows (repeat_input), so deciding later
// left every read a repeat while all in-between passes were dropped (the controller stopped).
using pace_clock = std::chrono::steady_clock;
static pace_clock::time_point g_last_logic{}, g_last_entry{};
// recent durations of logic passes and of hold passes (they differ: a hold pass only draws); a
// pass's duration includes its wait for the (virtual) vsync, so it is never below one tick
static pace_clock::duration g_slept{}, g_logic_avg = std::chrono::milliseconds(16), g_hold_avg = std::chrono::milliseconds(16);
static pace_clock::time_point g_last_hold{};  // the last hold pass drawn (probe after a long pause)
static bool g_probe = false;  // this hold pass re-measures their cost after a long pause
static pace_clock::time_point g_probe_retry{};  // another probe then (the last one met a hitch)
constexpr auto kProbeAfter = std::chrono::seconds(10), kProbeRetry = std::chrono::seconds(1);
// one tick of the virtual vsync at the drawn rate (59.94 Hz x frames per step / 2; 40 fps: 25.03 ms)
// (90 fps: in the VR fork a third of a step, 11.12 ms, on the fork's twelfth-tick grid (vsync_granule_ticks), where
// upstream flips 90 fps on the 120 fps tick, 8.34 ms: the frames land on an even 11.1 ms grid, as a 90/180 Hz or VRR
// screen and a 90 Hz headset show them; frame_interval_ns spaces them on screen)
static pace_clock::duration vsync_tick() {
    return std::chrono::nanoseconds(fractional() || fps_variable() ? frame_ns()
                                                                   : gx2::vsync_period_ns() * 2 / std::max(2, frames_per_step()));
}
// (the hold-pass estimate after a pass of the previous kind: logic or hold)
static bool g_pass_was_hold = false;
static bool g_wait_step = false;  // the next logic pass waits for its time
// 60 fps: the step before the next logic pass dropped its in-between frame, and the next logic pass
// starts at once on the step slots (pacing::wait_after_drop; without a slot it waits as before)
static bool g_drop_lead = false;
static uint64_t g_paced_possible = 0, g_paced_holds = 0, g_paced_steps = 0, g_paced_planned = 0;
// a logic step: two vsyncs of the 59.94 Hz grid (the game's swap interval; 29.97 steps a second, as
// on the console). (It was 33.333 ms, which drifted against the grid's 33.367 ms: issue #164.) In VR the grid is on
// the headset's clock (gx2::lock_vsync_to_display): 33.333 ms at 90 Hz
static std::chrono::nanoseconds paced_step() { return std::chrono::nanoseconds(2 * gx2::vsync_period_ns()); }

// The display-time blend (VR; docs/FRAME_INTERPOLATION_IMPLEMENTATION.md, change 1; asked for, 2026-11-12, after PC VR
// players found interpolation off smoother). The pacer gives each pass a planned fraction (pass_fraction: 1/3, 2/3, 1 at
// 90 fps), right only while every frame reaches the headset on its planned refresh. One that misses is shown a refresh
// late with the world where it should have been a refresh earlier, and the frames after it carry the lag: the world
// moves unevenly while the head (reprojected) stays smooth, the jitter players reported. Here a pass's fraction comes
// from when its frame will be shown: its predicted display time (the camera's own, vr::game::frame_display_time)
// against a timeline of the display times at which each logic step is drawn exactly. The timeline advances one logic
// step (paced_step) a step and follows the frames' own estimates slowly (kFollow a pass), so a steady offset, a
// runtime's latency, never shows; a sudden lateness does, and the late frame shows the world where it belongs when it
// is shown. Clamped to [0, 1] (between the two steps blended: never extrapolated); applied only when the frame is at
// least half a frame off its plan (small noise in the predicted times changes nothing); the record pass and an exact
// step stay exact (the next step blends from what the record pass draws). Once a pass (all its blends see one
// fraction). Off by default (below); WWHD_VR_DISPLAY_BLEND=1 turns it on
static float display_blend(float planned) {
#ifdef WWHD_VR
    // (off by default since its first headset run, 2026-11-12: "fps seems worse". The predicted display time it reads
    // jumps by a frame whenever the number of swaps queued changes, which the head pose's reprojection hides but the
    // world does not: 10-20 % of the in-between frames were moved by up to two frames that were not late.
    // WWHD_VR_DISPLAY_BLEND=1 turns it on, for testing)
    static const bool off = [] { const char* e = getenv("WWHD_VR_DISPLAY_BLEND"); return !(e && *e == '1'); }();
    if (off || planned >= 1.0f || record_pass() || g_exact_step) return planned;
    static uint64_t cachedPass = ~0ull;
    static float cachedPlanned = -1, cachedT = 0;
    if (cachedPass == g_passes && cachedPlanned == planned) return cachedT;
    cachedPass = g_passes;
    cachedPlanned = planned;
    cachedT = planned;
    int64_t display = 0, period = 0;
    if (!::vr::game::frame_display_time(display, period)) return planned;
    const int64_t step = int64_t(paced_step().count());
    if (step <= 0) return planned;
    // the timeline: the display time at which the step blended from (the one before the current) is drawn exactly
    static int64_t exactBefore = 0;
    static uint64_t timelineStep = 0;
    static bool seeded = false;
    const uint64_t now = logic_steps();
    const int64_t estimate = display - int64_t(double(planned) * double(step));
    if (seeded && now != timelineStep) exactBefore += int64_t(now - timelineStep) * step;
    timelineStep = now;
    const int64_t err = estimate - exactBefore;
    // (a jump of more than two steps: a pause, a load, the session's start: taken at once)
    if (!seeded || err > 2 * step || err < -2 * step) {
        exactBefore = estimate;
        seeded = true;
        return planned;
    }
    constexpr double kFollow = 0.05;  // the share of the frames' own estimate the timeline takes each pass
    exactBefore += int64_t(double(err) * kFollow);
    const float t = std::clamp(float(double(display - exactBefore) / double(step)), 0.0f, 1.0f);
    const int fps = std::max(1, output_fps());
    const float halfFrame = float(0.5 * 1e9 / double(fps) / double(step));
    static uint64_t corrected = 0, passes = 0;
    static float worst = 0;
    static uint64_t loggedAt = 0;
    ++passes;
    if (std::fabs(t - planned) >= halfFrame) {
        cachedT = t;
        ++corrected;
        worst = std::max(worst, std::fabs(t - planned));
    }
    if (now >= loggedAt + 300) {  // (10 s)
        if (corrected)
            LOG("[interp] display-time blend (10 s): %llu of %llu in-between frames drawn at their display time, not "
                "their plan (at most %.2f of a step off)", (unsigned long long)corrected, (unsigned long long)passes,
                double(worst));
        loggedAt = now;
        corrected = passes = 0;
        worst = 0;
    }
    return cachedT;
#else
    return planned;
#endif
}
// the passes of a step wait for the grid's vsyncs and together take the whole step: 2 ms of slack
static std::chrono::nanoseconds paced_budget() { return paced_step() + std::chrono::milliseconds(2); }
// Even frame delivery (interp_pacing.h EvenSchedule): the renderer holds a frame that is ready
// early until one frame interval after the previous one. On by default on Android (phones whose
// game thread is the bottleneck: logic and in-between passes of different lengths showed a third of
// the 60 fps frames for 1 or 3 refreshes of a 120 Hz screen); off elsewhere until measured there.
// WWHD_INTERP_EVEN_PACING=0/1 wins. The interval of the frame being swapped: the step's length over
// its planned frames (60 fps: 16.68 ms; paced 120/240 fps: over the frames this step
// plans); 0 (frames go out as they come) at 30 fps.
#ifdef __ANDROID__
constexpr bool kEvenPacingDefault = true;
#else
constexpr bool kEvenPacingDefault = false;
#endif
static const char* const g_env_even = getenv("WWHD_INTERP_EVEN_PACING");
#ifdef WWHD_VK_SMOOTH
static const bool g_even_pacing = g_env_even ? atoi(g_env_even) != 0 : kEvenPacingDefault || gfxvk::smooth_defaults::even_pacing();  // (gfx/vulkan/smooth_defaults.h)
#else
static const bool g_even_pacing = g_env_even ? atoi(g_env_even) != 0 : kEvenPacingDefault;
#endif
bool even_pacing() { return g_even_pacing; }
// 90 fps flips its frames on the 120 fps virtual vsync (8.3, 8.3 and 16.7 ms apart): it is evenly paced on every
// platform (11.1 ms apart where presented), unless WWHD_INTERP_EVEN_PACING=0 turns even pacing off
// (VR fork) a headset paces its own frames: there even pacing stays g_even_pacing alone, as before upstream's 90 fps
static bool even_pacing_now() {
    return g_even_pacing || (!g_env_even && !g_vr_hz.load(std::memory_order_relaxed) && fps90());
}
int64_t frame_interval_ns() {
    static bool logged = false, logged90 = false;
    if (!logged) {
        logged = true;
        LOG("[interp] even frame pacing %s (%s): %s", g_even_pacing ? "on" : "off",
            g_env_even ? "WWHD_INTERP_EVEN_PACING" : "default on this platform",
            g_even_pacing ? "a frame ready early waits for its slot before it is presented" : "frames are presented when ready");
    }
    if (!g_even_pacing && !logged90 && even_pacing_now()) {
        logged90 = true;
        LOG("[interp] even frame pacing on for 90 fps: its frames are presented 11.1 ms apart");
    }
    if (!even_pacing_now()) return 0;
    if (!enabled() || frames_per_step() < 2) return 0;
    if (fractional() || fps_variable()) return frame_ns();  // every frame 1.5 (45 fps: 1 1/3) vsyncs apart, whatever the step's frames
    return int64_t(paced_step().count()) / (std::max(1, g_step_n) + 1);
}
// debug: WWHD_TRACE_STEPS=file writes a line per paced logic pass at 120/240 fps: its start (steady
// clock, ms), the step start before and after it (W waited for it, K kept the schedule, N started a
// new one), and the recent logic and hold pass durations; and a line per skip to the record pass
// (the phase it followed) and per dropped rest of a step (D). With WWHD_TRACE_FLIPS (gx2_core.cpp).
static void trace_step(pace_clock::time_point now, pace_clock::time_point before, char how) {
    static FILE* out = getenv("WWHD_TRACE_STEPS") ? fopen(getenv("WWHD_TRACE_STEPS"), "w") : nullptr;
    if (!out) return;
    const auto ms = [](pace_clock::time_point t) { return std::chrono::duration<double, std::milli>(t.time_since_epoch()).count(); };
    fprintf(out, "%.3f %.3f %.3f %c %.3f %.3f\n", ms(now), ms(before), ms(g_last_logic), how, std::chrono::duration<double, std::milli>(g_logic_avg).count(),
            std::chrono::duration<double, std::milli>(g_hold_avg).count());
}
// start of every pass: the last pass's own duration, and the wait before a logic pass that follows
// a dropped in-between pass (and at 120/240 fps before every logic pass that comes early)
static bool g_previous_record = false;  // the pass before this one was a record pass (or a record logic pass)
static bool g_resume_step = false;
static void restart_fast_forward_pacing(bool active) {
    g_wait_step = g_drop_lead = g_previous_record = g_pass_was_hold = false;
    g_last_entry = g_last_logic = {};
    g_slept = {};
    // The old estimates include waits at the previous rate and may suppress
    // the first resumed step's in-between frames. Measure the new mode afresh.
    g_logic_avg = g_hold_avg = vsync_tick();
    g_last_hold = pace_clock::now();
    g_probe = false;
    g_probe_retry = {};
    g_resume_step = !active && interp_on();
    gx2::drop_step_slot();
}
// (diagnostics, 2026-12-06, the 90 fps investigation) the game thread's own CPU time in each pass beside its length:
// a window with the passes twice as long (logic 15.8 ms, in-between 8.4) had the same CPU samples of the game thread as
// the good ones, so it waited or was pushed off its core rather than doing more. Thread CPU time per pass, and the
// involuntary context switches (another thread took its core) and voluntary ones (it waited) per pass, with the
// "[interp] target" line
static double g_cpu_logic_ms = 0, g_cpu_hold_ms = 0, g_wall_logic_ms = 0, g_wall_hold_ms = 0;
static uint64_t g_cpu_logic_n = 0, g_cpu_hold_n = 0, g_ivcsw = 0, g_vcsw = 0;
static double thread_cpu_ms() {
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return double(ts.tv_sec) * 1e3 + double(ts.tv_nsec) * 1e-6;
}
static void thread_switches(uint64_t& inv, uint64_t& vol, uint64_t* minflt = nullptr, uint64_t* majflt = nullptr) {
#ifdef RUSAGE_THREAD
    rusage u{};
    getrusage(RUSAGE_THREAD, &u);
    inv = uint64_t(u.ru_nivcsw), vol = uint64_t(u.ru_nvcsw);
    if (minflt) *minflt = uint64_t(u.ru_minflt);
    if (majflt) *majflt = uint64_t(u.ru_majflt);
#else
    inv = vol = 0;
    if (minflt) *minflt = 0;
    if (majflt) *majflt = 0;
#endif
}
// the last whole pass's figures (paced_pass_start), for the slow passes' own lines
static double g_last_pass_cpu = 0;
static uint64_t g_last_pass_inv = 0, g_last_pass_vol = 0, g_last_pass_minflt = 0, g_last_pass_majflt = 0;
static int g_last_pass_core = -1;
static void paced_pass_start() {
    bool& previousRecord = g_previous_record;
    {
        static double cpuWas = -1;
        static uint64_t invWas = 0, volWas = 0;
        static pace_clock::time_point wallWas{};
        static bool wasHold = false;
        ::perf_monitor::start();
        static uint64_t minWas = 0, majWas = 0;
        const double cpu = thread_cpu_ms();
        uint64_t inv, vol, minflt, majflt;
        thread_switches(inv, vol, &minflt, &majflt);
        g_last_pass_cpu = cpuWas >= 0 ? cpu - cpuWas : 0;
        g_last_pass_inv = inv - invWas, g_last_pass_vol = vol - volWas;
        g_last_pass_minflt = minflt - minWas, g_last_pass_majflt = majflt - majWas;
        minWas = minflt, majWas = majflt;
#ifdef __linux__
        g_last_pass_core = sched_getcpu();
#endif
        const auto wallNow = pace_clock::now();
        if (cpuWas >= 0) {
            const double wall = std::chrono::duration<double, std::milli>(wallNow - wallWas).count();
            if (wall < 100.0) {  // (not across a pause or a load)
                (wasHold ? g_cpu_hold_ms : g_cpu_logic_ms) += cpu - cpuWas;
                (wasHold ? g_wall_hold_ms : g_wall_logic_ms) += wall;
                ++(wasHold ? g_cpu_hold_n : g_cpu_logic_n);
                g_ivcsw += inv - invWas, g_vcsw += vol - volWas;
            }
        }
        cpuWas = cpu, invWas = inv, volWas = vol, wallWas = wallNow;
        wasHold = g_hold_next;
    }
    if (!paced() || !interp_on()) { g_exact_step = false; previousRecord = false;
        if (mods::fast_forward_active()) { g_wait_step = g_drop_lead = false; g_last_entry = {}; g_last_logic = {}; }
        return; }
    if (!g_hold_next) g_exact_step = !previousRecord;  // this logic pass: blend only after a record pass
    previousRecord = g_hold_next && g_phase + 1 >= g_step_n;  // this pass is the step's record pass
    const auto now = pace_clock::now();
    // (paced by the runtime: the game thread's waits for the vsync and the render thread out of the pass, as g_slept)
    const auto waited = std::chrono::duration_cast<pace_clock::duration>(std::chrono::nanoseconds(gx2::take_game_waited_ns()));
    if (g_last_entry != pace_clock::time_point{}) {
#ifdef WWHD_DECOMP_FAST
        // drawoff c2 (drawoff/drawoff.h): the pass's waits for flips (sead's waitForSwap with two swaps in flight) are
        // the display's backpressure, not the pass's cost: counted, an in-between probe that waited for a 30 fps
        // flip rhythm measured 33 ms and kept every in-between frame out
        auto pass = now - g_last_entry - g_slept - std::chrono::nanoseconds(drawoff::take_flip_wait_ns());
#else
        auto pass = now - g_last_entry - g_slept;
#endif
        if (g_vr_runtime_paced.load(std::memory_order_relaxed))
            pass = std::max(pace_clock::duration(std::chrono::microseconds(100)), pass - waited);
        pace_clock::duration& avg = g_pass_was_hold ? g_hold_avg : g_logic_avg;
        // (diagnostics, the 90 fps investigation) a pass over its share of a 90 Hz step (a logic pass over 11 ms, an
        // in-between pass over 7), with the game thread's own figures for it: on the CPU how long, its core taken how
        // often, how often it waited, its memory faults, and the worker waits. Up to 30 every 10 s
        {
            static int slowLogged = 0;
            static pace_clock::time_point slowWindow{};
            if (now - slowWindow > std::chrono::seconds(10)) slowWindow = now, slowLogged = 0;
            const double passMs = std::chrono::duration<double, std::milli>(pass).count();
            // (the heavy steps) a logic pass over 11 ms: its samples re-tagged, the profile of slow logic frames apart
            static uint32_t logicFrom = 0, passFrom = 0;
            // (the pass just ended: the game thread's waits in it, off its CPU; taken every pass so each covers one)
            const std::string waits = threads::take_main_waits();
            // (the spikes) a pass over 15 ms of its own: what the game thread executed in it, one line each, up to 20 a
            // minute, with its length, CPU time and memory faults (named offline against the build's binary)
            {
                static int spikes = 0;
                static pace_clock::time_point spikeWindow{};
                if (now - spikeWindow > std::chrono::seconds(60)) spikeWindow = now, spikes = 0;
                if (passMs > 15.0 && passMs < 1000.0 && spikes < 20) {
                    ++spikes;
                    char what[512];
                    std::snprintf(what, sizeof what, "%s frame %.1f ms of its own, %.1f ms on the CPU, %llu minor faults; %s",
                                  g_pass_was_hold ? "an in-between" : "a logic", passMs, g_last_pass_cpu,
                                  (unsigned long long)g_last_pass_minflt, waits.c_str());
                    pc_sampler::log_samples_since(passFrom, what);
                }
            }
            if (!g_pass_was_hold && passMs > 11.0 && passMs < 200.0) pc_sampler::mark_slow_since(logicFrom);
            passFrom = pc_sampler::sample_index();
            if (!g_hold_next) logicFrom = passFrom;  // (the pass starting now is a logic pass)
            if (passMs > (g_pass_was_hold ? 7.0 : 11.0) && passMs < 200.0 && slowLogged < 30) {
                ++slowLogged;
                LOG("[interp] slow %s pass: %.1f ms of the game thread's own (waits for the vsync and the render thread "
                    "left out), %.1f ms of it on the CPU; its core taken %llu times, it waited %llu times; %llu minor and "
                    "%llu major memory faults; on core %d",
                    g_pass_was_hold ? "in-between" : "logic", passMs, g_last_pass_cpu,
                    (unsigned long long)g_last_pass_inv, (unsigned long long)g_last_pass_vol,
                    (unsigned long long)g_last_pass_minflt, (unsigned long long)g_last_pass_majflt, g_last_pass_core);
            }
        }
        // a probe after a long pause replaces the old value (pacing::probe_estimate; one that hit a
        // hitch is repeated a second later)
        if (g_pass_was_hold && g_probe) {
            bool retry;
            avg = pace_clock::duration(pacing::probe_estimate(avg.count(), pass.count(), retry));
            if (retry) {
                LOG("[interp] paced: the in-between pass probe took %.1f ms (a hitch?): another probe in a second",
                    std::chrono::duration<double, std::milli>(pass).count());
                g_probe_retry = now + kProbeRetry;
            }
        } else {
            avg = pace_clock::duration(pacing::update_average(avg.count(), pass.count()));
        }
        if (g_pass_was_hold) g_probe = false;
    }
    g_pass_was_hold = g_hold_next;
    pc_sampler::set_frame_kind(g_hold_next ? 1 : 0);  // (B0: the game thread's samples by frame type)
    g_last_entry = now;
    g_slept = {};
    if (g_hold_next) return;
    // The virtual vsync's step slots are the schedule (gx2/vsync_pacing.h; at 60, 120 and 240 fps): a
    // step's logic frame is due two vsyncs after the previous one's, so the logic pass starts one drawn
    // frame before its slot, as it does after a record pass. (Paced on a clock of its own, the logic pass
    // could sleep past its frame's vsync, which bunched up the step's frames: issue #164.) The slot
    // keeps the schedule for a logic frame that was less than a step late, and the elapsed time
    // counted from it makes the step after a late one plan fewer in-between frames (at 60 fps: skip
    // its in-between frame), so the game catches up. (60 fps had no slots and no catch-up before:
    // a step whose in-between frame was drawn could end up to 2 ms late, a render thread that
    // delays the flips made it later still, and the lost time was never recovered: 24 logic steps a
    // second with a 15 ms render load, slow motion with Keep game speed on.)
    pace_clock::time_point slot;
    if (gx2::next_step_time(slot)) {
        using ns = std::chrono::nanoseconds;
#ifdef WWHD_DECOMP_FAST
        // drawoff c2: the slot the last logic pass used, while its frame has not flipped yet (drawoff::step_slot)
        if (g_last_logic != pace_clock::time_point{})
            slot = pace_clock::time_point(std::chrono::duration_cast<pace_clock::duration>(ns(drawoff::step_slot(
                ns(slot.time_since_epoch()).count(), ns(g_last_logic.time_since_epoch()).count(),
                ns(DRAWOFF_LEAD(vsync_tick())).count(), ns(paced_step()).count()))));
#endif
        // (DRAWOFF_LEAD, drawoff c2: a frame flips one pass later, its list is called at the next pass's start, so the
        // logic pass starts that many frames earlier; started one frame before its slot, it slept with the record pass's
        // list uncalled, that frame flipped up to a frame late and the step's frames bunched: p50 6 / p95 17 ms)
        const auto plan = pacing::slot_step_start(ns(now.time_since_epoch()).count(), ns(slot.time_since_epoch()).count(),
                                                  ns(DRAWOFF_LEAD(vsync_tick())).count(), ns(paced_step()).count(), g_wait_step,
                                                  pacing::keep_window(ns(paced_step()).count(), ns(vsync_tick()).count(), in_between() == 1));
        const auto before = g_last_logic;
        g_last_logic = pace_clock::time_point(std::chrono::duration_cast<pace_clock::duration>(ns(plan.start)));
        if (plan.how == pacing::StepStart::kWait) {
            threads::park_sleep_until(g_last_logic);
            g_slept = pace_clock::now() - now;
        } else if (plan.how == pacing::StepStart::kLate) {
            gx2::drop_step_slot();
        }
        g_wait_step = g_drop_lead = false;
        trace_step(now, before, plan.how == pacing::StepStart::kWait ? 'W' : plan.how == pacing::StepStart::kKeep ? 'K' : 'N');
        return;
    }
    // (no slot: a step after a dropped in-between frame waits at 60 fps too)
    if (g_drop_lead) g_wait_step = true;
    g_drop_lead = false;
    if (g_wait_step && now < g_last_logic + paced_step()) {
        const auto due = g_last_logic + paced_step();
        threads::park_sleep_until(due);  // the game keeps 30 steps a second
        g_slept = pace_clock::now() - now;
        // the step starts at its time, not when the sleep timer woke up (0.2-1 ms later): counted from
        // the wake-up, every waited step was that much longer than 33.3 ms (at 120 fps, with flips
        // that do not wait for a missed vsync, 28.9 instead of 30 logic steps a second)
        g_wait_step = false;
        g_last_logic = due;
        trace_step(now, due - paced_step(), 'W');
        return;
    }
    // Before there is a step slot (every step waits for its time): a step that starts late, because
    // its in-between passes took longer than planned, keeps the schedule if it is less than a step
    // late, so this step plans fewer in-between frames and the game catches up (counted from its own
    // start, a late step was lost: 29.4 logic steps a second at 240 fps on a computer that draws ~150
    // fps)
    const bool keep = g_wait_step && g_last_logic != pace_clock::time_point{} &&
                      now - (g_last_logic + paced_step()) < paced_step();
    const auto before = g_last_logic;
    g_wait_step = false;
    g_last_logic = keep ? g_last_logic + paced_step() : pace_clock::now();
    trace_step(now, before, keep ? 'K' : 'N');
}
// logic pass: the in-between frames of this step (pacing::plan_in_between: as many as fit at the
// recent pass duration)
static int g_step_holds = 0;  // hold passes drawn in this step (a skip to the record pass leaves some out)
static int g_step_capacity = 1;  // in-between frames this step could have (40 fps: 1 or 0)
static uint64_t g_steps40 = 0;  // 40 fps steps without a step slot (one in three gets the in-between frame)
// 40 fps (pacing::is_fps40): 1 in-between frame for the step whose next step's frame is two frames
// later on the step slots, 0 (a blended record pass) for the others; an exact step (no record pass
// before it) is drawn once, as an exact record logic pass, and its slot's second frame stays empty.
// The logic pass's fraction: pacing::Fractions40.
static int plan_step_40() {
    const bool f36 = fps36();  // (36 fps: the same plan, one step in five, frames 5/6 of a step apart)
    int frames = gx2::step_frames();
    if (frames <= 0) frames = 1 + (f36 ? pacing::in_between_36(g_steps40++) : pacing::in_between_40(g_steps40++));
    else g_steps40 = 0;
    int n = std::clamp(frames - 1, 0, 1);
    g_step_capacity = n;
    g_step_holds = 0;
    if (paced()) g_paced_planned += n;
    if (g_exact_step) n = pacing::exact_step_holds(n, true, g_resume_step);
    g_step40 = true;
    g_frac40.lag = f36 ? pacing::kLag36 : pacing::kLag40;
    g_t40 = g_frac40.logic(n, g_exact_step);
    return n;
}
// 45 fps (pacing::is_fps45): 1 in-between frame for a step whose slot has two frames (its logic pass at 1/3),
// 0 for the others (their logic pass a blended record pass at 2/3: record_blended, as at 40 fps); an exact step (no record pass before it) is
// drawn once, exactly, and recorded (a record logic pass, as at 40 fps)
static uint64_t g_steps45 = 0;
static int plan_step_45() {
    int frames = gx2::step_frames();
    if (frames <= 0) frames = 1 + pacing::in_between_45(g_steps45++);
    else g_steps45 = 0;
    const int n = std::clamp(frames - 1, 0, 1);
    g_step_capacity = n;
    g_step_holds = 0;
    if (paced()) g_paced_planned += n;
    if (g_exact_step && n == 0) return 0;  // (a record logic pass)
    return n;
}
// 72 and 80 fps (pacing::is_fps_variable): 2 or 3 frames this step, from its slot (or the pattern without one), as
// many of its in-between frames as fit (plan_in_between, as at 90 fps); the record pass ends it exactly
static uint64_t g_steps_variable = 0;
static int plan_step_variable() {
    g_step40 = false;
    int frames = gx2::step_frames();
    if (frames <= 0) frames = pacing::variable_step_frames(output_fps(), g_steps_variable++);
    else g_steps_variable = 0;
    frames = std::clamp(frames, 2, 3);
    g_step_capacity = frames - 1;
    int n = frames - 1;
    if (n > 1 && paced()) {
        n = pacing::plan_in_between(n, paced_budget().count(), std::chrono::duration_cast<std::chrono::nanoseconds>(g_logic_avg).count(),
                                    std::chrono::duration_cast<std::chrono::nanoseconds>(g_hold_avg).count());
        n = std::max(1, vr_miss_capped(n));
    }
    if (paced()) g_paced_planned += n;
    if (g_exact_step) n = pacing::exact_step_holds(g_step_capacity, false, g_resume_step);
    g_step_holds = 0;
    return n;
}
// Sticky frame count (90 fps; from the Switch 2 fork): a scene whose load sits on the line between two frame counts
// made the plan flip between them every few steps (90 and 60 fps in turn: frames 11 and 16.7 ms apart in a changing
// mix, seen as skipping). Fewer in-between frames are taken at once (a step must not run late); more only after they
// have fitted for 30 steps in a row (about a second), one at a time. Other rates keep their plan as it was.
// WWHD_INTERP_STICKY_STEPS=n sets the steps at every rate (0: off; [dev]).
static int sticky_steps() {
    static const int env = [] {
        const char* e = getenv("WWHD_INTERP_STICKY_STEPS");
        return e && *e ? std::max(0, atoi(e)) : -1;
    }();
    return env >= 0 ? env : fps90() ? 30 : 0;
}
static pacing::StickyCount g_sticky;
static int sticky_in_between(int n) { return g_sticky.plan(n, sticky_steps()); }
static int plan_step() {
    if (fps_variable()) return plan_step_variable();
    if (fps45()) return plan_step_45();
    if (fps40() || fps36()) return plan_step_40();
    g_step40 = false;
    g_step_capacity = std::max(1, in_between());
    int n = std::max(1, in_between());
    if (n > 1 && paced() && interp_on()) {
#ifdef WWHD_DECOMP_FAST
        if (!cheapib::plan_all())  // (test-only ceilings: replayed in-betweens cost next to nothing; plan them all)
#endif
        n = pacing::plan_in_between(n, paced_budget().count(), std::chrono::duration_cast<std::chrono::nanoseconds>(g_logic_avg).count(),
                                    std::chrono::duration_cast<std::chrono::nanoseconds>(g_hold_avg).count());
        n = std::max(1, vr_miss_capped(n));
        // drawoff GPU cap (drawoff/gpu_cap.h): no more in-betweens than the GPU draws with the logic frame in the step
        n = DRAWOFF_GPU_CAP(n, std::chrono::duration_cast<std::chrono::nanoseconds>(paced_step()).count());
        // even frame delivery: only counts that divide the display's refreshes per step evenly (90 fps with VRR: the
        // display refreshes when a frame comes, any count is even; 90 fps on a 90 / 180 Hz display: 3 divides them).
        // (VR fork) in a headset session as before: the headset paces the frames (g_even_pacing alone), no sticky count
        const bool vrPaced = g_vr_hz.load(std::memory_order_relaxed) != 0;
        if ((vrPaced ? g_even_pacing : even_pacing_now() && !(fps90() && display_any_rate())) && present_vsync() && display_hz() > 0)
            n = pacing::even_in_between(n, int(std::lround(display_hz() * std::chrono::duration<double>(paced_step()).count())));
        if (!vrPaced) n = sticky_in_between(n);
        g_paced_planned += n;
    }
    if (g_exact_step) n = pacing::exact_step_holds(g_step_capacity, false, g_resume_step);
    g_step_holds = 0;
    return n;
}
// a paced step ended after `holds` in-between frames
// vr.frameRate=auto: the step's frames to its choice (pacing::auto_rate_step). The pacer's estimates belong to a rate:
// in half's steps an in-between pass is measured with its wait for its slot (22 ms at 45 fps), which at the unlocked rate
// would plan no frames, so leaving the unlocked rate keeps its estimates and coming back restores them
static void auto_rate_after_step(int holds, int capacity) {
    if (!g_auto_on || !g_vr_hz.load(std::memory_order_relaxed) || !interp_on()) return;
    // judged only in gameplay (pacing::auto_rate_settle): out of it the choice and its waits stand still
    static bool inPlay = false;
    // (VR, 2026-11-14: the VR menu pauses the game; the second after it closes the game is still getting back up to
    // speed, and Auto, judging it, went to 45 fps right after Auto was picked there (a headset run's log). The menu now
    // counts as out of gameplay: Auto waits kAutoSettle steps after it closes, as after a load)
    bool vrMenu = false;
#ifdef WWHD_VR
    vrMenu = vr::game::menu_open();
#endif
    // (2026-11-20, a SteamVR 2.19.4 run's log: in the runtime's slow state, xrEndFrame 7-11 ms a frame, the game drew
    // only 26 % of its in-between frames and Auto went to 45 fps, where every game frame is two of the runtime's and the
    // waits for its xrEndFrame doubled: 30 fps, the game at half speed. The same scene held 90 on Monado. Its misses are
    // the runtime's, not the game's work: not judged meanwhile, as in a menu)
    static pacing::AutoHalf halfCheck;
    // (2026-12-04, the owner's log: at 45 fps the slow state's detector, the last 20 real frames' xrEndFrame on average,
    // read half's own frames, each followed by a refresh fill and its frame end longer, as the slow state: on and off for
    // 50 s, and Auto, not judged meanwhile, stayed at 45 drawing 36 to 40 fps, its "half not held" check (AutoHalf) never
    // run. At half the slow state does not stop the judging: half not held is the full rate again, where it does)
    const bool runtimeSlow = g_vr_runtime_slow.load(std::memory_order_relaxed) && !g_auto.half;
    // (2026-12-04, the owner's log at sea: the slow state's detector on and off every 10-20 s, each time Auto's slices
    // emptied and 3 s of settling added, so it rarely had the 9 s it needs and never stepped in) the slow state only
    // pauses the judging: Auto goes on where it was when it ends. A menu, a load or another camera still settles again
    static bool pausedSlowOnly = false;
    if (!aspect::gameplay_camera() || vrMenu || runtimeSlow) {
        if (inPlay || pausedSlowOnly) pausedSlowOnly = runtimeSlow && aspect::gameplay_camera() && !vrMenu;
        inPlay = false;
        halfCheck.pause();
        return;
    }
    if (!inPlay) {
        inPlay = true;
        if (!pausedSlowOnly) pacing::auto_rate_settle(g_auto);
        pausedSlowOnly = false;
    }
    {  // a new stage: Auto's waits start again (pacing::auto_rate_new_stage)
        static char lastStage[9] = {};
        char st[9] = {};
        const uint32_t name = GD(0x1046F0B0) + 0x5134;  // dComIfGp's current stage name (GameInfo +0x5134)
        for (int i = 0; i < 8; i++) st[i] = char(ld8(name + i));
        if (st[0] && std::strncmp(st, lastStage, 8) != 0) {
            if (lastStage[0]) {
                pacing::auto_rate_new_stage(g_auto);
                LOG("[interp] VR frame rate auto: new stage %s: tries of the full rate start again from %lld s", st,
                    (long long)(g_auto.backoff / 30));
            }
            std::memcpy(lastStage, st, 9);
        }
    }
    static pace_clock::duration fullLogic{}, fullHold{};
    const bool wasHalf = g_auto.half;
    const int shownHolds = holds;
    const bool full = g_vr_mode.load(std::memory_order_relaxed) == pacing::kVrFull;
    // (docs/VR_RUNTIME_PACING_PLAN.md) paced by the runtime the planner draws every in-between frame its work allows, so
    // the share Auto judges counts each real frame shown a refresh late as one not drawn
    {
        static uint64_t seen = 0;
        const uint64_t total = g_vr_miss_play.load(std::memory_order_relaxed);
        const int misses = int(std::min<uint64_t>(total - seen, 8));
        seen = total;
        if (g_vr_runtime_paced.load(std::memory_order_relaxed)) holds = std::max(0, holds - misses);
    }
    // (2026-11-25, the owner: "fix 2", the half rate held for a minute or more after a heavy spot: its tries wait 60 s,
    // doubling to 5 minutes, after a failed one) the game's draws a step (the load), over the last 3 s; at half the full
    // rate is tried at once when the load has fallen to 70 % of what it was when the rate dropped, at least 10 s after
    // it, once for each such fall (a failed try sets the mark to the load then)
    static uint64_t lastCalls = 0;
    static double load = 0, dropLoad = 0;
    static int64_t dropStep = 0;
    {
        const uint64_t calls = draw_census::game_calls();
        const double perStep = lastCalls && calls >= lastCalls ? double(calls - lastCalls) : load;
        lastCalls = calls;
        load = load > 0 ? load + (perStep - load) / 90.0 : perStep;
    }
    if (g_auto.half && !g_auto.trial && dropLoad > 0 && g_auto.steps - dropStep >= 300 && load < 0.7 * dropLoad &&
        g_auto.tryAt > g_auto.steps) {
        LOG("[interp] VR frame rate auto: the scene is lighter (%.0f draws a step, %.0f when the rate dropped): the full "
            "rate tried now", load, dropLoad);
        g_auto.tryAt = g_auto.steps;
        dropLoad = 0;
    }
    // (pacing::auto_missing_steps, AutoEarly) the waits in real time, and the full rate tried once the work fits it
    static pacing::AutoEarly early;
    {
        static auto last = std::chrono::steady_clock::now();
        static double carry = 0;
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - last).count();
        last = now;
        if (g_auto.steps < early.dropAt) early = {}, carry = 0;  // (Auto just picked: its steps begin again)
        if (g_auto.half) {
            const int64_t extra = pacing::auto_missing_steps(seconds, carry);
            g_auto.steps += extra;
            const double logicMs = std::chrono::duration<double, std::milli>(g_logic_avg).count(),
                         holdMs = std::chrono::duration<double, std::milli>(g_hold_avg).count(),
                         refreshMs = 1000.0 / double(g_vr_hz.load(std::memory_order_relaxed));
            // (paced by the runtime only: there the passes are timed by their work, the waits left out)
            if (g_vr_runtime_paced.load(std::memory_order_relaxed) &&
                early.ready(g_auto.steps, 1 + extra, logicMs, holdMs, refreshMs) && g_auto.tryAt > g_auto.steps) {
                LOG("[interp] VR frame rate auto: the work fits the full rate (logic pass %.1f ms, in-between pass %.1f ms, "
                    "%lld s at half): tried now", logicMs, holdMs, (long long)((g_auto.steps - early.dropAt) / 30));
                g_auto.tryAt = g_auto.steps;
                dropLoad = 0;
            }
        } else {
            carry = 0;
        }
    }
    const bool wasTrial = g_auto.trial;
    // (pacing::AutoHalf) half the rate timed: not held, the full rate. A wired headset on a PC paced by its runtime only
    auto halfVerdict = pacing::AutoHalf::kNone;
#ifndef __ANDROID__
    static int64_t autoSteps = 0;
    if (g_auto.steps < autoSteps) halfCheck = {};  // (Auto just picked: its steps begin again)
    autoSteps = g_auto.steps;
    if (g_vr_runtime_paced.load(std::memory_order_relaxed) && !g_vr_streamed.load(std::memory_order_relaxed)) {
        static auto lastStep = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        halfVerdict = halfCheck.step(g_auto.half, 0.5 * g_vr_hz.load(std::memory_order_relaxed), 1.0 + shownHolds,
                                     std::chrono::duration<double>(now - lastStep).count(), holds, capacity);
        lastStep = now;
    } else {
        halfCheck.staying = false;
    }
#endif
    if (halfVerdict == pacing::AutoHalf::kToFull) {
        g_auto.half = g_auto.trial = false;
        g_auto.warmup = pacing::kAutoWarmup;
        g_auto.windowSteps = g_auto.windowDrawn = g_auto.windowPossible = 0, g_auto.slices = 0;
        LOG("[interp] VR frame rate auto: half the rate is not held (%.1f fps drawn): the full rate instead", halfCheck.halfFps);
    } else if (halfVerdict == pacing::AutoHalf::kToHalf) {
        g_auto.half = true;
        g_auto.trial = false;
        g_auto.tryAt = std::max(g_auto.tryAt, g_auto.steps + 300);  // (the wait it was in, 10 s at least)
        LOG("[interp] VR frame rate auto: the full rate drew %.1f fps, half drew %.1f: half again", halfCheck.fps, halfCheck.halfFps);
    } else if (halfCheck.staying) {
        ++g_auto.steps;  // (the full rate kept: its 90 % not judged)
    } else if (full && std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                               .count() - g_vr_noplay_miss_at.load(std::memory_order_relaxed) < 500'000'000LL) {
        ++g_auto.steps;  // (within half a second of a miss of no normal play: a shader made, a load; not judged)
    } else {
        pacing::auto_rate_step(g_auto, full ? holds : 0, full ? capacity : 0);
    }
    if (g_auto.half && !wasHalf)
        early.dropped(g_auto.steps, wasTrial, std::chrono::duration<double, std::milli>(g_logic_avg + 2 * g_hold_avg).count());
    else if (!g_auto.half && wasHalf)
        early.back(g_auto.steps);
    if (g_auto.half && !wasHalf) {
        dropLoad = load;
        dropStep = g_auto.steps;
        fullLogic = g_logic_avg;
        fullHold = g_hold_avg;
    } else if (!g_auto.half && wasHalf && fullHold.count() > 0) {
        g_logic_avg = fullLogic;
        g_hold_avg = fullHold;
    }
}
static void paced_step_done(int holds) {
    const int n = g_step_capacity;
    auto_rate_after_step(holds, n);
    g_paced_holds += holds;
    g_paced_possible += n;
    g_paced_steps++;
    static unsigned recentHolds = 0, recentPossible = 0, recentN = 0;
    recentHolds += holds;
    recentPossible += n;
    if (++recentN == 60 && recentPossible > 0) {
        g_paced_share.store(recentHolds / float(recentPossible), std::memory_order_relaxed);
        recentHolds = recentPossible = recentN = 0;
    }
    if (g_paced_steps >= 300) {
        if (performance_reports() && g_paced_possible > 0 && n > 1)
            LOG("[interp] paced: %.0f%% of in-between frames drawn (in-between pass %.1f ms; %.2f of %d planned per step%s)",
                100.0 * g_paced_holds / double(g_paced_possible), std::chrono::duration<double, std::milli>(g_hold_avg).count(),
                g_paced_planned / double(g_paced_steps), n,
                sticky_steps() > 0 ? (std::string("; sticky count: ") + std::to_string(g_sticky.drops) + " drops, " +
                                      std::to_string(g_sticky.rises) + " rises").c_str() : "");
        else if (performance_reports() && g_paced_possible > 0)
            LOG("[interp] paced: %.0f%% of in-between frames drawn (in-between pass %.1f ms)", 100.0 * g_paced_holds / double(g_paced_possible),
                std::chrono::duration<double, std::milli>(g_hold_avg).count());
        // The target and what holds it back (docs/VR_PERFORMANCE.md, fourth round): the rate asked for, the frames a
        // step it needs, the time each may take, and which kind of pass is over it. The pacer already draws as many
        // in-between frames as fit each step (plan_in_between), so this is the reason the rate is what it is.
        if (g_paced_possible > 0) {
            const double stepMs = std::chrono::duration<double, std::milli>(paced_step()).count();
            const double drawn = 1.0 + g_paced_holds / double(g_paced_steps);
            // (40 and 45 fps: 4/3 and 3/2 frames a step, each frame_ns() long)
            const double target = fps45() ? 1.5 : fps40() ? 4.0 / 3.0 : fps36() ? 1.2
                                : fps_variable() ? pacing::frames_per_step_variable(output_fps()) : double(n + 1);
            const double frameMs = fractional() || fps_variable() ? double(frame_ns()) / 1e6 : stepMs / double(n + 1);
            const double logicMs = std::chrono::duration<double, std::milli>(g_logic_avg).count();
            const double holdMs = std::chrono::duration<double, std::milli>(g_hold_avg).count();
            LOG("[interp] target %d fps (%.3g frames a step, %.1f ms each): %.2f frames a step drawn, %.0f fps; logic pass "
                "%.1f ms, in-between pass %.1f ms: %s", output_fps(), target, frameMs, drawn, drawn * 1000.0 / stepMs,
                logicMs, holdMs,
                drawn >= target - 0.05 ? "on target" : holdMs > frameMs ? "the in-between pass is over its time (the render thread or the game thread)"
                                                : "the logic pass leaves too little of the step");
            const uint64_t passes = g_cpu_logic_n + g_cpu_hold_n;
            if (passes)
                LOG("[interp] game thread per pass (whole passes, waits included): logic %.1f ms long, %.1f ms of it on the "
                    "CPU; in-between %.1f ms long, %.1f ms on the CPU; %.2f involuntary switches a pass (its core taken), "
                    "%.2f voluntary (it waited)",
                    g_cpu_logic_n ? g_wall_logic_ms / double(g_cpu_logic_n) : 0.0,
                    g_cpu_logic_n ? g_cpu_logic_ms / double(g_cpu_logic_n) : 0.0,
                    g_cpu_hold_n ? g_wall_hold_ms / double(g_cpu_hold_n) : 0.0,
                    g_cpu_hold_n ? g_cpu_hold_ms / double(g_cpu_hold_n) : 0.0, g_ivcsw / double(passes),
                    g_vcsw / double(passes));
            g_cpu_logic_ms = g_cpu_hold_ms = g_wall_logic_ms = g_wall_hold_ms = 0;
            g_cpu_logic_n = g_cpu_hold_n = g_ivcsw = g_vcsw = 0;
        }
        g_paced_possible = g_paced_holds = g_paced_steps = g_paced_planned = 0;
        g_sticky.drops = g_sticky.rises = 0;
    }
}
#if WWHD_DECOMP
// true 60 selected (t60::paced_per_frame): pacing's verdict made per 30 Hz frame (after_pass)
static pacing::Next t60_pacing(int phase, pacing::Next next) {
    if (phase > 0 && t60::active()) return pacing::Next::kHold;  // (the frame's remaining steps)
    if (phase == 0 && next == pacing::Next::kRecord) return pacing::Next::kDrop;  // (not all of them fit: none)
    return next;
}
#endif
// end of every pass with a 60 fps mode on (phase 0: the logic pass): g_hold_next = another hold
// pass of this step follows (always, unless paced and it does not fit before the next step is due;
// pacing::next_pass). At 60 fps (one in-between pass, the record pass) it is drawn when it fits,
// otherwise dropped.
static void after_pass(int phase) {
    const bool pacing = paced() && interp_on();
    if (phase > 0) g_step_holds++;
    if (phase >= g_step_n) {  // the record pass ended the step
        g_resume_step = false;
        g_hold_next = false;
        if (pacing) {
            paced_step_done(g_step_holds);
            g_wait_step = true;  // the next step waits for its time (fewer passes than planned would make the step short)
        }
        return;
    }
    // test aid: WWHD_TEST_DROP_STEPS=n drops the in-between passes (the record pass included) of every n-th logic step
    // after its logic pass, as pacing does when a step runs late, but at fixed steps (tests of what the next step's
    // logic finds after a blended pass): counted from the scenario origin once there is one (the same steps of the
    // scenario in every run, wherever a state load lands), before it from step 0
    static const uint64_t drop_every = getenv("WWHD_TEST_DROP_STEPS") ? strtoull(getenv("WWHD_TEST_DROP_STEPS"), nullptr, 10) : 0;
    if (drop_every && phase == 0 && (g_logic_steps - test_aids::origin_step()) % drop_every == 0) {
        g_hold_next = false;
        g_wait_step = g_drop_lead = false;
        if (pacing) paced_step_done(g_step_holds);
        return;
    }
    if (!pacing) { g_hold_next = true; g_wait_step = g_drop_lead = false; return; }
    if (phase > 0) g_last_hold = pace_clock::now();
    const auto now = pace_clock::now();
    using ns = std::chrono::nanoseconds;
    auto elapsed = std::chrono::duration_cast<ns>(now - g_last_logic).count();
    // 60 fps (one in-between frame, its record pass ends the step): the logic pass is not over at this
    // point, and the next step may start up to a frame late (pacing::logic_pass_elapsed). (At 120/240
    // fps the later passes of a step see the time the earlier ones took, and a step planned with one
    // in-between frame there keeps the rule it was measured with.)
    auto budget = paced_budget().count();
    // After a long time without in-between passes their cost is stale (the scene may be lighter
    // now): one probe, if one vsync tick fits; its duration replaces the estimate.
    const bool probe = phase == 0 && (now - g_last_hold >= kProbeAfter || (g_probe_retry != pace_clock::time_point{} && now >= g_probe_retry));
    // (40 fps: a step with its in-between frame, the rule of 60 fps over its two frames of 25 ms)
    const bool oneFrame = phase == 0 && g_step_n == 1 && in_between() == 1;
    if (oneFrame) {
        elapsed = pacing::logic_pass_elapsed(ns(now.time_since_epoch()).count(), ns((g_last_entry + g_slept).time_since_epoch()).count(),
                                             ns(g_last_logic.time_since_epoch()).count(), std::chrono::duration_cast<ns>(g_logic_avg).count());
        budget = fractional() ? pacing::one_frame_budget_40(ns(vsync_tick()).count(), std::chrono::duration_cast<ns>(g_logic_avg).count(),
                                                            ns(paced_step()).count(), probe, std::chrono::duration_cast<ns>(g_hold_avg).count())
                         : pacing::one_frame_budget(ns(paced_step()).count(), ns(vsync_tick()).count());
    }
#ifdef WWHD_DECOMP_FAST
    // drawoff c2: the decision comes before the pass's own draw, swap and wait for the render thread (a pass's list
    // runs a pass later, its cost shows as waits after this point): this pass counts at least its recent duration
    // (pacing::logic_pass_elapsed), else the step planned passes the render thread could not draw in it
    else if (drawoff::frames_in_flight() > 0 && drawoff::render_cost())
        elapsed = pacing::logic_pass_elapsed(ns(now.time_since_epoch()).count(), ns((g_last_entry + g_slept).time_since_epoch()).count(),
                                             ns(g_last_logic.time_since_epoch()).count(),
                                             std::chrono::duration_cast<ns>(g_pass_was_hold ? g_hold_avg : g_logic_avg).count());
#endif
    const auto pass = std::chrono::duration_cast<std::chrono::nanoseconds>(probe ? vsync_tick() : g_hold_avg).count();
    pacing::Next next = pacing::next_pass(phase, g_step_n, elapsed, pass, budget);
#if WWHD_DECOMP
    // True 60 with Keep game speed: a 30 Hz frame runs either all of its N steps or none but its tick30 step (t60.h: a
    // whole frame is at N or at 1, never mixed). Once its first in-between pass made it a frame of N steps
    // (t60::active), every later step of it runs; the frame's first in-between pass runs only if all of them fit
    // (else the frame is a 30 Hz frame: its tick30 step runs the converted processes one 30 Hz step, as in the
    // fallback, and the game keeps its speed). A frame that true 60 runs at 1 anyway is paced as before.
    if (t60::paced_per_frame()) next = t60_pacing(phase, next);
#endif
    switch (next) {
    case pacing::Next::kHold:
        g_hold_next = true;
        g_probe = probe;
        if (probe) g_probe_retry = {};
        g_last_hold = now;
        break;
    case pacing::Next::kRecord:  // blended hold passes that do not fit are skipped (the next hold pass increments g_phase)
        trace_step(now, g_last_logic, char('0' + std::min(phase, 9)));
        g_hold_next = true;
        g_phase = pacing::skip_to(phase, g_step_n, elapsed, pass, budget);
        g_last_hold = now;
        break;
    default:  // the rest of the step's in-between passes (and its record pass) are dropped
        trace_step(now, g_last_logic, 'D');
#ifdef WWHD_VK_SMOOTH
        gfxvk::frame_breakdown::game_drop(elapsed, pass, budget);  // (gfx/vulkan/frame_breakdown.h)
#endif
        g_hold_next = false;
        // (60 fps: the next logic pass starts at once and keeps what the skip saved as a lead)
        g_wait_step = pacing::wait_after_drop(oneFrame);
        g_drop_lead = !g_wait_step;
        paced_step_done(g_step_holds);
        break;
    }
}
}  // namespace interp

namespace mods { void cheats_service(); }  // mods/cheats.cpp
#ifdef WWHD_VR
namespace vr::test_env { void service(); }  // vr/vr_test_env.cpp
#endif
namespace mods { void play_context_step(); }  // mods/play_context.cpp

// debug: WWHD_INTERP_PASS_STATS=1 adds to the 300-step log the main thread's CPU time per pass
// (thread CPU time, so waits for the vsync and the GPU are left out): logic passes, blended hold
// passes and record passes - the cost of each in-between frame at 120/240 fps
namespace interp {
namespace {
struct PassCpu {
    double ms[3] = {0, 0, 0};
    uint32_t n[3] = {0, 0, 0};
};
PassCpu g_pass_cpu;
bool pass_stats() {
    static const bool on = getenv("WWHD_INTERP_PASS_STATS") != nullptr;
    return on;
}
double thread_cpu_ms() { return rprof::thread_cpu_ns() / 1e6; }
// around one pass of the per-frame function: kind 0 logic, 1 blended hold, 2 record
struct PassTimer {
    int kind;
    double t0;
    explicit PassTimer(int k) : kind(k), t0(pass_stats() ? thread_cpu_ms() : 0) {}
    ~PassTimer() {
        if (!pass_stats()) return;
        g_pass_cpu.ms[kind] += thread_cpu_ms() - t0;
        g_pass_cpu.n[kind]++;
    }
};
std::string pass_cpu_report() {
    if (!pass_stats()) return {};
    char b[160];
    auto avg = [](int k) { return g_pass_cpu.n[k] ? g_pass_cpu.ms[k] / g_pass_cpu.n[k] : 0.0; };
    snprintf(b, sizeof b, "; main thread CPU per pass: logic %.2f ms, blended hold %.2f ms (%u), record %.2f ms", avg(0), avg(1),
             g_pass_cpu.n[1], avg(2));
    g_pass_cpu = PassCpu{};
    return b;
}
}  // namespace
}  // namespace interp

static void fader_between_passes();  // debug (WWHD_INTERP_FADER_TRACE), below
namespace test_aids { void after_put_back(); }
namespace interp {
// The game's other sead tasks (ResLoadTask: archive and stage loads) calc in the same frame as the
// per-frame function, before it: this frame is a hold pass (frame interpolation)
bool frame_is_hold() { return interp_on() && g_hold_next; }
}  // namespace interp
extern "C" void hook_0203593C(Cpu* c) {
    using namespace interp;
    CHEAPIB(pass_entry());
    DRAWOFF(pass_entry());
#if WWHD_DECOMP
    t60::ui::layout_exact(c);  // (true 60, HD layouts: the last pass drew the step's layout picture; A's panes again before
                               // this pass's input, events and logic read them; t60/t60_ui.h)
#endif
    // Opt-in countdown trace: scalar timing measurements only, no save or asset data.
    struct CountdownTrace {
        bool hold;
        ~CountdownTrace() {
            static FILE* out = getenv("WWHD_COUNTDOWN_TRACE") ? fopen(getenv("WWHD_COUNTDOWN_TRACE"), "w") : nullptr;
            if (!out) return;
            const uint32_t timer = ld32(GD(0x1046F0B0) + GI(0x5CF0));
            if (timer < mem::kMem2Start || timer >= mem::kMem2End - 0x136) return;
            static bool paced = false;
            if (!paced && getenv("WWHD_COUNTDOWN_REALTIME")) {
                gx2::set_uncapped(false);
                paced = true;
            }
            const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
            fprintf(out, "%llu %llu %d %.6f %u %u %u %u\n", (unsigned long long)g_passes,
                    (unsigned long long)g_logic_steps, int(hold), wall, ld32(timer + 0x114),
                    unsigned(ld8(timer + 0x124)), unsigned(ld8(timer + 0x122)), ld32(timer + 0x10C));
            fflush(out);
            static bool captured = false;
            if (!captured && !g_hold_next) {
                const char* capture = getenv("WWHD_COUNTDOWN_CAPTURE");
                unsigned frames = 0; int n = 0;
                if (capture && sscanf(capture, "%u:%n", &frames, &n) == 1 && n && capture[n] &&
                    ld32(timer + 0x10C) == frames) {
                    // Tests can align the capture with the painter's delayed draw lists.
                    const char* ahead = getenv("WWHD_COUNTDOWN_CAPTURE_AHEAD");
                    render::request_tv_dump(capture + n, ahead ? std::clamp(atoi(ahead), 1, 16) : 1);
                    captured = true;
                }
            }
        }
    } countdown_trace{enabled() && g_hold_next};
    // (a 40 fps blended record pass ended: its records count from here, after it has been painted,
    // and the values it left blended are exact again before the next step's logic)
    if (g_record_pending) {
        g_record_passes++;
        g_record_pending = false;
    }
    if (!g_exact_writes.empty()) put_back_exact();
    if (!g_tev_kept.empty()) tevstr_put_back();
    if (!g_actor_kept.empty() || !g_model_kept.empty()) actors_put_back();
    test_aids::after_put_back();  // (test aid WWHD_TEST_POKE: the last read's pokes again, test_aids.cpp tick)
    g_draw_side.clear();
    clipper_put_back();
    // (the step's camera drawn blended last: exact again before the next step's logic)
    if (g_cam_exact_pending && (!cam_exact_back_on() || !enabled() || !g_hold_next)) {
        g_cam_exact_pending = false;
        // (only the words the blended camera_draw changed, where nothing else changed them since; the
        // same camera process: a scene change may have deleted it meanwhile)
        const bool same = g_exact_cam_addr && g_cam_blended_img.size() == g_exact_cam_img.size() &&
                          memcmp(ppc_ptr(g_exact_cam_addr + 4), g_exact_cam_img.data() + 4, 4) == 0 &&     // process id
                          memcmp(ppc_ptr(g_exact_cam_addr + 0x10), g_exact_cam_img.data() + 0x10, 4) == 0;  // profile
        if (same) {
            uint8_t* m = (uint8_t*)ppc_ptr(g_exact_cam_addr);
            for (size_t i = 0; i + 4 <= g_exact_cam_img.size(); i += 4)
                if (memcmp(m + i, g_cam_blended_img.data() + i, 4) == 0 && memcmp(m + i, g_exact_cam_img.data() + i, 4) != 0)
                    memcpy(m + i, g_exact_cam_img.data() + i, 4);
        }
        for (int i = 0; i < 16; i++) st32(GD(0x104B45C0) + kJ3dCamWords[i], g_exact_j3d_words[i]);
        if (window_exact_on())
            for (int i = 0; i < kWindowWords; i++)
                if (ld32(window_ea() + 4 * i) == g_blended_window[i]) st32(window_ea() + 4 * i, g_exact_window[i]);
    }
    if (!g_models_before.empty()) g_models_before.clear();
    fader_between_passes();
    perf::game_frame(g_phase > 0, enabled());  // (g_phase > 0: the pass that ended was an in-between pass)
    fx_pass_start();
    kankyo_pass_start();
    if (enabled() && !g_hold_next) fx_anm_settle(c);  // (a logic pass follows)
    ss::service(c);  // save states: exact values are back in guest memory, all other threads idle
    interp::NativeResumeBoundaryIssuer::after_service(c); // before any resumed native/game service
    mods::cheats_service();
    mods::shop_ship_service();  // the ships' way back to the sea (mods/shop_ship.h)
    player_models::service();  // a GameCube player model over HD Link for the save file played (mods/player_models.h)
    link_appearance::service();  // Link's colours for the save file played, nothing when none are chosen (mods/link_appearance.h)
#ifdef WWHD_VR
    vr::test_env::service();  // the Forsaken Fortress VR test environment (docs/VR_TEST_ENVIRONMENT.md)
#endif
    // the item ring: its equip, the game's pace while open (full logic passes), the ring drawn
    mods::item_ring_service(c, !enabled() || !g_hold_next);
    mods::context_touch_service();  // tests: the context buttons' assets export (WWHD_CONTEXT_ASSETS)
    mods::hud_service(c);  // the boost bar and climb wheel fade out over the game's menus, events, messages; the
                           // item menu's focus watch and #336 stop-gap (hud_gate.cpp)
    const bool was_fast_forward = mods::fast_forward_active();
    mods::fast_forward_service();
    const bool ff_transition = was_fast_forward != mods::fast_forward_active();
#ifdef WWHD_VR
    // the VR menu (docs/VR_MENU.md): the game paused. Each pass is a hold pass at the current step, drawn exactly and
    // recorded (no logic, timers, input or effects advance: the hold pass's skips), so the head and the menu keep
    // moving; the next logic pass then follows a record pass, as after any step
    // (2026-11-28) a standalone headset taken off: the held passes still drew a whole frame each, with the app in the
    // background and its window gone, until the GPU was lost. Three passes, so the record worker is stopped at a swap
    // (backend.cpp record_worker_pause_service), then nothing until the app is back. Here, on the game thread: no lock held
    {
        static int backgroundPasses = 0;
        if (!vr::app_background()) backgroundPasses = 0;
        else if (vr::wanted() && ++backgroundPasses > 3)
            while (vr::app_background()) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (vr::game::menu_pause_pass()) {
        g_passes++;
        g_hold = true;
        g_hold_frame = true;
        g_phase = g_step_n = 1;  // (record_pass(): exact)
        g_record_logic = false;
        g_record_passes++;
        {
            PassTimer timer(2);
            f_0203593C_orig(c);
        }
        g_hold_frame = false;
        g_hold = false;
        g_phase = 0;
        g_hold_next = false;
        g_previous_record = true;
        g_exact_step = false;
        return;
    }
#endif
    g_passes++;
    // test aid: WWHD_INTERP_AT_STEP=n switches interpolation on after n frames
    static uint64_t passes = 0;
    static const uint64_t at = getenv("WWHD_INTERP_AT_STEP") ? strtoull(getenv("WWHD_INTERP_AT_STEP"), nullptr, 10) : 0;
    if (at && ++passes == at) set_enabled(true);
#if WWHD_DECOMP
    // true 60 Hz logic (WWHD_T60_STEPS=N): its steps are the passes of frame interpolation at 30 N fps
    if (const int want = t60::wants_fps(); want && (!g_on.load(std::memory_order_relaxed) || fps() != want)) {
        LOG("[t60] %d steps per 30 Hz frame: frame interpolation at %d fps", t60::selected_n(), want);
        set_fps(want);
        set_enabled(true);
    }
#endif
    if (ff_transition) restart_fast_forward_pacing(mods::fast_forward_active());
    log_paced_start();
#ifdef WWHD_VK_SMOOTH
    gfxvk::frame_breakdown::game_pass(g_hold_next, g_phase);  // (gfx/vulkan/frame_breakdown.h)
#endif
    paced_pass_start();
    game_hooks::new_pass();
    if (ff_transition) {
        for (auto& p : g_prev) p = Prev{};
        g_models.clear();
        g_record_passes += 8;
        g_hold_next = false;
        g_phase = 0;
        g_step_n = 1;
        g_steps40 = 0;
        g_frac40 = {};
        fx_ss_reset();
        reticle_reset();
    }
    if (!g_hold_next) apply_vr_frame_mode();  // (VR: vr.frameRate, at a step's start)
    if (!enabled() || !g_hold_next) {
        threads::sync_loads_wait(g_logic_steps + 1);  // (test aid WWHD_TEST_SYNC_LOADS: loads complete between frames)
        g_logic_steps++;
        test_aids::logic_step(g_logic_steps);
        mods::play_context_step();  // once per full logic step (the context buttons' reading)
        game_progress::service(c);  // built-in Game progress: the count of the save in play (off: nothing read)
        achievements::service(c);   // built-in Achievements: the check once a second, the pop-up (off: nothing read)
    }
    if (!enabled()) {
        g_hold_next = false;
        g_phase = 0;
        g_step_n = 1;
        {
            PassTimer timer(0);
#if WWHD_DECOMP
            t60::pass_begin(false, false, 0, 1, g_logic_steps);
            t60::draw::pass_start(g_passes);
#endif
            g_in_frame = true;
            CHEAPIB(frame_begin(false, false));
            DRAWOFF(frame_begin(false));
            f_0203593C_orig(c);
            CHEAPIB(frame_end(false, false));
            DRAWOFF(frame_end());
            g_in_frame = false;
            passlog::end_pass(g_passes, g_logic_steps, false, 0, 1, pass_t(), (double)g_logic_steps - 1.0 + pass_t());
        }
        static unsigned stats_steps = 0;
        if (pass_stats() && ++stats_steps % 300 == 0) LOG("[interp]%s", pass_cpu_report().c_str());
        return;
    }
    static uint64_t frames = 0;  // passes drawn with interpolation on (frames per step in the log)
    frames++;
    {
        std::lock_guard<std::mutex> lk(g_ubo_mu);
        g_ubo_done.clear();  // (an update of the last pass the job never got to)
    }
    if (g_hold_next) {
        // hold pass: the per-frame function runs, but its children only per kHoldRun and the loop
        // body draws without logic (blended at pass_t() before the record pass)
        g_phase++;
        g_hold = true;
        g_hold_frame = true;
        PassTimer timer(record_pass() ? 2 : 1);
        if (record_pass()) {
            g_record_passes++;
            if (g_step40) g_frac40.record();
        }
#if WWHD_DECOMP
        t60::pass_begin(true, true, g_phase, g_step_n + 1, g_logic_steps);  // (a step of true 60, or a plain in-between pass)
        t60::draw::pass_start(g_passes);
        // (a step of true 60: its converted processes execute on this pass and see the exact values; the blends go in
        // when the play scene's draw starts, interp_fx.cpp fx_hold_blend_deferred)
        if (!record_pass()) {
            if (t60::sub_step()) fx_hold_blend_deferred(pass_t());
            else fx_hold_blend(pass_t());
        }
#else
        if (!record_pass()) fx_hold_blend(pass_t());  // the effects blended at logic time, at this pass's fraction
#endif
        // test aid WWHD_TEST_LOAD_QUIET=mask (savestate.h test_load_quiet): in the named phases
        // of a followed stage change the in-between passes skip the per-frame function. Run, the cliff state's portable
        // load held its seeds over 36 30 Hz frames at N 1 and 35 with in-between passes (N 2, or N 1 with frame
        // interpolation on), every load of a pair one frame shorter in B (wf1: Link's procedure 40 at 457 in A, 455 in
        // B). The frame is gained on the in-between passes of phase 1 (the old stage's fade-out / teardown): quiet there
        // (mask 1 or 3) B holds 36 as A; quiet in phase 2 only it still holds 35. Not the hold-capable children 8-14
        // (each held: 35), nor the audio or loader threads (idle at every step boundary in B; waited for in A: still 36).
        bool quiet = ss::test_load_quiet();
#if WWHD_DECOMP
        // true 60 (pot route pairs): at N > 1 a pass that is a step of true 60
        // (t60::sub_step: a logic step before the frame's tick30 step) is no in-between pass of the load: it must run.
        // The stage change of the pot route's void-out is requested on frame 325's first step; frame 326 still runs at
        // N (the 30 Hz fallback starts with 327), and the aid skipped its earlier step(s): Link ran dt 1/N of the frame
        // (y 439.06 / A 437.50 at N 2) and stayed a part frame behind until the load (pos 34.06 @352 N 2, 67.5 N 4).
        // Only the hold / fallback passes (no logic) are skipped. Negative control WWHD_TEST_LOAD_QUIET_NEGCTRL=1.
        static const bool quiet_nc = [] { const char* e = getenv("WWHD_TEST_LOAD_QUIET_NEGCTRL"); return e && e[0] == '1'; }();
        if (quiet && !quiet_nc && t60::sub_step()) quiet = false;
#endif
        if (quiet) {
            static uint64_t skipped = 0;
            if (++skipped <= 3 || skipped % 50 == 0)
                LOG("[test] WWHD_TEST_LOAD_QUIET: in-between pass %llu of a stage load skipped (step %llu, %llu so far)",
                    (unsigned long long)g_passes, (unsigned long long)g_logic_steps, (unsigned long long)skipped);
        }
        g_in_frame = true;
        if (!quiet) {
            CHEAPIB(frame_begin(true, true));
            DRAWOFF(frame_begin(true));
            f_0203593C_orig(c);
            CHEAPIB_MODELS(replay(c));
            CHEAPIB(frame_end(true, true));
            DRAWOFF(frame_end());
        }
        g_in_frame = false;
        passlog::end_pass(g_passes, g_logic_steps, true, g_phase, g_step_n + 1, pass_t(), (double)g_logic_steps - 1.0 + pass_t());
        g_hold_frame = false;
        after_pass(g_phase);
        g_hold = false;
        return;
    }
    g_phase = 0;
    g_step_n = plan_step();
    // a step without an in-between frame (40 fps): its logic pass is also its record pass (blended:
    // its records count from the next pass on)
    g_record_logic = g_step_n == 0;
    if (g_record_logic) {
        if (g_exact_step) g_record_passes++;
        else g_record_pending = true;
        g_previous_record = true;
    }
    {
        PassTimer timer(0);
#if WWHD_DECOMP
        t60::pass_begin(true, false, 0, g_step_n + 1, g_logic_steps);  // (true 60: the tick30 step)
        t60::draw::pass_start(g_passes);
#endif
        g_in_frame = true;
        CHEAPIB(frame_begin(false, true));
        DRAWOFF(frame_begin(false));
        f_0203593C_orig(c);  // logic pass (the loop body hook marks it)
        CHEAPIB_MODELS(logic_done());
        CHEAPIB(frame_end(false, true));
        DRAWOFF(frame_end());
        g_in_frame = false;
        passlog::end_pass(g_passes, g_logic_steps, false, 0, g_step_n + 1, pass_t(), (double)g_logic_steps - 1.0 + pass_t());
    }
    g_record_logic = false;
    after_pass(0);  // g_hold_next: an in-between pass follows (always, unless paced)
    static uint64_t n = 0, t0 = timebase::now(), f0 = 0;
    if (++n % 300 == 0) {
        uint64_t t = timebase::now();
        if (performance_reports())
            LOG("[interp] %.1f logic steps/s (%s, %.2f frames per step); models per step: %.1f blended, %.1f new, %.1f cut (%.2f hidden joints shown)%s",
                300.0 * timebase::kTicksPerSec / (double)(t - t0), mode_name(), (frames - f0) / 300.0, g_mstats.blended / 300.0,
                g_mstats.fresh / 300.0, g_mstats.cut / 300.0, g_mstats.shown / 300.0, pass_cpu_report().c_str());
        t0 = t;
        f0 = frames;
        g_mstats.blended = g_mstats.fresh = g_mstats.cut = g_mstats.shown = 0;
        for (auto it = g_models.begin(); it != g_models.end();)  // models no longer drawn
            it = it->second.pass + 2 < g_record_passes ? g_models.erase(it) : std::next(it);
        // (loop_spin_model) the emblems not drawn for a while are forgotten (their models freed, the address reused)
        for (auto it = g_loopSpinModels.begin(); it != g_loopSpinModels.end();)
            it = it->second + 30 < g_record_passes ? g_loopSpinModels.erase(it) : std::next(it);
        if (g_spin.steps) {
            static int logged = 0;
            if (logged++ < 40)
                LOG("[interp] spins in place (300 steps): %llu blended model steps (%zu sun emblems seen), the largest turn "
                    "a step %.1f degrees, %llu loops kept forward", (unsigned long long)g_spin.steps, g_loopSpinModels.size(),
                    g_spin.maxDeg, (unsigned long long)g_spin.resets);
            g_spin = {};
        }
    }
}
// (loop_spin_model) the sun emblems' draw wrapped through the dispatch table: their models named for the blends
namespace interp {
void install_loop_spin_wrap() {
    if (!loop_spin_on()) {
        LOG("[interp] sun emblem rays: blended as before (WWHD_INTERP_LOOP_SPIN=0)");
        return;
    }
    const uint32_t at = GC(0x02395ED4);  // daObjSwlight::Act_c::_draw
    g_swlightDrawOrig = dispatch::lookup(at);
    if (!g_swlightDrawOrig) {
        LOG("[interp] sun emblem rays: their draw (%08X) not found: blended as before", at);
        return;
    }
    dispatch::set(at, swlight_draw);
    if (dispatch::lookup(at) != swlight_draw) {
        LOG("[interp] sun emblem rays: their draw (%08X) could not be wrapped: blended as before", at);
        g_swlightDrawOrig = nullptr;
        return;
    }
    LOG("[interp] sun emblem rays: the spin's loop turned on forward between the steps (WWHD_INTERP_LOOP_SPIN=0: blended)");
}
}  // namespace interp

// The pass whose draw lists are painted. The painter draws a pass's lists (J3DPacket draws: trails,
// sky sprites) after the per-frame function, before the next pass starts (g_passes is still the
// pass's): their hooks take the fraction the pass was drawn at from here.
namespace interp {
namespace {
struct Drawn {
    uint64_t pass = ~0ull;
    float t = 1.0f;
    bool record = false, record_blended = false;
    int phase = 0;                       // (WWHD_DUMP_PASS: dump_pass_take)
    uint64_t step = 0;
    bool interp = false;
} g_drawn;
void note_drawn() {
    g_drawn = Drawn{g_passes, pass_t(), record_pass(), record_blended(), g_hold ? g_phase : 0, g_logic_steps, enabled()};
    mods::hud_drawn(g_drawn.t, g_logic_steps, interp_on());  // (the mod HUDs of this frame)
}
}  // namespace
// blend fraction of the pass being drawn or painted (1: exact, or interpolation off)
float display_t() {
    if (!enabled()) return 1.0f;
    if (g_in_frame) return pass_t();
    return g_drawn.pass == g_passes ? g_drawn.t : 1.0f;
}
// the pass being drawn or painted is the step's record pass (exact, the next step's "before")
bool display_record() {
    if (!enabled()) return false;
    if (g_in_frame) return record_pass();
    return g_drawn.pass == g_passes && g_drawn.record;
}
// the pass being drawn or painted is a 40 fps blended record pass (record_blended); its records are
// stamped display_record_stamp()
bool display_record_blended() {
    if (!enabled()) return false;
    if (g_in_frame) return record_blended();
    return g_drawn.pass == g_passes && g_drawn.record_blended;
}
uint64_t display_record_stamp() { return g_record_passes + (display_record_blended() ? 1 : 0); }
// test aid WWHD_DUMP_PASS (gfx/capture_schedule.h pass_select): which pass's image a swap shows. The game copies the TV
// color buffer to its scan buffer AFTER the swap (lr 0274C288; the DRC's copy, 0274C2B0, comes before it), outside the
// per-frame function, so the TV image a swap presents is the render of the pass before (one pass of latency, at every
// rate and with interpolation off alike). g_scan_tv is the drawn record (note_drawn) of the pass whose render the last
// TV copy took; the swap names that one. (The _drc.png dump of the same swap is a pass newer.)
static Drawn g_scan_tv;
// at GX2CopyColorBufferToScanBuffer (gx2_core.cpp): target 1 = TV. WWHD_DUMP_PASS_TRACE=n also logs the first n copies.
void dump_pass_copy(uint32_t lr, uint32_t target) {
    if (target == 1) g_scan_tv = g_drawn;
    static int trace = getenv("WWHD_DUMP_PASS_TRACE") ? atoi(getenv("WWHD_DUMP_PASS_TRACE")) : 0;
    if (trace > 0 && trace--)
        LOG("[interp] dump pass: copy to scan %u from lr=%08X at step %llu pass %llu (in frame %d, hold %d, phase %d), "
            "drawn: step %llu pass %llu phase %d record %d",
            target, lr, (unsigned long long)g_logic_steps, (unsigned long long)g_passes, (int)g_in_frame, (int)g_hold, g_phase,
            (unsigned long long)g_drawn.step, (unsigned long long)g_drawn.pass, g_drawn.phase,
            (int)g_drawn.record);
}
// true once per TV image (the copied pass) that is the record pass (want -1; with interpolation off when it drew: its
// only pass) or pass `want` of its step; *step = its logic step.
bool dump_pass_take(int want, uint64_t* step) {
    static uint64_t taken = ~0ull;
    static int trace = getenv("WWHD_DUMP_PASS_TRACE") ? atoi(getenv("WWHD_DUMP_PASS_TRACE")) : 0;
    const Drawn& d = g_scan_tv;
    if (trace > 0 && trace--)
        LOG("[interp] dump pass: swap at step %llu pass %llu (in frame %d, hold %d, phase %d); TV image: step %llu pass %llu "
            "phase %d record %d interp %d (last drawn pass %llu)",
            (unsigned long long)g_logic_steps, (unsigned long long)g_passes, (int)g_in_frame, (int)g_hold, g_phase,
            (unsigned long long)d.step, (unsigned long long)d.pass, d.phase, (int)d.record, (int)d.interp,
            (unsigned long long)g_drawn.pass);
    if (d.pass == ~0ull || d.pass == taken) return false;
    const bool due = !d.interp ? want <= 0 : want < 0 ? d.record : d.phase == want;
    if (!due) return false;
    taken = d.pass;
    *step = d.step;
    return true;
}
}  // namespace interp

// main loop body (inside the per-frame function): logic pass -> camera drawn blended;
// hold pass -> only fapGm_Execute, whose logic parts are skipped (hooks below); blended hold
// passes draw the camera blended too
extern "C" void hook_025F172C(Cpu* c) {
    using namespace interp;
    if (g_hold_frame) {
        g_blend_draw = blended_hold();
        f_025D42EC(c);
        note_drawn();
        g_blend_draw = false;
        return;
    }
    g_logic_pass = enabled() && !g_exact_step;  // (an exact step draws like interpolation off)
    g_blend_draw = g_logic_pass;
    f_025F172C_orig(c);
    note_drawn();
    g_logic_pass = false;
    g_blend_draw = false;
}

// children of the per-frame function on hold passes: run (bit set) or skip.
// debug: WWHD_HOLD_RUN=mask overrides the default
// Only calls made directly by the per-frame function (return address inside 0203593C..02035A78) are
// held back; the same functions are also called from elsewhere (e.g. 025EE048 as a getter inside
// drawing code), and those calls must always run.
static Cpu* g_hold_child_cpu = nullptr;
static bool called_from_frame_function() {
    // the per-frame function, in this build (runtime/include/guest_addr.h)
    static const uint32_t lo = GC(0x0203593C), hi = GC(0x02035A78);
    uint32_t lr = g_hold_child_cpu ? g_hold_child_cpu->lr : 0;
    return lr > lo && lr < hi;
}
static bool hold_skip_child(int i) {
    // children 8-10 and 12-14 (after the loop body: frame setup, lighting, display) run; 1, 4, 5 (HD
    // menus and systems), 7 and 11 are held (interp_hold.h).
    // Child 11 (027199C0 -> dMesg_core_c::update 025F77B0) is the message manager's frame end: the
    // message frame counter and the button glyph timers of message boxes; run on every pass, the glyph
    // animations played 2x/4x/8x too fast at 60/120/240 fps. Child 7 (0270870C, hdSceneBoot_c::execute, called while the boot
    // scene exists) plays the start-up loading screen (Boot_00: its parts' states and animations);
    // run on every pass it played 2x/4x/8x too fast at 60/120/240 fps (issue #300). Its draw (the
    // scene's draw delegate) still runs on every pass.
    // Child 0 always runs: it only reads a system state, and a non-zero result makes the per-frame
    // function skip the whole frame (a skipped call would leave its argument, a pointer, in r3, so
    // hold passes drew nothing and every step was shown twice).
    // Also run: 2-3 (025EE048/02756170: heap setup the drawing needs) and 6 (0273841C: clears the
    // light counts of the HD light manager at *101F8A20 (+0x10..+0x1C), which dKy_setLight (child 8)
    // fills via 0273862C and child 9 hands to the renderer; held, every point light was added a
    // second time on hold passes: candle light twice as bright on every other frame at 60 fps).
    static const uint32_t run = getenv("WWHD_HOLD_RUN") ? (uint32_t)strtoul(getenv("WWHD_HOLD_RUN"), nullptr, 0) : interp::hold::kDefaultRunMask;
    return interp::g_hold_frame && !interp::hold::runs_on_hold(run, i) && called_from_frame_function();
}
// debug: WWHD_INTERP_FADER_TRACE=n logs n changes of the HD display's fader object (*101F86B4 +0x440,
// the stage fade dOvlpFd_startFadeInHD starts): which per-frame child, or the time between passes
// (painter), changed which words
namespace {
int g_fader_trace = getenv("WWHD_INTERP_FADER_TRACE") ? atoi(getenv("WWHD_INTERP_FADER_TRACE")) : 0;
uint32_t g_fader_words[64];
uint32_t fader_object() {
    const uint32_t d = ld32(GD(0x101F86B4));
    return d >= 0x10000000 && d < 0x50000000 ? ld32(d + 0x440) : 0;
}
void fader_snap() {
    const uint32_t f = fader_object();
    for (int i = 0; i < 64; i++) g_fader_words[i] = f >= 0x10000000 && f < 0x50000000 ? ld32(f + 4 * i) : 0;
}
void fader_diff(const char* who) {
    const uint32_t f = fader_object();
    if (f >= 0x10000000 && f < 0x50000000 && g_fader_trace > 0) {
        std::string o;
        for (int i = 0; i < 64; i++) {
            const uint32_t w = ld32(f + 4 * i);
            if (w == g_fader_words[i]) continue;
            char b[48];
            snprintf(b, sizeof b, " +%02X:%08X->%08X", 4 * i, g_fader_words[i], w);
            o += b;
        }
        if (!o.empty()) {
            g_fader_trace--;
            LOG("[fader] step %llu pass %llu %s %s (%08X):%s", (unsigned long long)interp::g_logic_steps, (unsigned long long)interp::g_passes,
                interp::g_hold ? "hold" : "logic", who, f, o.c_str());
        }
    }
    fader_snap();
}
struct FaderWatch {
    const char* who;
    explicit FaderWatch(const char* w) : who(w) { if (g_fader_trace > 0) fader_diff("before"); }
    ~FaderWatch() { if (g_fader_trace > 0) fader_diff(who); }
};
}  // namespace
static void fader_between_passes() { if (g_fader_trace > 0) fader_diff("between passes (painter)"); }
extern "C" void hook_02032FE8(Cpu* c) { FaderWatch fw("child 0"); g_hold_child_cpu = c; if (!hold_skip_child(0)) f_02032FE8_orig(c); }
extern "C" void hook_020357CC(Cpu* c) { FaderWatch fw("child 1"); g_hold_child_cpu = c; if (!hold_skip_child(1)) f_020357CC_orig(c); }
extern "C" void hook_025EE048(Cpu* c) { FaderWatch fw("child 2"); g_hold_child_cpu = c; if (!hold_skip_child(2)) f_025EE048_orig(c); }
extern "C" void hook_02756170(Cpu* c) { FaderWatch fw("child 3"); g_hold_child_cpu = c; if (!hold_skip_child(3)) f_02756170_orig(c); }
extern "C" void hook_02617AF4(Cpu* c) {
    FaderWatch fw("child 4");
    g_hold_child_cpu = c;
#if WWHD_DECOMP
    // (true 60: the HD input manager on every step; its frame counts on the frame's first step, decomp
    // d/hd_input_ctrl.cpp; the frame's later in-between steps are hold passes)
    if (t60::first_step() || t60::sub_step()) { f_02617AF4_orig(c); return; }
#endif
    if (!hold_skip_child(4)) f_02617AF4_orig(c);
}
extern "C" void hook_02614F74(Cpu* c) {
    FaderWatch fw("child 5");
    g_hold_child_cpu = c;
#if WWHD_DECOMP
    // (true 60: the input event manager on the pass that runs the frame-level work, before the play
    // scene as in the original frame; at N > 1 with WWHD_T60_SCENE_FIRST the frame's first step, an in-between pass.
    // The decompiled per-frame function calls it once per 30 Hz frame there, decomp hd/hd_sys_t60.h)
    if (t60::frame_work_hold_pass()) { f_02614F74_orig(c); return; }
#endif
    if (!hold_skip_child(5)) f_02614F74_orig(c);
}
extern "C" void hook_0273841C(Cpu* c) { FaderWatch fw("child 6"); g_hold_child_cpu = c; if (!hold_skip_child(6)) f_0273841C_orig(c); }
extern "C" void hook_0270870C(Cpu* c) { FaderWatch fw("child 7"); g_hold_child_cpu = c; if (!hold_skip_child(7)) f_0270870C_orig(c); }
namespace interp { void light_trace_add(const char* fmt, ...); }
// dKy_setLight (child 8, every pass) keeps state across calls: the candle flicker target (static,
// smoothed with cLib_addCalc2 toward a random value per call), the eflight target and the main
// light position (lightStatusPt->mPos, cLib_addCalc). On hold passes it would smooth a second time
// per logic step (light changing on every drawn frame, with a different amplitude than at 30 fps).
// The state from before the logic pass's call is put back first, so with the random numbers
// replayed (interp_fx.cpp) the hold pass gets exactly the logic pass's light.
namespace {
const uint32_t kSetLightTarget = GD(0x101E8EC8), kSetLightEfTarget = GD(0x101E8ECC), kLightStatusPt = GD(0x101E8CC8);
struct SetLightState {
    uint64_t step = ~0ull;
    uint32_t target, ef_target, status, pos[3];
} g_setlight;
}  // namespace
extern "C" void hook_0255E854(Cpu* c) {
    FaderWatch fw("child 8");
    g_hold_child_cpu = c;
    if (hold_skip_child(8)) return;
    if (interp::enabled() && called_from_frame_function()) {
        SetLightState& s = g_setlight;
        uint32_t st = ld32(kLightStatusPt);
        if (!interp::g_hold_frame) {
            s.step = interp::g_logic_steps;
            s.target = ld32(kSetLightTarget);
            s.ef_target = ld32(kSetLightEfTarget);
            s.status = st;
            for (int i = 0; i < 3; i++) s.pos[i] = st ? ld32(st + 4 * i) : 0;
        } else if (s.step == interp::g_logic_steps && s.status == st) {
            st32(kSetLightTarget, s.target);
            st32(kSetLightEfTarget, s.ef_target);
            for (int i = 0; i < 3 && st; i++) st32(st + 4 * i, s.pos[i]);
        }
    }
    f_0255E854_orig(c);
    uint32_t st = ld32(GD(0x101E8CC8));  // lightStatusPt
    interp::light_trace_add(" setLight t%.2f r%u p(%.1f,%.1f,%.1f)", ldf32(GD(0x101E8EC8)), st ? ld8(st + 0x18) : 0, st ? ldf32(st) : 0.0,
                            st ? ldf32(st + 4) : 0.0, st ? ldf32(st + 8) : 0.0);
}
extern "C" void hook_02738438(Cpu* c) {
    FaderWatch fw("child 9");
    g_hold_child_cpu = c;
    if (hold_skip_child(9)) return;
    uint32_t o = c->r[3];
    interp::light_trace_add(" hdl[%08X %08X %08X %08X]", ld32(o + 0x10), ld32(o + 0x14), ld32(o + 0x18), ld32(o + 0x1C));
    f_02738438_orig(c);
}
namespace interp { void shadow_cascades_launch(); }
// child 10 starts the shadow cascade job (shadow_cascades_launch)
extern "C" void hook_0278FEBC(Cpu* c) {
    FaderWatch fw("child 10");
    g_hold_child_cpu = c;
    if (hold_skip_child(10)) return;
    interp::shadow_cascades_launch();
    f_0278FEBC_orig(c);
}
extern "C" void hook_027199C0(Cpu* c) { FaderWatch fw("child 11"); g_hold_child_cpu = c; if (!hold_skip_child(11)) f_027199C0_orig(c); }
extern "C" void hook_02618940(Cpu* c) { FaderWatch fw("child 12"); g_hold_child_cpu = c; if (!hold_skip_child(12)) f_02618940_orig(c); }
// Child 13 (02728A74) advances the HD display's fader (the stage fades) on every pass it runs, so
// they ran 2x/4x/8x too fast with frame interpolation (a 26-frame stage fade-in: 0.22 s at 120 fps
// instead of 0.87 s). Gated (interp_fade.h fader_call): advanced once per logic step, shown at the
// pass's fraction. Fader object: *101F86B4 (the display) +0x440.
// debug: WWHD_INTERP_FADER=0 turns the gate off
extern "C" void hook_02728A74(Cpu* c) {
    FaderWatch fw("child 13");
    g_hold_child_cpu = c;
#if WWHD_DECOMP
    // probe WWHD_T60_FADE_PROBE=path (opt-in): one line per call of child 13 in both arms (also
    // with frame interpolation off), before and after: logic step, pass, t60 frame / first / tick30, hold, the HD
    // fader's three words and the manager's start delay; the stage-change fade-out's frame count from the request on
    struct FadeProbe {
        FILE* f = nullptr;
        uint32_t w0[4] = {0, 0, 0, 0};
        FadeProbe() {
            static FILE* out = [] { const char* p = getenv("WWHD_T60_FADE_PROBE"); return p ? fopen(p, "w") : nullptr; }();
            f = out;
            if (!f) return;
            const uint32_t fo = fader_object();
            if (fo < 0x10000000 || fo >= 0x50000000) { f = nullptr; return; }
            for (int i = 0; i < 3; i++) w0[i] = ld32(fo + 4 * i);
            w0[3] = ld32(ld32(GD(0x101F86B4)) + 0x448);
        }
        ~FadeProbe() {
            if (!f) return;
            const uint32_t fo = fader_object();
            fprintf(f, "%llu %llu %u %u %u %d %08X %08X %08X %u > %08X %08X %08X %u\n", (unsigned long long)interp::g_logic_steps,
                    (unsigned long long)interp::g_passes, wwhd_t60_frame, wwhd_t60_first, wwhd_t60_tick30, interp::g_hold_frame ? 1 : 0,
                    w0[0], w0[1], w0[2], w0[3], ld32(fo), ld32(fo + 4), ld32(fo + 8), ld32(ld32(GD(0x101F86B4)) + 0x448));
            fflush(f);
        }
    } fade_probe;
#endif
    if (hold_skip_child(13)) return;
    static const bool off = getenv("WWHD_INTERP_FADER") && !atoi(getenv("WWHD_INTERP_FADER"));
    const uint32_t f = fader_object();
    if (!interp::enabled() || off || !called_from_frame_function() || f < 0x10000000 || f >= 0x50000000) {
        f_02728A74_orig(c);
        return;
    }
    // (the start delay, +0x448 of the fader manager, counts down once per logic step too)
    static const bool wipe_off = getenv("WWHD_INTERP_WIPE_FADE") && !atoi(getenv("WWHD_INTERP_WIPE_FADE"));
    const uint32_t mgr = ld32(GD(0x101F86B4));
    const uint32_t delay = ld32(mgr + 0x448);
    static interp::fade::FaderGate gate;
    interp::fade::Fader v;
    for (int i = 0; i < 3; i++) v.w[i] = ld32(f + 4 * i);
    auto put = [&](const interp::fade::Fader& x) { for (int i = 0; i < 3; i++) st32(f + 4 * i, x.w[i]); };
    interp::fade::fader_call(gate, interp::g_logic_steps, !interp::g_hold_frame, interp::pass_t(), v, [&](interp::fade::Fader& x) {
        put(x);
        f_02728A74_orig(c);
        for (int i = 0; i < 3; i++) x.w[i] = ld32(f + 4 * i);
    });
    put(v);
    for (int i = 0; i < 3; i++)
        if (v.w[i] != gate.after.w[i]) interp::exact_after_pass(f + 4 * i, gate.after.w[i], 4);
    if (interp::g_hold_frame && !wipe_off) st32(mgr + 0x448, delay);
    // debug: WWHD_INTERP_FADE_PASSES=n logs n passes' shown fades (the task fader's words, the colour
    // fade of l_graphics) while a fade is on screen
    static int passes = getenv("WWHD_INTERP_FADE_PASSES") ? atoi(getenv("WWHD_INTERP_FADE_PASSES")) : 0;
    if (passes > 0) {
        const uint32_t g = GD(0x101F4808);
        const uint32_t col = ld32(g + 0x14);
        if ((v.w[0] != 0 && v.w[0] != 1) || (v.w[2] & 0xFF) || (col & 0xFF) || ld8(g + 0x1F) || ld8(GD(0x101D616C))) {
            passes--;
            const uint32_t w = GD(0x101D6160);
            LOG("[fadepass] step %llu pass %llu %s t %.3f task %08X %08X %08X delay %u | gph fade %u rate %.4f speed %.4f col %08X | gc on %u rate %.4f speed %.4f",
                (unsigned long long)interp::g_logic_steps, (unsigned long long)interp::g_passes, interp::g_hold_frame ? "hold " : "logic",
                interp::pass_t(), v.w[0], v.w[1], v.w[2], ld32(mgr + 0x448), ld8(g + 0x1F), (float)ldf32(g + 8),
                (float)ldf32(g + 0xC), col, ld8(w + 0xC), (float)ldf32(w), (float)ldf32(w + 4));
        }
    }
}
extern "C" void hook_02039834(Cpu* c) { FaderWatch fw("child 14"); g_hold_child_cpu = c; if (!hold_skip_child(14)) f_02039834_orig(c); }


// logic parts of fpcM_Management / fapGm_Execute, skipped on hold passes
// debug: WWHD_INTERP_RUN=mask runs selected parts on hold passes too
// (1 execute, 2 delete, 4 priority, 8 create, 16 fapGm_After, 32 counter, 64 HD UI screens)
static bool skip(int bit) {
    static const int run = getenv("WWHD_INTERP_RUN") ? atoi(getenv("WWHD_INTERP_RUN")) : 0;
    return interp::g_hold && !(run & bit);
}
static bool g_in_execute = false;  // inside fpcEx_Handler (actor Execute): logic, not drawing
namespace mods { void after_execute(Cpu* c, uint32_t execute_fn); }  // mods/turbo.cpp
namespace editor { void logic_service(Cpu* c); void camera_service(Cpu* c, bool logic_pass); }  // editor/editor_game.cpp: the world editor (live actors, fly camera)
extern "C" void hook_025DE788(Cpu* c) {
    if (skip(1)) {
#if WWHD_DECOMP
        if (t60::sub_step()) {  // true 60's sub-step: the converted processes execute (fpcEx_Execute's rate gate)
            g_in_execute = true;
            f_025DE788_orig(c);
            g_in_execute = false;
        }
#endif
        return;
    }
    interp::record_executed_step();
    g_in_execute = true;
    uint32_t execute_fn = c->r[3];
    if(!interp::g_hold_frame)guestmods::maphud::begin_logic(c,1.0/30.0);  // one 30 Hz logic step
    if (!interp::g_hold_frame) mods::instant_text_step();  // instant text (mods/instant_text.cpp)
#ifdef WWHD_VR
    if (!interp::g_hold_frame) vr::game::logic_step_starting();  // (B leaves command mode)
#endif
    dsweep::before_execute(c);  // the setup's actor sweep (WWHD_DSWEEP): its actors do not run their logic
    f_025DE788_orig(c);
    dsweep::after_execute(c);
    if (!interp::g_hold_frame) mods::instant_text_step();
    mods::after_execute(c, execute_fn);  // quick doors / fast scene changes: extra steps (full passes only)
    if (!interp::g_hold_frame) {guestmods::frame(interp::g_logic_steps);guestmods::logic_service(c);editor::logic_service(c);mods::packages::frame(interp::g_logic_steps);}
    if (!interp::g_hold_frame) link_masks::frame();  // the WWHD_LINK_COLOURS test aid (mods/link_masks.h)
    editor::camera_service(c, !interp::g_hold_frame);  // the fly camera: every logic pass
    link_appearance::logic_service(c, !interp::g_hold_frame);  // the colour page's close camera (mods/link_appearance.h)
    if(!interp::g_hold_frame)guestmods::maphud::finish_logic();
    guestmods::draw_frame(c,interp::executed_steps());
    g_in_execute = false;
}
// (true 60, frame-level work on the frame's first step, on by default (WWHD_T60_SCENE_FIRST=0: off): the decomp's fpcM_Management calls the three process handlers on
// the frame's first step only; at N > 1 that step is a hold pass, where these skips held them for the whole frame:
// no process was deleted, re-prioritised or created in any N > 1 frame. The decomp gates the calls itself.)
// On that pass the handlers are logic (their create / delete methods draw random numbers, start sounds, set up models), not
// a redraw: they run marked as an execute (g_in_execute), as on a logic pass, so the hold pass's random-number replay
// (interp_fx.cpp rnd_call: values replayed, seeds kept) and its other draw-only paths leave them alone (an event pair: the
// creates' draws did not advance the seeds, the game's random numbers left A's sequence after the first load and the
// next processes got other ids).
#if WWHD_DECOMP
static bool skip_handler(int bit) { return skip(bit) && !t60::frame_work_hold_pass(); }
struct HandlerAsLogic {
    const bool was = g_in_execute;
    HandlerAsLogic() { if (t60::frame_work_hold_pass() && interp::g_hold) g_in_execute = true; }
    ~HandlerAsLogic() { g_in_execute = was; }
};
#else
static bool skip_handler(int bit) { return skip(bit); }
struct HandlerAsLogic {};
#endif
extern "C" void hook_025DE024(Cpu* c) { if (!skip_handler(2)) { HandlerAsLogic l; f_025DE024_orig(c); } }
extern "C" void hook_025E0EE4(Cpu* c) { if (skip_handler(4)) c->r[3] = 1; else { HandlerAsLogic l; f_025E0EE4_orig(c); } }
extern "C" void hook_025DDCEC(Cpu* c) { if (skip_handler(8)) c->r[3] = 1; else { HandlerAsLogic l; f_025DDCEC_orig(c); } }
extern "C" void hook_025D42C4(Cpu* c) { if (!skip(16)) f_025D42C4_orig(c); }
extern "C" void hook_0200E6EC(Cpu* c) { if (!skip(32)) f_0200E6EC_orig(c); }
// WWHD's addition at the end of fpcM_Management (025DFA58): the HD UI manager (*101F8344) updates
// three of its screens (vtable +0x5C of the objects at +0x214, +0x1EC and +0x1E4; +0x1EC is the TV
// pause screen): state machines and frame-counted layout animations, i.e. logic. Run on every pass,
// they advanced once per drawn frame instead of once per logic step (their fades ran 2x/4x/8x as fast
// at 60/120/240 fps), and the TV pause screen, closed by the menu on a logic pass, reopened itself on
// the next in-between pass (the game still counted as paused until the next logic pass). The menu's
// "back to play" state checks the screen on logic passes only; with 3 or more in-between passes per
// step it always found the screen open again and waited forever: the menu would not close (issues
// #64, #74; #73, no control after an item-get message, looks like the same). Once per logic step, as
// at 30 fps.
extern "C" void f_02715310_orig(Cpu* c);
extern "C" void hook_02715310(Cpu* c) {
    // (the VR text speed-up once here never ran, the message flag it asked being off in HD's conversations, and these
    // screens are not the message windows: it is in the message window's own typing, mods/vr_hooks.cpp hook_026FCC10)
#if WWHD_DECOMP
    // (true 60: the HD layouts' picture; the secondary screens see A's panes, then this step's picture is
    // put up for its draw; t60/t60_ui.h layout_present / layout_exact)
    struct LayoutPicture {
        Cpu* c;
        explicit LayoutPicture(Cpu* cpu) : c(cpu) { t60::ui::layout_exact(c); }
        ~LayoutPicture() { t60::ui::layout_present(c); }
    } picture(c);
    if (t60::ui::steps(t60::ui::kHdUi)) {  // (true 60: converted HD UI screens step on every step; t60/t60_ui.h)
        const float prev = t60::ui::step_enter();
        f_02715310_orig(c);
        t60::ui::step_leave(prev);
        return;
    }
#endif
    if (!skip(64)) f_02715310_orig(c);
    else countdown::refresh(c);
}

// Game Over's state machine is installed in the leaf process's Draw slot, so the
// Execute gate above does not hold it back. An extra draw can request the save
// window and then read its still-idle state before the next scene/UI Execute
// opens it. That commits the default "To Title" choice, even when the player
// subsequently selects Continue, leaving the scene waiting for a title reset.
// This callback only advances logic; the HD UI paints the screen separately.
// Keep its native return value on presentation passes without advancing it.
extern "C" void f_025499A0_orig(Cpu* c);
extern "C" void hook_025499A0(Cpu* c) {
    if (interp::enabled() && interp::g_hold) {
        c->r[3] = 1;
        return;
    }
    f_025499A0_orig(c);
}

namespace interp { bool exact_cull_on(); bool keep_drawn_on(); void edge_draw(const Cpu& call, Cpu* c, uint32_t actor); void actor_keep(uint32_t actor); }
// fopAc_Draw(fopAc_ac_c*): one-shot "not drawn this frame" requests (fopAcStts_NODRAW_e) made by
// the step's logic hold for all passes of the step (interp_nodraw.h; issue #126: in conversations
// the talk camera hides Link on logic frames only, so he flickered at 60/120/240 fps).
// debug: WWHD_INTERP_NODRAW=0 turns this off; WWHD_INTERP_NODRAW_TRACE=n logs n kept requests
extern "C" void f_025D4654_orig(Cpu* c);
static interp::OneShotNoDraw g_nodraw;
extern "C" void hook_025D4654(Cpu* c) {
    const uint32_t actor = c->r[3];
    const uint32_t status_in = ld32(actor + interp::OneShotNoDraw::kStatus);
    // On passes without logic the draw's culling result does not reach the actor: actor_condition
    // (+0x2E4: fopAcCnd_NODRAW, which executes read) keeps what the step's logic pass set. Those passes
    // cull with the camera they draw with (blended), and the record pass with shadow cascades set up
    // after the blended logic pass: at the next step's logic an actor could count as drawn or not
    // drawn where at 30 fps it did not. debug: WWHD_INTERP_EXACT_CULL=0 (as before)
    bool keep_condition = interp::enabled() && interp::g_hold && interp::exact_cull_on();
#if WWHD_DECOMP
    // (true 60: a converted actor's draw on one of its own steps is that step's draw, not a repeat: rule 14)
    if (keep_condition && t60::draw::stepped_this_pass(actor)) keep_condition = false;
#endif
    const uint32_t condition = keep_condition ? ld32(actor + 0x2E4) : 0;
    const Cpu saved = *c;
    // (kept: not drawn by the step's logic pass; or drawn by it, keep_drawn_on: its draw's hand-offs to
    // the next execute happen once per step, as at 30 fps)
    const bool kept = keep_condition && ((condition & 0x04) || interp::keep_drawn_on());
    // (saved before the step's one-shot no-draw request is made again, interp_nodraw.h before_draw;
    // issue #283) debug: WWHD_INTERP_NODRAW=0 turns the requests off
    static const bool off = getenv("WWHD_INTERP_NODRAW") && !atoi(getenv("WWHD_INTERP_NODRAW"));
    const uint32_t want = g_nodraw.before_draw(actor, status_in, interp::g_hold, interp::g_logic_steps, interp::enabled() && !off, kept,
                                               [actor] { interp::actor_keep(actor); });
    if (want != status_in) {
        st32(actor + interp::OneShotNoDraw::kStatus, want);
        static int trace = getenv("WWHD_INTERP_NODRAW_TRACE") ? atoi(getenv("WWHD_INTERP_NODRAW_TRACE")) : 0;
        if (trace > 0) {
            trace--;
            LOG("[interp] step %llu phase %d: actor %08X kept hidden (requested by the step's logic)",
                (unsigned long long)interp::g_logic_steps, interp::g_phase, actor);
        }
    }
#ifdef WWHD_VR
    // VR first person: what Link holds over his head is not drawn (it covered the view); the bit is the game's one-shot
    // request, cleared by this draw, so it is drawn again as soon as he lets go
    if (const uint32_t actor = c->r[3]; vr::game::hides_held_object(actor))
        st32(actor + interp::OneShotNoDraw::kStatus, ld32(actor + interp::OneShotNoDraw::kStatus) | interp::OneShotNoDraw::kNoDraw);
#endif
    const uint32_t keep_drawing = interp::g_keep_drawing;
    if (kept) interp::g_keep_drawing = actor;  // (its models' matrices too: model_calc_before)
    const uint32_t status_seen = ld32(actor + interp::OneShotNoDraw::kStatus);
    if (!dsweep::hide_actor_draw(actor)) f_025D4654_orig(c);
    interp::g_keep_drawing = keep_drawing;
    // debug: WWHD_INTERP_LINK_DRAW_TRACE=path logs every draw of Link: pass, logic step, interpolation on,
    // hold pass, phase, the status the draw saw (fopAcStts_NODRAW_e 0x01000000), the condition it left
    // (fopAcCnd_NODRAW 0x04: not drawn), drawn, the status before this hook and after the draw
    static FILE* link_trace = getenv("WWHD_INTERP_LINK_DRAW_TRACE") ? fopen(getenv("WWHD_INTERP_LINK_DRAW_TRACE"), "w") : nullptr;
    if (link_trace && actor == ld32(GD(0x1046F0B0) + GI(0x5B34))) {
        const uint32_t cond_after = ld32(actor + 0x2E4);
        fprintf(link_trace, "pass %llu step %llu interp %d hold %d phase %d status %08X cond %08X drawn %d in %08X after %08X link %08X\n",
                (unsigned long long)interp::g_passes, (unsigned long long)interp::g_logic_steps, (int)interp::enabled(),
                (int)interp::g_hold, interp::g_phase, status_seen, cond_after, !(cond_after & 0x04), status_in,
                ld32(actor + interp::OneShotNoDraw::kStatus), actor);
        fflush(link_trace);
    }
    if (keep_condition) st32(actor + 0x2E4, condition);
    interp::edge_draw(saved, c, actor);
    dsweep::after_actor_draw(c, actor);  // debug D-sweep (WWHD_DSWEEP), off by default
}

namespace interp {
void nodraw_reset() { g_nodraw.reset(); }
// The pads are read at the end of every frame. JUTGamePad derives "pressed this frame" from
// consecutive reads, so a change first seen on the read after a logic pass would be spent on a pass
// without logic. While interpolating, that read repeats the previous sample (see VPADRead /
// KPADReadEx), so every change reaches the logic exactly once.
void trace_read(const char* who) {
    // debug: WWHD_TRACE_INPUT_PHASE=n logs n controller reads with the pass they happen in
    static int n = getenv("WWHD_TRACE_INPUT_PHASE") ? atoi(getenv("WWHD_TRACE_INPUT_PHASE")) : 0;
    if (n > 0 && enabled()) {
        n--;
        LOG("[interp] %s read: logic_pass=%d hold=%d hold_next=%d", who, g_logic_pass, g_hold, g_hold_next);
    }
}
bool hold_pass() { return g_hold; }
#ifdef WWHD_DECOMP_FAST
// cheapib stage 2 (cheapib_s2_vertex.cpp): a replayed pass's site drawn as its loop body would (blended hold pass)
bool cheapib_blended_hold() { return blended_hold(); }
bool cheapib_set_blend_draw(bool on) { const bool was = g_blend_draw; g_blend_draw = on; return was; }
#endif
// full (30 Hz) logic steps so far: test scenarios run on game time, so frame-time hitches (which
// slow the frame-locked game down) don't shift the input against the game
uint64_t logic_steps() { return g_logic_steps; }
void record_executed_step() { g_executed_steps.fetch_add(1, std::memory_order_relaxed); }
uint64_t executed_steps() { return g_executed_steps.load(std::memory_order_relaxed); }
// pass state for the effect blending (interp_fx.cpp)
bool logic_pass() { return g_logic_pass; }
// inside the loop body of a blended pass (logic pass, or a blended hold pass at 120/240 fps)
bool blend_draw() { return g_blend_draw; }
bool in_execute() { return g_in_execute; }
// record passes so far: the generation of the step-stamped histories (models, effects); at 60 fps
// every hold pass is a record pass
uint64_t hold_pass_count() { return g_record_passes; }
uint64_t pass_count() { return g_passes; }  // every pass (per-pass bookkeeping)
const char* phase_name() { return !enabled() ? "interp off" : g_hold ? "IN-BETWEEN" : g_logic_pass ? "logic" : "other"; }
#if WWHD_DECOMP
// true 60: the game's controller (sead::ControllerManager::calc, at the start of a pass) reads
// the GamePad once per 30 Hz frame, at the start of the pass that runs the frame's first step: with N > 1 an in-between
// pass, whose read is then live; on the frame's other passes it keeps its state (buttons, triggers, sticks)
bool t60_input_pass() {
    if (!enabled()) return true;
    // N = 1: only the read before a logic pass is live; an in-between (hold) pass
    // repeats the previous read (VPADRead repeat, system_stubs.cpp) so a press first seen there is not spent before the
    // logic pass (an input probe: Grandma's event never started with 60 fps interpolation)
    if (t60::selected_n() <= 1) return !g_hold_next;
    return t60::next_pass_first(true, g_hold_next, g_hold_next ? g_phase + 1 : 0, g_step_n + 1);
}
// Load-task order (creates and create-phase work at A's point in the frame): the pass about to begin runs the
// frame's create handlers, i.e. its frame-level work (with WWHD_T60_SCENE_FIRST the frame's first step, at N > 1 an
// in-between pass; else the tick30 logic pass)
bool t60_frame_work_pass() {
    if (!enabled() || t60::selected_n() <= 1 || !wwhd_t60_scene_first) return !g_hold_next || !enabled();
    return t60::next_pass_first(true, g_hold_next, g_hold_next ? g_phase + 1 : 0, g_step_n + 1);
}
// True 60 fps input: the controller reads the GamePad at the start of every pass that runs a logic step
bool t60_input_step() {
    if (!enabled()) return true;
    if (t60::selected_n() <= 1) return !g_hold_next;  // (N = 1, see t60_input_pass)
    return t60::next_pass_step(true, g_hold_next, g_hold_next ? g_phase + 1 : 0, g_step_n + 1);
}
// test aid WWHD_T60_TEST_INPUT_STEP: the controller read's step position in its frame (t60.h)
double input_step_offset() {
    if (!enabled() || t60::selected_n() <= 1) return 0.0;
    return t60::next_pass_step_offset(true, g_hold_next, g_hold_next ? g_phase + 1 : 0, g_step_n + 1);
}
#else
double input_step_offset() { return 0.0; }
#endif
bool repeat_input() {
    static const bool off = getenv("WWHD_INTERP_NO_REPEAT") != nullptr;  // debug
    return enabled() && g_hold_next && !off;
}
}  // namespace interp
#if WWHD_DECOMP
extern "C" __attribute__((visibility("default"))) int wwhd_t60_input_pass() { return interp::t60_input_pass() ? 1 : 0; }
extern "C" __attribute__((visibility("default"))) int wwhd_t60_input_step() { return interp::t60_input_step() ? 1 : 0; }
#endif

// Sound effect starts (JAIZelBasic::seStart core and the mDoAud_* start wrappers). Some sounds are
// started from drawing code (animation-linked effects); an in-between frame only redraws, so a
// sound started there would play a second time. Suppressed while the hold pass draws, so every
// sound starts once, on the logic pass of the 30 fps game's step.
// debug: WWHD_SE_STATS=1 logs calls per second by frame phase every 5 s
// debug: WWHD_SE_TRACE=path logs every start that is not suppressed: logic step, full pass (1/0),
// wrapper index, r4 (the sound id for the seStart wrappers), caller
// a sound start is suppressed on in-between passes; true 60 (decomp build): not from an execute on one of its steps
static bool se_held() {
#if WWHD_DECOMP
    if (t60::sub_step() && g_in_execute) return false;
    if (t60::audio::se_step_logic()) return false;  // (a converted UI system's step: t60/t60_audio.h SE)
#endif
    return interp::g_hold;
}
static void se_trace(int fn, Cpu* c) {
    static FILE* f = getenv("WWHD_SE_TRACE") ? fopen(getenv("WWHD_SE_TRACE"), "w") : nullptr;
    if (!f || se_held()) return;
#if WWHD_DECOMP
    // (step: the 30 Hz frame the step ends; full: the tick30 step)
    fprintf(f, "%llu %d %d %08X %08X\n", (unsigned long long)t60::record_step(interp::g_logic_steps), interp::g_hold ? 0 : 1, fn,
            c->r[4], c->lr);
#else
    fprintf(f, "%llu %d %d %08X %08X\n", (unsigned long long)interp::g_logic_steps, interp::g_hold ? 0 : 1, fn, c->r[4], c->lr);
#endif
    fflush(f);
}
static void se_stat(int fn) {
#if WWHD_DECOMP
    t60::audio::count(se_held() ? t60::audio::kSeHeld : t60::audio::kSeOn, true);  // (WWHD_T60_AUD_STATS)
#endif
    static const bool on = getenv("WWHD_SE_STATS") != nullptr;
    if (!on) return;
    static uint32_t n[7][4];
    int ph = !interp::enabled() ? 0 : interp::g_hold ? 1 : interp::g_logic_pass ? 2 : 3;
    n[fn][ph]++;
    static uint64_t t0 = timebase::now();
    uint64_t t = timebase::now();
    if (t - t0 > 5 * timebase::kTicksPerSec) {
        static const char* fns[7] = {"core", "w1988", "w19CC", "w1A04", "w1A40", "w1A7C", "w1AA4"};
        char buf[700];
        int k = snprintf(buf, sizeof buf, "[se] starts per 5 s [off/in-between/logic/other]:");
        for (int f = 0; f < 7; f++)
            if (n[f][0] + n[f][1] + n[f][2] + n[f][3])
                k += snprintf(buf + k, sizeof buf - k, " %s=%u/%u/%u/%u", fns[f], n[f][0], n[f][1], n[f][2], n[f][3]);
        LOG("%s", buf);
        memset(n, 0, sizeof n);
        t0 = t;
    }
}
extern "C" void hook_0201EBA0(Cpu* c) { se_stat(0); se_trace(0, c); if (se_held()) { c->r[3] = 0; return; } f_0201EBA0_orig(c); }
extern "C" void hook_025E1988(Cpu* c) { se_stat(1); se_trace(1, c); if (se_held()) { c->r[3] = 0; return; } f_025E1988_orig(c); }
extern "C" void hook_025E19CC(Cpu* c) { se_stat(2); se_trace(2, c); if (se_held()) { c->r[3] = 0; return; } f_025E19CC_orig(c); }
extern "C" void hook_025E1A04(Cpu* c) { se_stat(3); se_trace(3, c); if (se_held()) { c->r[3] = 0; return; } f_025E1A04_orig(c); }
extern "C" void hook_025E1A40(Cpu* c) { se_stat(4); se_trace(4, c); if (se_held()) { c->r[3] = 0; return; } f_025E1A40_orig(c); }
extern "C" void hook_025E1A7C(Cpu* c) { se_stat(5); se_trace(5, c); if (se_held()) { c->r[3] = 0; return; } f_025E1A7C_orig(c); }
extern "C" void hook_025E1AA4(Cpu* c) { se_stat(6); se_trace(6, c); if (se_held()) { c->r[3] = 0; return; } f_025E1AA4_orig(c); }

// The sound engine takes its listener from camera_draw. Feeding it the halfway camera as well as the
// exact one makes the listener hop every frame (Doppler/panning wobble: doubled-sounding effects),
// so only the exact camera (record pass, once per logic step) updates it.
// mDoAud_getCameraInfo(eye, viewMtx, id): the sound engine keeps these POINTERS and reads them from
// its own thread (panning/volume of positional sounds such as the waves). The camera's eye and
// j3dSys's view matrix alternate between the halfway and the exact camera at 60 fps, so the engine
// gets private copies instead, refreshed only from the exact camera.
// At 40 fps two steps of three have no exact frame (blended record passes): their camera, drawn
// blended, updates the listener (one update a step, each drawn 3/4 of a step after the previous
// one, as the frames).
// The exact pre-run of a blended logic pass updates it as well, before the engine's step: otherwise
// the engine heard the previous step's camera, after a stage change the loading screen's placeholder
// far away, and dropped a sound started by the new stage's first step (issue #533, interp_listener.h).
extern "C" void hook_025E1B44(Cpu* c) {
    const bool takes = interp::listener_takes_camera(interp::g_cam_blended, interp::g_cam_prerun, interp::record_blended());
#if WWHD_DECOMP
    t60::audio::count(t60::audio::kListener, takes);  // (WWHD_T60_AUD_STATS)
#endif
    if (!takes) return;
    if (!interp::enabled()) {
        f_025E1B44_orig(c);
        return;
    }
    const uint32_t eye = mem::fixed_slot(mem::kFixInterpEye), mtx = mem::fixed_slot(mem::kFixInterpMtx);
    for (int i = 0; i < 3; i++) st32(eye + 4 * i, ld32(c->r[3] + 4 * i));
    for (int i = 0; i < 12; i++) st32(mtx + 4 * i, ld32(c->r[4] + 4 * i));
    c->r[3] = eye;
    c->r[4] = mtx;
    f_025E1B44_orig(c);
}
extern "C" void hook_02027754(Cpu* c) {
    const bool takes = interp::listener_takes_camera(interp::g_cam_blended, interp::g_cam_prerun, false);
#if WWHD_DECOMP
    t60::audio::count(t60::audio::kPolygon, takes);  // (WWHD_T60_AUD_STATS)
#endif
    if (takes) f_02027754_orig(c);
}

// WWHD's audio frame callback (020315CC, from the same frame-callback table as the per-frame
// function) advances the sound engine one game step (JAIZelBasic::gframeProcess: sequences, effect
// processing). The frame loop calls it every displayed frame, so at 60 fps the engine ran at double
// rate: sequences such as the waves triggered twice as often and overlapped. Once per logic step.
extern "C" void hook_020315CC(Cpu* c) {
    using namespace interp;
    static uint64_t done_for = ~0ull;
    bool run = true;
    if (enabled()) {
        run = done_for != g_logic_steps;
        if (run) done_for = g_logic_steps;
    }
#if WWHD_DECOMP
    run = t60::audio::ctl_runs(run);  // (true 60: the tick30 step, once per 30 Hz frame; t60/t60_audio.h CTL)
#endif
    if (run) {
        ax::step_clock_release();  // (WWHD_TEST_STEP_CLOCK: this audio frame's AX frames, hle/ax.cpp)
        f_020315CC_orig(c);
    }
}

// The HD sound player's update (updateSoundPlayer 0202FA3C: the NW4F players' frame with their fade
// frames, the master and BGM faders) is a per-frame step too, called from the frame loop on every
// displayed frame: at 60 fps every fade (pause menu duck, BGM cross-fades, stream fade-outs) ran in
// half its time. Once per logic step, as the audio frame callback above.
// debug: WWHD_SND_PLAYER_EVERY_PASS=1 restores the old behaviour; WWHD_SND_FADE_TRACE=FILE writes
// a line whenever a fader volume changes: logic step, pass, whether the update ran, the volumes of
// the master faders (TV, GamePad) and the two BGM faders (player +0x194 / +0x1AC / +0x1C4 / +0x1DC).
extern "C" void hook_0202FA3C(Cpu* c) {
    using namespace interp;
    static const bool every = getenv("WWHD_SND_PLAYER_EVERY_PASS") != nullptr;
    static uint64_t done_for = ~0ull;
    bool run = true;
    if (enabled() && !every) {
        run = done_for != g_logic_steps;
        if (run) done_for = g_logic_steps;
    }
    const uint32_t player = c->r[3];  // (the callee leaves its own r3)
    if (run) f_0202FA3C_orig(c);
    static FILE* trace = [] {
        const char* p = getenv("WWHD_SND_FADE_TRACE");
        FILE* f = p ? fopen(p, "w") : nullptr;
        if (f) setvbuf(f, nullptr, _IOLBF, 0);
        return f;
    }();
    if (!trace) return;
    static uint32_t last[4] = {~0u, ~0u, ~0u, ~0u};
    static uint64_t passes = 0;
    passes++;
    uint32_t v[4];
    for (int i = 0; i < 4; i++) v[i] = ld32(player + 0x194 + 0x18 * i);
    if (!memcmp(v, last, sizeof v)) return;
    memcpy(last, v, sizeof v);
    auto f = [](uint32_t w) { float x; memcpy(&x, &w, 4); return (double)x; };
    fprintf(trace, "%llu %llu %d %.4f %.4f %.4f %.4f\n", (unsigned long long)g_logic_steps, (unsigned long long)passes, run ? 1 : 0,
            f(v[0]), f(v[1]), f(v[2]), f(v[3]));
}

// The night sky's stars (dKyr_drawStar 02574144, from the star packet's draw, which runs when the
// pass's draw lists are painted, after the per-frame function) are placed around the camera's eye
// as it is at that moment: the exact step, as camera_draw put it back. The pass was drawn with the
// blended camera, so on blended frames the stars sat around another eye than the one they were seen
// from and jumped back and forth while the camera moved (issue #68, "stars on the sky at night").
// They are placed with the camera as the pass drew it. The same for the other sky sprites placed
// around the eye at paint time: the sun and moon (dKyr_drawSun 0256F1C4), the lens flare
// (dKyr_drawLenzflare 02570210, dKy_set_eyevect_calc2 from the eye) and the sea spray in the rain
// (dKyr_drawSibuki 02571B1C): they moved at 30 fps against the blended view.
// The sun and moon (the sun packet's position +0x98, the argument of dKyr_drawSun) and the lens
// flare's elements (the sunlenz packet's 9 positions +0xA4, and the sun's position for its rays) are
// placed by the environment's logic (dKyr_sun_move, 8000 units from the eye) around the eye of the
// step; painted with the pass's camera they sat a varying part of the step's camera motion off their
// place, a 30 Hz judder while Link moves or sails (issue #320). While they are painted they are put
// around the drawn eye with their offset from the exact eye (camera::sky_follow_eye), that offset
// drawn between the record pass's and the step's (camera::sky_offset_blend), and put back after.
namespace {
struct SkyPoints { uint32_t at; int n; };
constexpr int kSkyPoints = 16;
// per caller: the offsets from the eye on the last record pass (stamp: its hold pass count)
struct SkyHistory { uint64_t stamp = ~0ull; int n = 0; float offset[kSkyPoints][3]; };
// g_env_light (10475A68): the sun packet +0xA34, the sunlenz packet +0xA38 (GameCube offsets + 0x80)
uint32_t sun_packet() { return ld32(GD(0x10475A68) + 0xA34); }
uint32_t lenz_packet() { return ld32(GD(0x10475A68) + 0xA38); }
}  // namespace
static void with_drawn_camera(Cpu* c, void (*orig)(Cpu*), const char* what, std::initializer_list<SkyPoints> points = {},
                              SkyHistory* history = nullptr) {
    using namespace interp;
    if (!enabled()) {
        orig(c);
        return;
    }
    // debug: WWHD_INTERP_SKY_TRACE=n logs n draws whose camera was swapped (eye drawn vs exact)
    static int trace = getenv("WWHD_INTERP_SKY_TRACE") ? atoi(getenv("WWHD_INTERP_SKY_TRACE")) : 0;
    CamState exact[kCamSlots];
    bool swapped[kCamSlots] = {};
    // the game's camera (dComIfGp_getCamera(0): game info 1046F0B0 +0x5AF8), whose eye the sky's logic used
    const uint32_t game_cam = ld32(GD(0x1046F0B0) + GI(0x5AF8));
    int sky_slot = -1;
    for (int i = 0; i < kCamSlots; i++) {
        Prev& p = g_prev[i];
        if (!p.cam || p.drawn_pass != g_passes) continue;
        exact[i] = read_cam(p.cam);
        write_cam(p.cam, p.drawn);
        swapped[i] = true;
        if (p.cam == game_cam) sky_slot = i;
        if (trace > 0 && camera::dist(exact[i].eye, p.drawn.eye) > 1.0f) {
            trace--;
            LOG("[interp] %s: pass %llu drawn with eye %.1f %.1f %.1f (exact %.1f %.1f %.1f)", what, (unsigned long long)g_passes, p.drawn.eye[0],
                p.drawn.eye[1], p.drawn.eye[2], exact[i].eye[0], exact[i].eye[1], exact[i].eye[2]);
        }
    }
    uint32_t saved[kSkyPoints * 3];
    int n_saved = 0;
    if (sky_slot >= 0) {
        const float* drawn_eye = g_prev[sky_slot].drawn.eye;
        const float* exact_eye = exact[sky_slot].eye;
        // the step's record pass (not a 40 fps blended one) keeps its offsets; the passes of the next
        // step until its record pass (same hold pass count) draw between them and their own
        const bool record = display_record() && !display_record_blended();
        const bool blend = history && !record && !display_record_blended() && history->stamp == g_record_passes;
        const float t = display_t();
        int k = 0;
        for (const SkyPoints& sp : points)
            for (int j = 0; j < sp.n && k < kSkyPoints; j++, k++) {
                const uint32_t a = sp.at + 12 * j;
                float v[3];
                for (int i = 0; i < 3; i++) {
                    saved[n_saved++] = ld32(a + 4 * i);
                    v[i] = (float)ldf32(a + 4 * i) - exact_eye[i];  // the offset from the exact eye
                }
                if (record && history) for (int i = 0; i < 3; i++) history->offset[k][i] = v[i];
                else if (blend && k < history->n) camera::sky_offset_blend(v, history->offset[k], t);
                for (int i = 0; i < 3; i++) v[i] += exact_eye[i];
                camera::sky_follow_eye(v, drawn_eye, exact_eye);
                for (int i = 0; i < 3; i++) stf32(a + 4 * i, v[i]);
            }
        if (record && history) {
            history->stamp = g_record_passes;
            history->n = k;
        }
    }
    orig(c);
    n_saved = 0;
    if (sky_slot >= 0) {
        int k = 0;
        for (const SkyPoints& sp : points)
            for (int j = 0; j < sp.n && k < kSkyPoints; j++, k++)
                for (int i = 0; i < 3; i++) st32(sp.at + 12 * j + 4 * i, saved[n_saved++]);
    }
    for (int i = kCamSlots - 1; i >= 0; i--)
        if (swapped[i]) write_cam(g_prev[i].cam, exact[i]);
}
extern "C" void f_02574144_orig(Cpu* c);
extern "C" void f_0256F1C4_orig(Cpu* c);
extern "C" void f_02570210_orig(Cpu* c);
extern "C" void f_02571B1C_orig(Cpu* c);
// (VR, 2026-11-14, a headset video: "the stars skybox is shrunk down to a cone and follow Link ... on the boat they
// are right behind you hovering over you") dKyr_drawStar places its stars around the game camera's eye (camera +0xDC)
// and keeps only those its projection (mDoLib_projectViewport 025F1018) puts inside the flat screen, away from the
// moon. In VR the view is the head's: the game camera's own eye, which the stars were put around, is behind and over
// him (first person) and the flat screen is a small part of the headset's view and of the sky around it. While
// the head drew the view, the stars are put around the head's eye, and every star is kept but those near the moon,
// by the angle from it (its screen distance turned to an angle with the view's own projection): the whole sky.
// WWHD_VR_STARS_SKY=0: the game's own
#ifdef WWHD_VR
namespace {
thread_local bool t_vrStars = false;  // inside dKyr_drawStar, its stars around the head's eye
float g_vrStarEye[3];
float g_vrMoonDir[3];
bool g_vrMoonKnown = false;
float g_vrMoonCos = 1.0f;  // a star whose direction's cosine to the moon's is above it: not drawn (near the moon)
float g_vrStarScreen[2];   // a point inside the flat screen
// (2026-11-20) the stars outside the headset's view left out, as those near the moon: a game-thread profile in the
// Forsaken Fortress at night (MajyuE) had dKyr_drawStar and its hook at 13.1% of the game thread's time (about a
// quarter of its work: its own loop the top game function, 5.6% self), each star projected, written, flushed and
// drawn every frame since every star in the sky was kept (2026-11-13). Kept: a star within the view's cone, the
// half diagonal of the field of view both eyes cover (vr::projection) plus kStarCullMarginDeg for the head's turn
// before the frame is shown. WWHD_VR_STARS_CULL=0: every star kept, as before
constexpr float kStarCullMarginDeg = 20.0f;
bool g_vrStarCull = false;  // this draw: cull by the view
float g_vrStarFwd[3];       // the view's forward (game space)
float g_vrStarCullCos = -1.0f;
struct StarCullStats { uint64_t calls = 0, kept = 0, culled = 0, nearMoon = 0; double ms = 0, msMax = 0; } g_starStats;
std::chrono::steady_clock::time_point g_starStatsSince = std::chrono::steady_clock::now();
bool vr_stars_cull_on() {
    static const bool on = [] {
        const char* e = getenv("WWHD_VR_STARS_CULL");
        const bool v = !(e && *e == '0');
        LOG("[vr] night sky stars: %s", v ? "those outside the headset's view left out (WWHD_VR_STARS_CULL=0: all kept)"
                                          : "all kept (WWHD_VR_STARS_CULL=0)");
        return v;
    }();
    return on;
}
bool vr_stars_on() {
    static const bool on = [] {
        const char* e = getenv("WWHD_VR_STARS_SKY");
        const bool v = !(e && *e == '0');
        LOG("[vr] night sky stars: %s", v ? "around the head, the whole sky (WWHD_VR_STARS_SKY=0: the game's own)"
                                          : "the game's own (WWHD_VR_STARS_SKY=0)");
        return v;
    }();
    return on;
}
float vr_len3(const float v[3]);
// ---- (2026-11-20) the stars built here and drawn as one draw a colour (docs/VR_STARS_BATCH_PLAN.md). The game's
// dKyr_drawStar loop, done in C++ with its single-precision operations in the verified decomp's order
// (d_kankyo_rain_drawStar.cpp), the view's cone and the moon tested first; the kept stars' two triangles a star (the
// game's own halves, in star order) written into a ring of ours in guest memory, a colour after another; then the
// game's own dKankyo_star_Packet::render (0258115C: its render state, matrices and shader), whose setColor
// (02581060, weather_quads.cpp) draws each colour as one draw from the ring (interp_vr_star_set_color). Before:
// per star a projection set up and made (two guest calls), its own buffer written and flushed, and two draws, each
// with its own buffer bind (weatherBindGeometryMaterial, the profile's third game function by self time), about
// 4,000 draws a frame the renderer then merged again (weather_flush, 11.4% of the render thread).
// WWHD_VR_STARS_BATCH=0: the game's own loop and draws (as with the culling above); WWHD_VR_STARS_CHECK=1: the game's
// own loop and draws are kept, and every star both keep is compared with ours (logged). The layout (layout_begin,
// layout_star) is the same code in both, and in the desktop proof (WWHD_STARS_BATCH_TEST, interp_vr_star_set_color)
namespace sb {
// the guest's argument registers, kept before our own guest calls and put back before the game's own function runs
// (guest_call keeps only lr, ctr and the stack pointer: the desktop proof crashed in weatherBindRenderer with the
// game's setColor run on our calls' r3)
struct Args {
    uint32_t r[8];
    std::remove_reference_t<decltype(Cpu::f[0])> f[8];
    void keep(const Cpu* c) { for (int i = 0; i < 8; i++) r[i] = c->r[3 + i], f[i] = c->f[1 + i]; }
    void put(Cpu* c) const { for (int i = 0; i < 8; i++) c->r[3 + i] = r[i], c->f[1 + i] = f[i]; }
};
inline float add(float a, float b) { return (float)((double)a + (double)b); }
inline float sub(float a, float b) { return (float)((double)a - (double)b); }
inline float mul(float a, float b) { return (float)((double)a * (double)b); }
inline float madd(float a, float c, float b) { return (float)((double)a * (double)c + (double)b); }   // a*c+b
inline float nmsub(float a, float c, float b) { return (float)(-((double)a * (double)c - (double)b)); } // b-a*c
inline float cst(uint32_t a) { return (float)ldf32(a); }  // (a: this build's address, GD at the call)
constexpr uint32_t kMax = 2000;
constexpr uint32_t kTriBytes = 36;               // a half: 3 positions of 12 bytes (prepare_weather_element 3, 0x24)
constexpr uint32_t kFrameBytes = kMax * 2 * kTriBytes;
constexpr uint32_t kRingFrames = 16;             // frames the renderer may still read
// g_env_light 0x10475A68 (its +0xA60: the star packet, +0xB44: the moon): GD(0x10475A68) at its use
struct Kept { float pos[3], scale; uint16_t index; uint8_t color; };
Kept g_kept[kMax];
Kept g_all[kMax];                                 // (the desktop proof) every star's place
float g_ours[kMax][2][9];                         // (compare mode) each kept star's two halves
bool g_oursKept[kMax];
struct Batch {
    uint32_t packet = 0;
    bool vr = false;  // (stars_batch's; else the desktop proof's)
    uint32_t addr[8] = {}, tris[8] = {};
} g_batch;
uint32_t g_ring = 0, g_ringAt = 0, g_scratch = 0;
uint32_t g_index = 0, g_indexType = 0, g_prim = 0;
bool g_ready = false, g_failed = false;
Args g_args;  // (stars_batch: the game's arguments, for its own loop in compare mode)
struct Stats {
    uint64_t batched = 0, game = 0, draws = 0, tris = 0, checks = 0, compared = 0, onlyOurs = 0, onlyGame = 0,
             colorDiffers = 0;
    double worst = 0;
} g_stats;
bool batch_on() {
    static const bool on = [] {
        const char* e = getenv("WWHD_VR_STARS_BATCH");
        const bool v = !(e && *e == '0');
        LOG("[vr] night sky stars: %s", v ? "built here, one draw a colour (WWHD_VR_STARS_BATCH=0: the game's own loop and draws)"
                                          : "the game's own loop and draws (WWHD_VR_STARS_BATCH=0)");
        return v;
    }();
    return on;
}
bool check_on() {
    static const bool on = [] {
        const char* e = getenv("WWHD_VR_STARS_CHECK");
        const bool v = e && *e == '1';
        if (v) LOG("[vr] night sky stars: compare mode (WWHD_VR_STARS_CHECK=1): the game's own drawn, ours compared with it");
        return v;
    }();
    return on;
}
// (the desktop proof, flat play: 1 compare only, 2 compare and draw ours in place of the game's draws)
int desktop_test() {
    static const int v = [] {
        const char* e = getenv("WWHD_STARS_BATCH_TEST");
        const int m = !e ? 0 : !strcmp(e, "draw") ? 2 : !strcmp(e, "compare") ? 1 : 0;
        if (m) LOG("[stars test] WWHD_STARS_BATCH_TEST=%s: the stars' layout compared with the game's each frame%s", e,
                   m == 2 ? ", and drawn one draw a colour in place of the game's draws" : "");
        return m;
    }();
    return v;
}
// once: the game's star triangle's index data (expected a triangle list of 3 indices), our ring, our index buffer of
// the same type for 2 x 2000 triangles
bool ready() {
    if (g_ready || g_failed) return g_ready;
    g_prim = ld32(GD(0x104B4A88));
    g_indexType = ld32(GD(0x104B4A84));
    const uint32_t idx = ld32(GD(0x104B4A8C));
    uint32_t tri[3] = {};
    const bool be16 = g_indexType == 4, be32 = g_indexType == 9, le16 = g_indexType == 0, le32 = g_indexType == 1;
    if (idx)
        for (int k = 0; k < 3; k++) {
            if (be16) tri[k] = ld16(idx + 2 * k);
            else if (be32) tri[k] = ld32(idx + 4 * k);
            else if (le16) { const uint32_t v = ld16(idx + 2 * k); tri[k] = ((v & 0xFF) << 8) | (v >> 8); }
            else if (le32) tri[k] = __builtin_bswap32(ld32(idx + 4 * k));
        }
    // (a strip of 3 indices, GX2 primitive 6, is the one triangle of a list of 3, 4, with the same winding: the batch
    // is drawn as a list; the desktop proof found 6, index type 9, indices 0 1 2)
    const uint32_t gamePrim = g_prim;
    if (g_prim == 6) g_prim = 4;
    const bool sane = idx && g_prim == 4 && (be16 || be32 || le16 || le32) && tri[0] < 3 && tri[1] < 3 && tri[2] < 3 &&
                      tri[0] != tri[1] && tri[1] != tri[2] && tri[0] != tri[2];
    LOG("[vr] night sky stars: the game's star triangle: primitive %u, index type %u, indices %u %u %u at %08X: %s", gamePrim,
        g_indexType, tri[0], tri[1], tri[2], idx, sane ? "batched draws possible" : "not a triangle list of 3: the game's own draws");
    if (!sane) { g_failed = true; return false; }
    const uint32_t n = kMax * 2 * 3, unit = (be16 || le16) ? 2 : 4;
    g_index = mem::host_alloc(n * unit, 0x100);
    g_ring = mem::host_alloc(kFrameBytes * kRingFrames, 0x100);
    g_scratch = mem::host_alloc(0x100, 0x40);
    if (!g_index || !g_ring || !g_scratch) {
        g_failed = true;
        LOG("[vr] night sky stars: no memory for the batch: the game's own draws");
        return false;
    }
    for (uint32_t t = 0; t < kMax * 2; t++)
        for (int k = 0; k < 3; k++) {
            const uint32_t v = 3 * t + tri[k], at = g_index + (3 * t + k) * unit;
            if (be16) st16(at, uint16_t(v));
            else if (be32) st32(at, v);
            else if (le16) st16(at, uint16_t(((v & 0xFF) << 8) | ((v >> 8) & 0xFF)));
            else st32(at, __builtin_bswap32(v));
        }
    wwatch::hint(g_index, n * unit);
    g_ready = true;
    return true;
}
// the frame's layout: everything dKyr_drawStar computes once (the fade, the billboard triangle around the eye) and
// the spiral's running state its stars are placed along
struct Layout {
    float cam[3], tri[3][3];
    float zero, one, fade, half, sizeBase, mSin, spiralShrink, two, distanceFactor, tableScale;
    float spiral;
    uint32_t phase, phaseStep;
    int n;
};
// the game's billboard triangle: its view's inverse rotation turned by the packet's rotation (its own PSMTX code,
// guest calls on scratch memory), three points of the given radius, around the camera's eye
bool layout_begin(Cpu* c, uint32_t view, uint32_t packet, const float cam[3], Layout& L) {
    for (int k = 0; k < 3; k++) L.cam[k] = cam[k];
    L.zero = cst(GD(0x1004F528)), L.one = cst(GD(0x1004F550));
    float fade = (float)((float)ldf32(view + 0xD4) / cst(GD(0x1004F6EC)));
    if (!(fade < L.one)) fade = L.one;
    L.fade = sub(L.one, fade);
    L.sizeBase = cst(GD(0x1004FC98)), L.half = cst(GD(0x1004F57C));
    const float radius = mul(nmsub(cst(GD(0x1004F740)), L.fade, L.sizeBase), L.half), bottom = -mul(radius, L.half);
    const uint32_t inv = g_scratch, rot = g_scratch + 0x30, in = g_scratch + 0x60, out = g_scratch + 0x70;
    guest_call(c, GC(0x028E91EC), {view + 0x1E4, inv});  // MTXInverse
    const auto f1 = c->f[1];
    c->f[1].ps0 = (double)mul((float)(uint32_t)ld32(packet + 0xD0), cst(GD(0x1004FB7C)));
    guest_call(c, GC(0x028E98C0), {rot, 90});             // MTXRotDeg(rot, 'Z', the packet's rotation)
    c->f[1] = f1;
    guest_call(c, GC(0x028E9108), {inv, rot, inv});       // MTXConcat
    for (int v = 0; v < 3; v++) {
        stf32(in, v == 0 ? L.zero : v == 1 ? radius : -radius);
        stf32(in + 4, v == 0 ? radius : bottom);
        stf32(in + 8, L.zero);
        guest_call(c, GC(0x028E8F64), {inv, in, out});    // MTXMultVec
        for (int k = 0; k < 3; k++) L.tri[v][k] = add(cam[k], (float)ldf32(out + 4 * k));
    }
    for (int v = 0; v < 3; v++)
        for (int k = 0; k < 3; k++)
            if (!std::isfinite(L.tri[v][k])) return false;
    L.mSin = (float)ldf32(packet + 0xC0), L.spiralShrink = cst(GD(0x1004FCB0)), L.two = cst(GD(0x1004F52C));
    L.distanceFactor = cst(GD(0x1004F800)), L.tableScale = cst(GD(0x1004F54C));
    L.spiral = L.zero, L.phase = 0, L.phaseStep = 0;
    L.n = std::min<int>((int16_t)ld16(packet + 0xCC), (int)kMax);
    return true;
}
// star i (in order, from 0: the spiral runs on): its colour kind, its place around the eye, its size
void layout_star(Layout& L, int i, Kept& s) {
    uint8_t color;
    if (i < 16) color = (i == 6 || i == 8) ? 0 : 1;
    else {
        const uint32_t kind = (uint32_t)i & 7;
        color = uint8_t(kind < 2 ? 2 : kind);
    }
    float x, y, z, scale;
    if (i < 16) {
        const uint32_t a = GD(0x10477520) + (uint32_t)i * 6;
        x = (float)(int16_t)ld16(a), y = (float)(int16_t)ld16(a + 2), z = (float)(int16_t)ld16(a + 4);
        scale = mul(L.mSin, cst(i > 7 ? GD(0x1004FCB4) : GD(0x1004F6D8)));
        scale = nmsub(L.fade, mul(scale, L.half), scale);
    } else {
        scale = madd(mul(mul((float)(i & 63), cst(GD(0x1004FCB8))), cst(GD(0x1004F640))), L.mSin, L.sizeBase);
        if ((i & 15) == 2) {
            scale = mul(scale, cst(GD(0x1004FB8C)));
            color = 2;
        }
        const uint32_t table = GD(0x104A44F8) + (((L.phase - 0x8000) & 0xFFFFu) >> 3) * 8;
        const float shrink = nmsub(L.spiral, L.spiralShrink, L.one);
        const float px = mul(mul((float)ldf32(table), L.tableScale), shrink);
        const float pz = mul(mul((float)ldf32(table + 4), L.tableScale), shrink);
        float term = L.spiral / L.two;
        term = mul(term, mul(term, term));
        const float increment = madd(term, L.distanceFactor, L.one);
        y = add(L.spiral, cst(GD(0x1004FB84)));
        L.spiral = add(L.spiral, increment);
        L.phase += L.phaseStep;
        L.phaseStep += 2500;
        x = -px;
        z = pz;
        if (L.spiral > L.two) L.spiral = mul((float)i / cst(GD(0x1004F540)), cst(GD(0x1004F6D4)));
    }
    s.pos[0] = add(L.cam[0], x), s.pos[1] = add(L.cam[1], y), s.pos[2] = add(L.cam[2], z);
    s.scale = scale, s.index = uint16_t(i), s.color = color;
}
// one star's half (h 0: plus the triangle's offsets, 1: minus), 9 floats
inline void half_of(const Kept& s, const Layout& L, int h, float o[9]) {
    for (int v = 0; v < 3; v++)
        for (int k = 0; k < 3; k++) {
            const float off = mul(sub(L.tri[v][k], L.cam[k]), s.scale);
            o[3 * v + k] = h ? sub(s.pos[k], off) : add(s.pos[k], off);
        }
}
// the game's own halves of star i, as setColor reads them (the side it just wrote), compared with ours: the largest
// difference (into g_stats.worst); false when the game has no buffer there
bool compare_star(uint32_t packet, int i, const float ours[2][9]) {
    const uint32_t geom = packet + 0x8A8 + (uint32_t)i * 0x968;
    const uint32_t side = ld32(geom + 0x950) == 0 ? 1 : 0;
    for (int h = 0; h < 2; h++) {
        const uint32_t buf = ld32(geom + (side + 2 * h) * 0x254);
        if (!buf) return false;
        for (int q = 0; q < 9; q++) {
            const double diff = std::fabs((double)(float)ldf32(buf + 4 * q) - (double)ours[h][q]);
            g_stats.worst = std::max(g_stats.worst, std::isfinite(diff) ? diff : 1e30);
        }
    }
    ++g_stats.compared;
    return true;
}
// this frame's part of the ring: the given stars a colour after another in their order (each star's two halves)
void write_ring(uint32_t packet, const Kept* stars, uint32_t count, const Layout& L) {
    if (g_ringAt + kFrameBytes > kFrameBytes * kRingFrames) g_ringAt = 0;
    const uint32_t base = g_ring + g_ringAt;
    g_ringAt += kFrameBytes;
    uint32_t at = base;
    g_batch = {};
    for (int col = 0; col < 8; col++) {
        g_batch.addr[col] = at;
        for (uint32_t k = 0; k < count; k++) {
            if (stars[k].color != col) continue;
            for (int h = 0; h < 2; h++) {
                float o[9];
                half_of(stars[k], L, h, o);
                for (int q = 0; q < 9; q++) stf32(at + 4 * q, o[q]);
                at += kTriBytes;
                ++g_batch.tris[col];
            }
        }
    }
    if (at > base) wwatch::hint(base, at - base);  // (the buffer cache: these vertices are new)
    g_batch.packet = packet;
}
}  // namespace sb
// 1: built and drawn here; 0: not (the caller runs the game's own); 2: the game's own ran here (compare mode)
int stars_batch(Cpu* c, uint32_t cam, const float eye[3]) {
    using namespace sb;
    g_args.keep(c);
    if (!sb::ready()) return 0;
    const uint32_t env = GD(0x10475A68), packet = ld32(env + 0xA60), gi = GD(0x1046F0B0), view = ld32(gi + GI(0x5FA4));
    // (the game's own: its constellations set up on its first call, no stars, no view)
    if (!packet || !view || !ld32(GD(0x10477588)) || (int16_t)ld16(packet + 0xCC) <= 0) return 0;
    const float camp[3] = {(float)ldf32(cam + 0xDC), (float)ldf32(cam + 0xE0), (float)ldf32(cam + 0xE4)};
    Layout L;
    if (!layout_begin(c, view, packet, camp, L)) return 0;
    // the moon: its direction from the eye, and the game's distance limit off it (MoonDistanceGain * fade^2 +
    // MoonDistanceBase, in the flat screen's pixels) as an angle: the flat screen's 480 rows over the view's fovy
    {
        float d[3];
        for (int k = 0; k < 3; k++) d[k] = (float)ldf32(env + 0xB44 + 4 * k) - eye[k];
        const float len = vr_len3(d);
        g_vrMoonKnown = len > 1e-3f;
        if (g_vrMoonKnown)
            for (int k = 0; k < 3; k++) g_vrMoonDir[k] = d[k] / len;
        const float limit = madd(cst(GD(0x1004F6BC)), mul(L.fade, L.fade), cst(GD(0x1004F55C)));
        const float fovy = (float)ldf32(view + 0xD4) * 0.01745329f, px = 240.0f / std::tan(0.5f * fovy);
        g_vrMoonCos = px > 1.0f && std::isfinite(px) && limit > 0 ? std::cos(std::atan(limit / px)) : 1.0f;
    }
    const uint32_t flags = packet + 0x49A608, drawn = packet + 0xD4;
    const bool check = check_on();
    uint32_t kept = 0, culled = 0, nearMoon = 0;
    for (int i = 0; i < L.n; i++) {
        st8(drawn + i, 0);
        Kept s;
        layout_star(L, i, s);
        st8(flags + i, s.color);
        g_oursKept[i] = false;
        // the moon and the view's cone (as interp_vr_star_project's test of the game's own loop)
        float d[3];
        for (int k = 0; k < 3; k++) d[k] = s.pos[k] - g_vrStarEye[k];
        const float len = vr_len3(d);
        if (g_vrMoonKnown && len > 1e-3f &&
            (d[0] * g_vrMoonDir[0] + d[1] * g_vrMoonDir[1] + d[2] * g_vrMoonDir[2]) / len > g_vrMoonCos) {
            ++nearMoon;
            continue;
        }
        if (g_vrStarCull && len > 1e-3f &&
            (d[0] * g_vrStarFwd[0] + d[1] * g_vrStarFwd[1] + d[2] * g_vrStarFwd[2]) / len < g_vrStarCullCos) {
            ++culled;
            continue;
        }
        g_kept[kept++] = s;
        g_oursKept[i] = true;
        st8(drawn + i, 1);
    }
    if (check) {
        // the game's own loop and draws, then every star both keep compared
        for (uint32_t k = 0; k < kept; k++) {
            half_of(g_kept[k], L, 0, g_ours[g_kept[k].index][0]);
            half_of(g_kept[k], L, 1, g_ours[g_kept[k].index][1]);
        }
        g_args.put(c);
        t_vrStars = true;
        f_02574144_orig(c);
        t_vrStars = false;
        ++g_stats.checks;
        for (int i = 0; i < L.n; i++) {
            const bool game = ld8(drawn + i) != 0, ours = g_oursKept[i];
            if (game != ours) {
                ++(game ? g_stats.onlyGame : g_stats.onlyOurs);
                continue;
            }
            if (game) compare_star(packet, i, g_ours[i]);
        }
        return 2;
    }
    g_starStats.kept += kept, g_starStats.culled += culled, g_starStats.nearMoon += nearMoon;
    write_ring(packet, g_kept, kept, L);
    g_batch.vr = true;
    ++g_stats.batched;
    guest_call(c, GC(0x0258115C), {packet});  // dKankyo_star_Packet::render: its colours drawn by interp_vr_star_set_color
    g_batch.packet = 0;
    return 1;
}
void stars_vr(Cpu* c) {
    const uint32_t cam = ld32(GD(0x1046F0B0) + GI(0x5AF8));  // dComIfGp_getCamera(0), the camera the stars are put around
    float eye[3];
    if (!vr_stars_on() || !cam || !vr::game::drawn_head_eye(cam, interp::pass_count(), eye)) {
        f_02574144_orig(c);
        return;
    }
    uint32_t saved[3];
    for (int k = 0; k < 3; k++) {
        saved[k] = ld32(cam + 0xDC + 4 * k);
        stf32(cam + 0xDC + 4 * k, eye[k]);
        g_vrStarEye[k] = eye[k];
    }
    // a point inside the flat screen: the middle of dKyr_drawStar's own limits (.rodata ScreenMinimum, ScreenMaximumX/Y)
    const float lo = (float)ldf32(GD(0x1004FCAC)), hx = (float)ldf32(GD(0x1004F634)), hy = (float)ldf32(GD(0x1004F7CC));
    g_vrStarScreen[0] = 0.5f * (lo + hx);
    g_vrStarScreen[1] = 0.5f * (lo + hy);
    g_vrMoonKnown = false;
    g_vrMoonCos = 1.0f;
    // the view's cone (its forward: minus the view's back row, view +0x1E4 + 32)
    g_vrStarCull = false;
    if (vr_stars_cull_on()) {
        const uint32_t view = ld32(GD(0x1046F0B0) + GI(0x5FA4));
        vr::Fov f;
        if (view && vr::projection(f)) {
            float fwd[3];
            for (int k = 0; k < 3; k++) fwd[k] = -(float)ldf32(view + 0x1E4 + 32 + 4 * k);
            const float n = std::sqrt(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
            const float tx = std::max(std::tan(f.right), std::tan(-f.left)), ty = std::max(std::tan(f.up), std::tan(-f.down));
            const float half = std::atan(std::sqrt(tx * tx + ty * ty)) + kStarCullMarginDeg * 0.01745329f;
            if (n > 1e-3f && std::isfinite(half) && half < 3.0f) {
                for (int k = 0; k < 3; k++) g_vrStarFwd[k] = fwd[k] / n;
                g_vrStarCullCos = std::cos(half);
                g_vrStarCull = true;
            }
        }
    }
    const auto t0 = std::chrono::steady_clock::now();
    sb::Args args;
    args.keep(c);
    const int how = sb::batch_on() ? stars_batch(c, cam, eye) : 0;
    if (how == 0) {
        args.put(c);
        ++sb::g_stats.game;
        t_vrStars = true;
        f_02574144_orig(c);
        t_vrStars = false;
    }
    {
        // (proof, every 10 s: stars kept and left out by the view, and the stars' game-thread time per draw)
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ++g_starStats.calls;
        g_starStats.ms += ms;
        g_starStats.msMax = std::max(g_starStats.msMax, ms);
        if (std::chrono::steady_clock::now() - g_starStatsSince > std::chrono::seconds(10)) {
            const double n = double(std::max<uint64_t>(1, g_starStats.calls));
            LOG("[vr] night sky stars (10 s): %llu draws, %.0f stars kept and %.0f outside the view left out a draw "
                "(%.0f near the moon; view cone %.0f degrees across, %s); %.3f ms a draw on the game thread, %.3f at most",
                (unsigned long long)g_starStats.calls, g_starStats.kept / n, g_starStats.culled / n, g_starStats.nearMoon / n,
                2.0 * std::acos(std::clamp(double(g_vrStarCullCos), -1.0, 1.0)) * 57.2958, g_vrStarCull ? "culling" : "not culling",
                g_starStats.ms / n, g_starStats.msMax);
            const auto& b = sb::g_stats;
            LOG("[vr] night sky stars (10 s): %llu draws built here (%llu one draw a colour: %llu draws, %llu triangles), %llu "
                "the game's own; compared %llu times: %llu stars both kept, the largest difference %.6f units, %llu kept only "
                "by ours, %llu only by the game's", (unsigned long long)(b.batched + b.checks), (unsigned long long)b.batched,
                (unsigned long long)b.draws, (unsigned long long)b.tris, (unsigned long long)b.game,
                (unsigned long long)b.checks, (unsigned long long)b.compared, b.worst, (unsigned long long)b.onlyOurs,
                (unsigned long long)b.onlyGame);
            sb::g_stats = {};
            g_starStats = {};
            g_starStatsSince = std::chrono::steady_clock::now();
        }
    }
    for (int k = 0; k < 3; k++) st32(cam + 0xDC + 4 * k, saved[k]);
    static bool logged = false;
    if (!logged) {
        logged = true;
        LOG("[vr] night sky stars: around the head's eye %.0f %.0f %.0f; the moon %s, stars within %.1f degrees of it "
            "left out; screen limits %.0f..%.0f x %.0f", eye[0], eye[1], eye[2], g_vrMoonKnown ? "known" : "not seen",
            std::acos(std::min(1.0f, g_vrMoonCos)) * 57.2958f, lo, hx, hy);
    }
}
float vr_len3(const float v[3]) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
}  // namespace
// (interp_reticle.cpp hook_025F1018) true: the projection was answered for dKyr_drawStar in VR
bool interp_vr_star_project(Cpu* c, void (*orig)(Cpu*)) {
    if (!t_vrStars) return false;
    const uint32_t src = c->r[3], dst = c->r[4];
    float d[3];
    for (int k = 0; k < 3; k++) d[k] = (float)ldf32(src + 4 * k) - g_vrStarEye[k];
    const float len = vr_len3(d);
    constexpr float kFar = -1.0e7f;  // the moon's screen point, far off the screen: every star's distance from it passes
    if (src == GD(0x10475A68) + 0xB44) {  // the moon (g_env_light.mMoonPos): its direction, and the angle kept off it
        g_vrMoonKnown = len > 1e-3f;
        if (g_vrMoonKnown)
            for (int k = 0; k < 3; k++) g_vrMoonDir[k] = d[k] / len;
        // dKyr_drawStar's distance limit off the moon on the flat screen (MoonDistanceGain * fade^2 + MoonDistanceBase,
        // fade = 1 - min(fovy / WideFovy, 1)), as an angle: the view's projection's pixels per unit of tangent, measured
        // by projecting two points 0.1 apart in tangent along the view's up (view +0x1E4, rows: right, up, back)
        const uint32_t view = ld32(GD(0x1046F0B0) + GI(0x5FA4));
        if (g_vrMoonKnown && view) {
            const float fovy = (float)ldf32(view + 0xD4), wide = (float)ldf32(GD(0x1004F6EC));
            float fade = wide > 0 ? std::min(fovy / wide, 1.0f) : 1.0f;
            fade = 1.0f - fade;
            const float limit = (float)ldf32(GD(0x1004F6BC)) * fade * fade + (float)ldf32(GD(0x1004F55C));
            const uint32_t m = view + 0x1E4;
            float up[3], back[3];
            for (int k = 0; k < 3; k++) {
                up[k] = (float)ldf32(m + 16 + 4 * k);
                back[k] = (float)ldf32(m + 32 + 4 * k);
            }
            uint32_t keep[3];
            for (int k = 0; k < 3; k++) keep[k] = ld32(src + 4 * k);
            float s[2][2];
            for (int j = 0; j < 2; j++) {
                for (int k = 0; k < 3; k++)
                    stf32(src + 4 * k, g_vrStarEye[k] - 1000.0f * back[k] + (j ? 100.0f * up[k] : 0.0f));
                orig(c);
                s[j][0] = (float)ldf32(dst);
                s[j][1] = (float)ldf32(dst + 4);
            }
            for (int k = 0; k < 3; k++) st32(src + 4 * k, keep[k]);
            const float px = std::hypot(s[1][0] - s[0][0], s[1][1] - s[0][1]) / 0.1f;  // pixels per unit of tangent
            if (px > 1.0f && std::isfinite(px) && limit > 0) g_vrMoonCos = std::cos(std::atan(limit / px));
        }
        stf32(dst, kFar);
        stf32(dst + 4, kFar);
        stf32(dst + 8, 0.5f);
        return true;
    }
    // a star: inside the screen, or on the moon's point when near the moon (its distance 0: left out)
    bool nearMoon = false;
    if (g_vrMoonKnown && len > 1e-3f) {
        const float cosA = (d[0] * g_vrMoonDir[0] + d[1] * g_vrMoonDir[1] + d[2] * g_vrMoonDir[2]) / len;
        nearMoon = cosA > g_vrMoonCos;
    }
    // outside the view's cone (g_vrStarCull): left out as the moon's are
    const bool outside = !nearMoon && g_vrStarCull && len > 1e-3f &&
                         (d[0] * g_vrStarFwd[0] + d[1] * g_vrStarFwd[1] + d[2] * g_vrStarFwd[2]) / len < g_vrStarCullCos;
    g_starStats.nearMoon += nearMoon;
    g_starStats.culled += outside;
    g_starStats.kept += !nearMoon && !outside;
    if (outside) nearMoon = true;
    stf32(dst, nearMoon ? kFar : g_vrStarScreen[0]);
    stf32(dst + 4, nearMoon ? kFar : g_vrStarScreen[1]);
    stf32(dst + 8, 0.5f);
    return true;
}
// (2026-11-20, docs/VR_STARS_BATCH_PLAN.md) dKankyo_star_Packet::setColor while stars_batch built this frame's
// stars: the colour's renderer bound as the game binds it, star 0's first half bound as each half is (its fetch shader
// and attribute set-up: the stars' one layout, positions only, 12 bytes a vertex), then attribute buffer 0 on this
// colour's part of our ring and all its triangles in one draw (our index buffer, the game's triangle repeated). True:
// drawn here; false: the game's own setColor (no batch this frame, or not this packet).
// The desktop proof (WWHD_STARS_BATCH_TEST=compare|draw, flat play, no headset): at the first colour the same layout
// code as in VR places every star around the game camera's eye, and each star the game drew this frame is compared
// with the game's own vertices; with "draw" those stars are drawn one draw a colour in place of the game's draws, so
// a picture dump with and without shows whether the batched draws are the game's picture
namespace {
void stars_batch_draw(Cpu* c, uint32_t packet, uint32_t col) {
    const uint32_t tris = sb::g_batch.tris[col];
    if (!tris) return;
    const uint32_t geom = packet + 0x8A8;
    const uint32_t side = ld32(geom + 0x950) == 0 ? 1 : 0;
    if (ld32(geom + 0x960)) guest_call(c, GC(0x027BFE5C), {geom + side * 0x254 + 0x158});  // weatherBindGeometryMaterial
    const uint32_t w[7] = {sb::g_batch.addr[col], tris * sb::kTriBytes - 1, (12u & 0xFFFF) << 11, 0, 0, 0, 0xC0000000};
    gx2::set_regs(0xE8C0, w, 7);  // (mmSQ_VTX_ATTRIBUTE_BLOCK_START: as GX2SetAttribBuffer(0, size, 12, ring))
    gx2::emit(gx2::OP_DRAW_INDEXED, {sb::g_prim, tris * 3, sb::g_indexType, sb::g_index, 0u, 1u});
    ++sb::g_stats.draws;
    sb::g_stats.tris += tris;
}
struct DesktopTest { uint32_t packet = 0; bool draw = false; uint64_t frames = 0, stars = 0; } g_desk;
std::chrono::steady_clock::time_point g_deskSince = std::chrono::steady_clock::now();
}  // namespace
bool interp_vr_star_set_color(Cpu* c, uint32_t packet, uint32_t col) {
    if (col >= 8) return false;
    sb::Args args;
    args.keep(c);
    struct PutBack { Cpu* c; const sb::Args& a; bool drawn = false; ~PutBack() { if (!drawn) a.put(c); } } putBack{c, args};
    const uint32_t renderer = packet + 0x498528 + col * 0x41C, material = ld32(packet + 0x8A4);
    if (sb::g_batch.packet && sb::g_batch.vr && packet == sb::g_batch.packet) {
        guest_call(c, GC(0x027FE118), {renderer, material, 0});  // weatherBindRenderer
        stars_batch_draw(c, packet, col);
        putBack.drawn = true;
        return true;
    }
    const int test = sb::desktop_test();
    if (!test || vr::active()) return false;
    if (col == 0) {
        g_desk = {};
        const uint32_t gi = GD(0x1046F0B0), view = ld32(gi + GI(0x5FA4)), cam = ld32(gi + GI(0x5AF8));
        sb::Layout L;
        if (!sb::ready() || !view || !cam || !ld32(GD(0x10477588)) || (int16_t)ld16(packet + 0xCC) <= 0) return false;
        const float camp[3] = {(float)ldf32(cam + 0xDC), (float)ldf32(cam + 0xE0), (float)ldf32(cam + 0xE4)};
        if (!sb::layout_begin(c, view, packet, camp, L)) return false;
        uint32_t kept = 0;
        for (int i = 0; i < L.n; i++) {
            sb::Kept s;
            sb::layout_star(L, i, s);
            if (ld8(packet + 0x49A608 + i) != s.color) ++sb::g_stats.colorDiffers;
            if (!ld8(packet + 0xD4 + i)) continue;  // (the stars the game drew this frame)
            float o[2][9];
            sb::half_of(s, L, 0, o[0]);
            sb::half_of(s, L, 1, o[1]);
            sb::compare_star(packet, i, o);
            sb::g_kept[kept++] = s;
        }
        ++sb::g_stats.checks;
        g_desk.packet = packet, g_desk.stars = kept, g_desk.draw = test == 2;
        if (g_desk.draw) sb::write_ring(packet, sb::g_kept, kept, L);
        if (std::chrono::steady_clock::now() - g_deskSince > std::chrono::seconds(5)) {
            const auto& b = sb::g_stats;
            LOG("[stars test] (5 s) %llu frames, %llu stars the game drew compared, the largest difference %.9f units; "
                "%llu colour kinds differ; %s (%llu draws, %llu triangles)", (unsigned long long)b.checks,
                (unsigned long long)b.compared, b.worst, (unsigned long long)b.colorDiffers,
                g_desk.draw ? "drawn one draw a colour" : "the game's own draws", (unsigned long long)b.draws,
                (unsigned long long)b.tris);
            sb::g_stats = {};
            g_deskSince = std::chrono::steady_clock::now();
        }
    }
    if (!g_desk.draw || packet != g_desk.packet || sb::g_batch.packet != packet) return false;
    guest_call(c, GC(0x027FE118), {renderer, material, 0});  // weatherBindRenderer
    stars_batch_draw(c, packet, col);
    if (col == 7) sb::g_batch.packet = 0;
    putBack.drawn = true;
    return true;
}
#else
bool interp_vr_star_project(Cpu*, void (*)(Cpu*)) { return false; }
bool interp_vr_star_set_color(Cpu*, uint32_t, uint32_t) { return false; }
#endif
static void stars_draw(Cpu* c) {
#ifdef WWHD_VR
    stars_vr(c);
#else
    f_02574144_orig(c);
#endif
}
extern "C" void hook_02574144(Cpu* c) { with_drawn_camera(c, stars_draw, "stars"); }
// (VR, 2026-11-15, a player's report: "Moon or the Sun, they turn with your head movements") dKyr_drawSun builds the
// sun's and the moon's squares 8000 units out from the view's own right and up (the inverse of the view's rotation,
// view +0x1E4: rows right, up, back), then turns them about the view's line by an angle from the camera's heading
// (camera +0xDC eye to +0xE8 centre) against the sprite's: on the TV the sun's rays turn slowly as the camera pans. In
// VR the view is the head's: the squares took every tilt of the head (the moon's crescent tilted with it) and the
// angle every turn of it (they spun as you looked round). While they are built: the view's rotation faces the sprite
// from the eye with the world's up (no tilt), and the camera looks at the sprite (the angle the game's own for
// looking straight at it). Both put back after. WWHD_VR_SUN_FACING=0: the game's own
#ifdef WWHD_VR
namespace {
bool vr_sun_facing_on() {
    static const bool on = [] {
        const char* e = getenv("WWHD_VR_SUN_FACING");
        const bool v = !(e && *e == '0');
        LOG("[vr] sun and moon: %s", v ? "face the eye with the world's up, no turn with the head (WWHD_VR_SUN_FACING=0: the game's own)"
                                       : "the game's own, turned with the head (WWHD_VR_SUN_FACING=0)");
        return v;
    }();
    return on;
}
// (2026-11-24, the owner: "When you throw the boat the Moon and the Sun get thrown along with it") the sky's logic puts
// the sun, the moon and the lens flare's points around the game camera's eye (dKyr_sun_move: 8000 units out), and
// with_drawn_camera around its drawn eye (camera +0xDC while they are drawn); in VR they are seen from the head's eye.
// Where those are far apart (the Free Roam Camera above the boat, held still by the God Hands while the game's camera
// flew on with the thrown boat and Link) the sun's direction from the head took the whole gap: it went with the boat.
// While they are drawn: the points moved by the gap, so they lie from the head's eye as they do from the sky's eye
// (a direction: the sky has no place), and put back after
struct SkyShift {
    uint32_t at[10] = {};
    uint32_t saved[10][3] = {};
    int n = 0;
    void add(uint32_t a, const float delta[3]) {
        if (n >= 10 || !a) return;
        at[n] = a;
        for (int k = 0; k < 3; k++) saved[n][k] = ld32(a + 4 * k), stf32(a + 4 * k, (float)ldf32(a + 4 * k) + delta[k]);
        ++n;
    }
    ~SkyShift() {
        for (int i = n - 1; i >= 0; i--)
            for (int k = 0; k < 3; k++) st32(at[i] + 4 * k, saved[i][k]);
    }
};
// the gap from the eye the sky was put around (the camera's, as drawn now) to the head's; false: none to take
bool sky_gap(uint32_t cam, const float headEye[3], float delta[3]) {
    for (int k = 0; k < 3; k++) delta[k] = headEye[k] - (float)ldf32(cam + 0xDC + 4 * k);
    const float g = std::sqrt(delta[0] * delta[0] + delta[1] * delta[1] + delta[2] * delta[2]);
    return std::isfinite(g) && g > 0.5f && g < 1.0e6f;
}
struct SunStats { int draws = 0, skipped = 0; double tilt = 0, tiltMax = 0, spin = 0, spinMax = 0; } g_sunStats;
std::chrono::steady_clock::time_point g_sunStatsSince = std::chrono::steady_clock::now();
void sun_vr(Cpu* c) {
    const uint32_t gi = GD(0x1046F0B0);
    const uint32_t cam = ld32(gi + GI(0x5AF8)), view = ld32(gi + GI(0x5FA4)), pos = c->r[4];
    float eye[3];
    // (only while the head drew the view, as the stars: flat play and the headset's menus keep the game's own)
    if (!vr_sun_facing_on() || !cam || !view || !pos || !vr::game::drawn_head_eye(cam, interp::pass_count(), eye)) {
        f_0256F1C4_orig(c);
        return;
    }
    const uint32_t m = view + 0x1E4;
    SkyShift shift;  // (put back when this returns)
    {
        float gap[3];
        if (sky_gap(cam, eye, gap)) shift.add(pos, gap);
    }
    float R[3][4];
    for (int r = 0; r < 3; r++)
        for (int k = 0; k < 4; k++) R[r][k] = (float)ldf32(m + 16 * r + 4 * k);
    float d[3];
    for (int k = 0; k < 3; k++) d[k] = (float)ldf32(pos + 4 * k) - eye[k];
    const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    auto finite3 = [](const float* v) { return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]); };
    if (!(len > 1.0f) || !finite3(d) || !finite3(R[0]) || !finite3(R[1]) || !finite3(R[2])) {
        g_sunStats.skipped++;
        f_0256F1C4_orig(c);
        return;
    }
    for (int k = 0; k < 3; k++) d[k] /= len;
    // the square's back (towards the viewer, as the view's own back row): from the sprite to the eye; for the one
    // behind the head (the moon opposite the sun on some stages) the other way, as the view's back would have it
    const float fwdDot = -(d[0] * R[2][0] + d[1] * R[2][1] + d[2] * R[2][2]);  // (the head's forward is -back)
    float b[3] = {-d[0], -d[1], -d[2]};
    if (fwdDot < 0)
        for (float& v : b) v = -v;
    // right = up x back, with the world's up; straight overhead, the view's right made square to the back
    float r[3] = {b[2], 0.0f, -b[0]};  // (0,1,0) x b
    float rl = std::sqrt(r[0] * r[0] + r[2] * r[2]);
    if (rl < 1e-3f) {
        const float t = R[0][0] * b[0] + R[0][1] * b[1] + R[0][2] * b[2];
        for (int k = 0; k < 3; k++) r[k] = R[0][k] - t * b[k];
        rl = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
        if (!(rl > 1e-4f)) {
            g_sunStats.skipped++;
            f_0256F1C4_orig(c);
            return;
        }
    }
    for (float& v : r) v /= rl;
    const float u[3] = {b[1] * r[2] - b[2] * r[1], b[2] * r[0] - b[0] * r[2], b[0] * r[1] - b[1] * r[0]};  // back x right
    // (diagnostics) the head's tilt the view had: its up against the world's up about its line, and the spin angle's
    // input taken out (the camera's heading against the sprite's)
    {
        const float* vr_ = R[0];
        const float* vu = R[1];
        const double tilt = std::atan2(double(vr_[1]), double(vu[1])) * 57.2958;
        const float cx = (float)ldf32(cam + 0xE8) - (float)ldf32(cam + 0xDC),
                    cz = (float)ldf32(cam + 0xE8 + 8) - (float)ldf32(cam + 0xDC + 8);
        double spin = (std::atan2(double(cx), double(cz)) - std::atan2(double(d[0]), double(d[2]))) * 57.2958;
        while (spin > 180) spin -= 360;
        while (spin < -180) spin += 360;
        g_sunStats.draws++;
        g_sunStats.tilt += std::fabs(tilt);
        g_sunStats.tiltMax = std::max(g_sunStats.tiltMax, std::fabs(tilt));
        g_sunStats.spin += std::fabs(spin);
        g_sunStats.spinMax = std::max(g_sunStats.spinMax, std::fabs(spin));
    }
    // the view's translation kept for the same offset: the inverse places the square at -R^T t from its point; with the
    // new rotation R', t' = R' R^T t gives the same
    const float t[3] = {R[0][3], R[1][3], R[2][3]};
    float o[3];
    for (int k = 0; k < 3; k++) o[k] = R[0][k] * t[0] + R[1][k] * t[1] + R[2][k] * t[2];  // R^T t
    const float* rows[3] = {r, u, b};
    uint32_t savedView[12], savedCentre[3];
    for (int i = 0; i < 12; i++) savedView[i] = ld32(m + 4 * i);
    for (int k = 0; k < 3; k++) savedCentre[k] = ld32(cam + 0xE8 + 4 * k);
    for (int row = 0; row < 3; row++) {
        for (int k = 0; k < 3; k++) stf32(m + 16 * row + 4 * k, rows[row][k]);
        stf32(m + 16 * row + 12, rows[row][0] * o[0] + rows[row][1] * o[1] + rows[row][2] * o[2]);
    }
    // the camera looking at the sprite: its heading the sprite's (centre = its eye + the sprite's direction)
    for (int k = 0; k < 3; k++) stf32(cam + 0xE8 + 4 * k, (float)ldf32(cam + 0xDC + 4 * k) + 1000.0f * d[k]);
    f_0256F1C4_orig(c);
    for (int i = 0; i < 12; i++) st32(m + 4 * i, savedView[i]);
    for (int k = 0; k < 3; k++) st32(cam + 0xE8 + 4 * k, savedCentre[k]);
    const auto now = std::chrono::steady_clock::now();
    if (now - g_sunStatsSince > std::chrono::seconds(10)) {
        if (g_sunStats.draws || g_sunStats.skipped)
            LOG("[vr] sun and moon (10 s): %d draws faced the eye with the world's up (%d left as the game's); the "
                "head's tilt taken out %.1f degrees on average, %.1f at most; the spin's camera turn taken out %.1f on "
                "average, %.1f at most", g_sunStats.draws, g_sunStats.skipped,
                g_sunStats.draws ? g_sunStats.tilt / g_sunStats.draws : 0.0, g_sunStats.tiltMax,
                g_sunStats.draws ? g_sunStats.spin / g_sunStats.draws : 0.0, g_sunStats.spinMax);
        g_sunStats = {};
        g_sunStatsSince = now;
    }
}
// (VR, 2026-11-20, the player after the sun and moon fix: "the fix worked for the moon not the sun") the sun has a
// second draw the moon has not: its lens flare, dKyr_drawLenzflare. Its first two squares are the glow and the rays on
// the sun itself (8000 and 10000 units, the sun's disc 575), built from the view's rotation, so they tilted with the
// head, and turned by the sunlenz packet's mAngleDeg, which dKyr_lenzflare_move takes each step from where the sun
// lands on the screen against its middle (mDoLib_project with the game's camera, in VR the head's): it changed as the
// head turned, and the rays spun. While the flare is drawn: the view's rotation faces the sun from the eye with the
// world's up, as for the sun's disc, and mAngleDeg is 180, the game's own value looking straight at the sun (the screen
// offset zero, cM_atan2s(0, 0) = 0, + 180). Both put back after. The flare's other pieces (the ghosts along the line
// through the view's middle) still move with the view, as a lens flare does. WWHD_VR_SUN_FACING=0: the game's own
// (0x120 and 0x124 since 2026-11-20: the first build read 0x114 and 0x118, the GameCube's 0x90 and 0x94 moved by its
// positions' 0x84, and found an angle of 0 and a falloff of 1e9 there, so the check left the game's own flare on and the
// rays still turned with the head (the player's log). The HD layout: LensPacket mAngleDeg 0x120, mDistFalloff 0x124
// (d_kankyo_rain_kazanbai_move.h, d_kankyo_rain_drawSibuki.h), and dKyr_lenzflare_move's own store of the angle,
// stfs f13,0x120(r30) at 02565CC4, r30 the packet it writes the positions of at +0xA4)
constexpr uint32_t kLenzAngleDeg = 0x120, kLenzDistFalloff = 0x124;
void lens_vr(Cpu* c, void (*orig)(Cpu*)) {
    const uint32_t gi = GD(0x1046F0B0);
    const uint32_t cam = ld32(gi + GI(0x5AF8)), view = ld32(gi + GI(0x5FA4)), pos = c->r[4], lenz = lenz_packet();
    float eye[3];
    if (!vr_sun_facing_on() || !cam || !view || !pos || !lenz || !vr::game::drawn_head_eye(cam, interp::pass_count(), eye)) {
        orig(c);
        return;
    }
    // (the offsets checked by their values: an angle 0 .. 360, a falloff 0 .. 1; else the game's own, logged once)
    const float angle = (float)ldf32(lenz + kLenzAngleDeg), falloff = (float)ldf32(lenz + kLenzDistFalloff);
    static int checked = 0;
    const bool sane = std::isfinite(angle) && angle >= -1.0f && angle <= 361.0f && std::isfinite(falloff) &&
                      falloff >= -0.01f && falloff <= 1.01f;
    if (checked == 0 || (!sane && checked == 1)) {
        LOG("[vr] lens flare: the sunlenz packet's angle %.1f, falloff %.3f: %s", double(angle), double(falloff),
            sane ? "the flare faces the eye with the world's up, its rays not turned by the head"
                 : "not plausible: the game's own flare (the packet's layout differs)");
        checked = sane ? 2 : 3;
    }
    if (!sane) {
        orig(c);
        return;
    }
    const uint32_t m = view + 0x1E4;
    SkyShift shift;  // (its 9 points and the sun's, by the gap to the head's eye: sky_gap; put back when this returns)
    {
        float gap[3];
        const uint32_t sun = sun_packet();
        if (sky_gap(cam, eye, gap)) {
            for (int j = 0; j < 9; j++) shift.add(pos + 12 * j, gap);
            if (sun && sun + 0x98 != pos) shift.add(sun + 0x98, gap);
        }
    }
    float R[3][4];
    for (int r = 0; r < 3; r++)
        for (int k = 0; k < 4; k++) R[r][k] = (float)ldf32(m + 16 * r + 4 * k);
    float d[3];  // (the flare's first position: the sun's)
    for (int k = 0; k < 3; k++) d[k] = (float)ldf32(pos + 4 * k) - eye[k];
    const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    auto finite3 = [](const float* v) { return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]); };
    if (!(len > 1.0f) || !finite3(d) || !finite3(R[0]) || !finite3(R[1]) || !finite3(R[2])) {
        orig(c);
        return;
    }
    for (int k = 0; k < 3; k++) d[k] /= len;
    // the squares' back: from the sun to the eye (the flare is drawn only with the sun in front: no behind case)
    const float b[3] = {-d[0], -d[1], -d[2]};
    float r[3] = {b[2], 0.0f, -b[0]};  // (0,1,0) x b: the world's up
    float rl = std::sqrt(r[0] * r[0] + r[2] * r[2]);
    if (rl < 1e-3f) {
        const float t = R[0][0] * b[0] + R[0][1] * b[1] + R[0][2] * b[2];
        for (int k = 0; k < 3; k++) r[k] = R[0][k] - t * b[k];
        rl = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
        if (!(rl > 1e-4f)) {
            orig(c);
            return;
        }
    }
    for (float& v : r) v /= rl;
    const float u[3] = {b[1] * r[2] - b[2] * r[1], b[2] * r[0] - b[0] * r[2], b[0] * r[1] - b[1] * r[0]};
    const float t[3] = {R[0][3], R[1][3], R[2][3]};
    float o[3];
    for (int k = 0; k < 3; k++) o[k] = R[0][k] * t[0] + R[1][k] * t[1] + R[2][k] * t[2];
    const float* rows[3] = {r, u, b};
    uint32_t savedView[12];
    for (int i = 0; i < 12; i++) savedView[i] = ld32(m + 4 * i);
    const uint32_t savedAngle = ld32(lenz + kLenzAngleDeg);
    for (int row = 0; row < 3; row++) {
        for (int k = 0; k < 3; k++) stf32(m + 16 * row + 4 * k, rows[row][k]);
        stf32(m + 16 * row + 12, rows[row][0] * o[0] + rows[row][1] * o[1] + rows[row][2] * o[2]);
    }
    stf32(lenz + kLenzAngleDeg, 180.0f);
    orig(c);
    for (int i = 0; i < 12; i++) st32(m + 4 * i, savedView[i]);
    st32(lenz + kLenzAngleDeg, savedAngle);
    static uint64_t draws = 0;
    static double turned = 0;
    static auto since = std::chrono::steady_clock::now();
    ++draws;
    double a = std::fabs(double(angle) - 180.0);
    if (a > 180) a = 360 - a;
    turned += a;
    if (const auto now = std::chrono::steady_clock::now(); now - since > std::chrono::seconds(10)) {
        LOG("[vr] lens flare (10 s): %llu draws faced the eye with the world's up; the head's turn of its rays taken out "
            "%.1f degrees on average", (unsigned long long)draws, draws ? turned / double(draws) : 0.0);
        draws = 0;
        turned = 0;
        since = now;
    }
}
}  // namespace
#endif
static void sun_draw(Cpu* c) {
#ifdef WWHD_VR
    sun_vr(c);
#else
    f_0256F1C4_orig(c);
#endif
}
static void lens_draw(Cpu* c) {
#ifdef WWHD_VR
    lens_vr(c, f_02570210_orig);
#else
    f_02570210_orig(c);
#endif
}
// dKyr_drawSun(view, &sun packet +0x98, ...) from the sun packet's draw
extern "C" void hook_0256F1C4(Cpu* c) {
    const uint32_t sun = sun_packet();
    if (sun && c->r[4] == sun + 0x98) {
        static SkyHistory history;
        with_drawn_camera(c, sun_draw, "sun/moon", {{c->r[4], 1}}, &history);
        return;
    }
    static bool logged = false;
    if (!logged && interp::enabled()) {
        logged = true;
        LOG("[interp] sun/moon: drawn from %08X, not the sun packet's position (packet %08X): not moved with the drawn eye", c->r[4], sun);
    }
    with_drawn_camera(c, f_0256F1C4_orig, "sun/moon");
}
// dKyr_drawLenzflare(view, &sunlenz packet +0xA4 (9 positions), ...) from the sunlenz packet's draw;
// its rays start at the sun's position
extern "C" void hook_02570210(Cpu* c) {
#ifdef WWHD_VR
    // (vr.lensFlare off: the default on a Quest, docs/VR_PERFORMANCE.md "Expensive effects") not drawn in the headset
    if (vr::game::lens_flare_off()) {
        static bool logged = false;
        if (!logged) logged = true, LOG("[vr] lens flare: not drawn in the headset (vr.lensFlare off)");
        return;
    }
#endif
    const uint32_t sun = sun_packet(), lenz = lenz_packet();
    static SkyHistory history;
    if (sun && lenz && c->r[4] == lenz + 0xA4) with_drawn_camera(c, lens_draw, "lens flare", {{c->r[4], 9}, {sun + 0x98, 1}}, &history);
    else with_drawn_camera(c, f_02570210_orig, "lens flare");
}
extern "C" void hook_02571B1C(Cpu* c) { with_drawn_camera(c, f_02571B1C_orig, "sea spray"); }

// Screen fade (mDoGph_calcFade 025F06A8): called once per drawn frame, so every fade (stage entry,
// scene changes) ran 2x/4x/8x too fast with frame interpolation. Advanced once per logic step and
// shown at the drawn pass's fraction (interp_fade.h). l_graphics (101F4808): +8 mFadeRate, +0xC
// mFadeSpeed, +0x1F mFade.
// debug: WWHD_INTERP_FADE_TRACE=n logs n calls (step, pass fraction, rate before and after)
extern "C" void f_025F06A8_orig(Cpu* c);
extern "C" void hook_025F06A8(Cpu* c) {
    using namespace interp;
    if (fade_hold::before_calc) fade_hold::before_calc();  // a mod scene's coloured curtain (fade_hold.h)
    if (!enabled()) {
        f_025F06A8_orig(c);
        return;
    }
    const uint32_t g = GD(0x101F4808);
    static fade::Gate gate;
    fade::State s{(float)ldf32(g + 8), (float)ldf32(g + 0xC), (uint8_t)ld8(g + 0x1F)};
    const float before = s.rate;
    const float t = display_t();
    // true 60 (a boss warp, SirenB WARP_WIND): the frame's first step runs on an in-between pass and
    // runs the play scene's frame work there (the event manager, the director's FADE fadeOut). The gate
    // took that fade as new on the step's own pass and advanced it, then again on the frame's logic pass: one advance
    // too many in the fade's first frame (rate 0.2 where 30 Hz has 0.1), the director's cut end (rate >= 1, flag 1649)
    // a frame early (B 3949 step 1 = A 3953, A 3954). Form: on an in-between pass of a frame at N > 1 such a change is
    // the step's start state, advanced once on the frame's logic pass (interp_fade.h start_unadvanced).
    // Negative control WWHD_T60_FADESTART_NEGCTRL=1 (the change advanced at once, as before).
#if WWHD_DECOMP
    static const bool fadestart_nc = [] { const char* e = getenv("WWHD_T60_FADESTART_NEGCTRL"); return e && e[0] == '1'; }();
    const bool start_unadvanced = !fadestart_nc && g_hold_frame && wwhd_t60_steps > 1;
#else
    const bool start_unadvanced = false;
#endif
    fade::call(gate, g_logic_steps, t, s, [&](fade::State& v) {
        stf32(g + 8, v.rate);
        stf32(g + 0xC, v.speed);
        st8(g + 0x1F, v.fade);
        f_025F06A8_orig(c);
        v.rate = (float)ldf32(g + 8);
        v.speed = (float)ldf32(g + 0xC);
        v.fade = (uint8_t)ld8(g + 0x1F);
    }, start_unadvanced);
    stf32(g + 8, s.rate);
    stf32(g + 0xC, s.speed);
    st8(g + 0x1F, s.fade);
    static int trace = getenv("WWHD_INTERP_FADE_TRACE") ? atoi(getenv("WWHD_INTERP_FADE_TRACE")) : 0;
    static uint64_t calls_step = ~0ull;
    static int calls = 0, calls_logged = 0;
    if (calls_step != g_logic_steps) {
        if (trace > 0 && calls_step != ~0ull && calls_logged < 10) {
            calls_logged++;
            LOG("[interp] fade: mDoGph_calcFade called %d times in step %llu", calls, (unsigned long long)calls_step);
        }
        calls_step = g_logic_steps;
        calls = 0;
    }
    calls++;
    if (trace > 0 && s.fade) {
        trace--;
        LOG("[interp] fade: step %llu pass %llu t %.3f rate %.4f -> %.4f speed %.4f alpha %u", (unsigned long long)g_logic_steps,
            (unsigned long long)g_passes, t, before, s.rate, s.speed, ld8(g + 0x17));
    }
}
// The GameCube fade (0252F5A0, the snapshot fade and the event director's fades; drawn as the HD
// wipe's texture scale): called from child 13 on every drawn pass, so it ran 2x/4x/8x too fast and
// the logic waiting for it went on earlier than at 30 fps. Advanced on the logic pass only, shown at
// the pass's fraction (interp_fade.h rate_call). 101D6160 rate, +4 speed, +C on.
// debug: WWHD_INTERP_WIPE_FADE=0 turns this gate (and the fader's start delay per step) off
extern "C" void f_0252F5A0_orig(Cpu* c);
extern "C" void hook_0252F5A0(Cpu* c) {
    using namespace interp;
    static const bool off = getenv("WWHD_INTERP_WIPE_FADE") && !atoi(getenv("WWHD_INTERP_WIPE_FADE"));
    const uint32_t w = GD(0x101D6160);
    // test aid: WWHD_TEST_WIPE=step:speed starts this fade at a logic step as 0252F54C does (rate from
    // the end it starts at, the speed, on), for a check of its time and frames at every frame rate
    static uint64_t test_step = 0;
    static float test_speed = 0;
    static const bool test = getenv("WWHD_TEST_WIPE") && sscanf(getenv("WWHD_TEST_WIPE"), "%llu:%f", (unsigned long long*)&test_step, &test_speed) == 2;
    if (test && !g_hold_frame && g_logic_steps == test_step) {
        test_step = 0;
        stf32(w, test_speed >= 0.0f ? (float)ldf32(GD(0x1004CA34)) : (float)ldf32(GD(0x1004CA30)));
        stf32(w + 4, test_speed);
        st8(w + 0xC, 1);
        LOG("[test] WWHD_TEST_WIPE: the GC fade starts at logic step %llu, speed %.4f (bounds %.4f %.4f)", (unsigned long long)g_logic_steps, test_speed, (float)ldf32(GD(0x1004CA34)), (float)ldf32(GD(0x1004CA30)));
    }
    // debug: WWHD_INTERP_WIPE_TRACE=n logs n calls while it is on (step, pass, fraction, rate shown)
    static int trace = getenv("WWHD_INTERP_WIPE_TRACE") ? atoi(getenv("WWHD_INTERP_WIPE_TRACE")) : 0;
    struct Trace {
        int& n;
        uint32_t w;
        ~Trace() {
            if (n > 0 && ld8(w + 0xC)) {
                n--;
                LOG("[wipe] step %llu pass %llu %s t %.3f on %u rate %.4f speed %.4f", (unsigned long long)g_logic_steps,
                    (unsigned long long)g_passes, g_hold_frame ? "hold " : "logic", display_t(), ld8(w + 0xC), (float)ldf32(w),
                    (float)ldf32(w + 4));
            }
        }
    } tr{trace, w};
    if (!enabled() || off) {
        f_0252F5A0_orig(c);
        return;
    }
    static fade::RateGate gate;
    fade::State s{(float)ldf32(w), (float)ldf32(w + 4), (uint8_t)ld8(w + 0xC)};
    fade::rate_call(gate, g_logic_steps, !g_hold_frame, display_t(), s, [&](fade::State& v) {
        stf32(w, v.rate);
        stf32(w + 4, v.speed);
        st8(w + 0xC, v.fade);
        f_0252F5A0_orig(c);
        v.rate = (float)ldf32(w);
        v.speed = (float)ldf32(w + 4);
        v.fade = (uint8_t)ld8(w + 0xC);
    });
    stf32(w, s.rate);
    stf32(w + 4, s.speed);
    st8(w + 0xC, s.fade);
    if (!(s == gate.after)) {
        uint32_t bits;
        const float r = gate.after.rate;
        memcpy(&bits, &r, 4);
        exact_after_pass(w, bits, 4);
        exact_after_pass(w + 0xC, gate.after.fade, 1);
    }
}
// mDoGph_calcMonotone (025F0840, from the environment's execute, once per logic step): its change of
// the grey-scale rate is drawn blended (interp_fx.cpp fx_monotone_step). debug: WWHD_INTERP_FADE_TRACE
namespace interp { void fx_monotone_step(int16_t before, int16_t after); }
extern "C" void f_025F0840_orig(Cpu* c);
extern "C" void hook_025F0840(Cpu* c) {
    static int trace = getenv("WWHD_INTERP_FADE_TRACE") ? atoi(getenv("WWHD_INTERP_FADE_TRACE")) : 0;
    const uint32_t g = GD(0x101F4808);
    const int16_t before = (int16_t)ld16(g + 0x18);
    f_025F0840_orig(c);
    if (interp::enabled() && !interp::g_hold) interp::fx_monotone_step(before, (int16_t)ld16(g + 0x18));
    if (trace > 0 && before != (int16_t)ld16(g + 0x18)) {
        trace--;
        LOG("[interp] monotone: step %llu pass %llu rate %d -> %d", (unsigned long long)interp::g_logic_steps,
            (unsigned long long)interp::g_passes, before, (int16_t)ld16(g + 0x18));
    }
}
