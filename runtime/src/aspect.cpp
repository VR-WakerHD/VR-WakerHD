#include "mods/map_hud.h"
// Aspect ratio of the TV picture: 16:9 (original), the window's shape, 4:3, 16:10, 21:9 or 32:9.
//
// The game keeps drawing its 1280x720 guest screen. What changes:
//  - 3D: the camera's projection uses the new aspect with the same vertical field of view (Hor+:
//    wider screens see more to the sides). For screens narrower than 16:9 the horizontal field of
//    view is kept and the vertical one grows (Vert+), so nothing of the original view is lost.
//    The culling frustum (mDoLib_clipper) gets the same values, so nothing pops at the new edges.
//  - Render targets (metal_surfaces.mm): screen-shaped buffers are allocated A/(16/9) times wider
//    (or taller) than their guest size; draws keep their guest viewports, which now cover the
//    wider texture, so every full-screen pass (post effects, depth sampling, sea, sky) lines up.
//  - 2D: the HD layouts (nw::lyt) drawn to the TV keep their proportions, centred, and panes near
//    the screen edges move out to the new edges (see "HD layouts" below).
//
// Game side (WWHD addresses, tools/recomp/hooks_aspect.txt):
//   camera_execute 024FFA3C: view.mAspect (+0xD8) = 16/9 constant 1004AAF0 every step   @024FFA98
//   init_phase2    02501F98: the same at camera creation                                @025020E0
//   camera_draw    024FFC40: C_MTXPerspective(proj, mFovy, mAspect, mNear, mFar)         @024FFD60
//   view_setup     024F8068: mDoLib_clipper::setup(mFovy, mAspect, mNear, far) (2 calls)  @024F811C @024F8168
//   dScnName_c::setView 025ADB04: C_MTXPerspective for the file-select scene             @025ADB38
//   nw::lyt::DrawInfo::LoadProjectionMtx 02874038, Pane::CalculateMtx 028766CC, Pane::Draw 02877100
// The aspect is latched once per frame on the main thread at GX2SwapScanBuffers; the render thread
// switches its render-target factors at the matching swap (the value travels with the swap
// command), so a change never lands in the middle of a frame.
#include "aspect.h"
#include "hud_layout.h"
#include "savestate.h"
#include "gfx/stereo.h"
#include "gfx/gamepad_backdrop.h"
#include "button_glyphs.h"
#include "aspect_panes.h"
#include "aspect_picto.h"
#include "pane_name_filter.h"
#include "mods/cemu_pack.h"
#include "mods/play_context.h"
#include "mods/mods.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "gx2/gx2_cmd.h"
#include "runtime.h"
#include "guest_addr.h"
#ifdef WWHD_VR
#include "vr/vr.h"
#include "vr/vr_game.h"
#include "vr/vr_ui.h"
#endif

namespace aspect {
namespace {
constexpr float kBase = 16.0f / 9.0f;

int parse_env_mode(float& custom) {
    const char* e = getenv("WWHD_ASPECT");
    if (!e || !*e) return kOriginal;
    if (!strcmp(e, "window") || !strcmp(e, "match")) return kWindow;
    if (!strcmp(e, "16:9")) return kOriginal;
    if (!strcmp(e, "4:3")) return k4x3;
    if (!strcmp(e, "16:10")) return k16x10;
    if (!strcmp(e, "21:9")) return k21x9;
    if (!strcmp(e, "32:9")) return k32x9;
    float a = 0;
    if (const char* c = strchr(e, ':')) a = (float)atof(e) / (float)atof(c + 1);
    else a = (float)atof(e);
    if (!(a > 0.5f && a < 8.0f)) return kOriginal;
    custom = a;
    return kCustom;
}
int parse_env_hud_mode() {
    const char* e = getenv("WWHD_HUD_ASPECT");
    if (!e || !*e || !strcmp(e, "match") || !strcmp(e, "display") || !strcmp(e, "window")) return kHudMatch;
    if (!strcmp(e, "32:9")) return kHud32x9;
    if (!strcmp(e, "21:9")) return kHud21x9;
    if (!strcmp(e, "16:9")) return kHud16x9;
    return kHudMatch;
}
float g_custom = kBase;
std::atomic<int> g_mode{parse_env_mode(g_custom)};
std::atomic<int> g_hud_mode{parse_env_hud_mode()};
std::atomic<float> g_window{kBase};
// aspect of the frame being built: written by the main thread at the swap, read by the threads
// that compute and record the frame
std::atomic<float> g_game{kBase};
// WWHD_FOV_SCALE=1.5 starts with that gameplay FOV scale (tests; it wins over the saved one)
float env_fov_scale() {
    const char* e = getenv("WWHD_FOV_SCALE");
    const float v = e && *e ? strtof(e, nullptr) : 1.0f;
    return std::isfinite(v) ? std::clamp(v, 0.75f, 2.5f) : 1.0f;
}
std::atomic<float> g_fov_requested{env_fov_scale()}, g_fov_game{1.0f};

}  // namespace
namespace {
// conducting: whether Link conducting with the Wind Waker counts as normal play. The game shows conducting with a
// camera of its own and marks it as such (play +0x5292 is 3 while its metronome, play +0x5BD1, is on); every other
// field is as in normal play. Only his own conducting: his action TactWait or TactPlay (0x9A, 0x9B; daPy_lk_c
// mCurProc +0x65F0), so an event or cutscene (a song taught, a song's effect) keeps the game's camera. Conducting
// stopped (B), the game clears its metronome a step before that mark: the mark alone (3) counts for a few frames more,
// or the view went to the game's camera for one frame and first person was anchored again after it
bool play_camera(bool conducting) {
    const uint32_t play=GD(0x1046F0B0);
    const char* stage=reinterpret_cast<const char*>(mem::ptr(play+0x5134));
    const uint32_t link=ld32(play+GI(0x5B34));
    if(conducting){
        static std::atomic<uint64_t> lastFrame{0};
        const uint32_t proc=link?ld32(link+0x65F0):0;
        const uint64_t frame=game_frame()+1;  // (0: never)
        // (VR, 2026-11-14, a headset video of the Command Melody's lesson: "the note grid shakes and blinks", and the
        // song's playback at its end shook) the lesson's message (the notes to copy, play +0x5BB2/+0x5BB3) comes and
        // goes while he conducts, and the metronome is off between tries and while the song plays back (TactPlay
        // 0x9B): each time this went false, and the VR UI changed between the HUD's size and the shrunk conversation
        // text's, with its height offset, every couple of seconds (the log: "layouts: conversation / cutscene text,
        // drawn at 0.33" and "gameplay HUD, drawn at 1.00" in turn). Now his own conducting (TactWait 0x9A, TactPlay
        // 0x9B) counts with the metronome on or in the conducting event (mode 3), and the message's flags do not end it
        const bool tact=proc==0x9A || proc==0x9B;
        if(tact && (ld8(play+GI(0x5BD1)) || ld8(play+0x5292)==3))lastFrame.store(frame,std::memory_order_relaxed);
        const uint64_t last=lastFrame.load(std::memory_order_relaxed);
        conducting=last && frame<=last+8 && (frame==last || ld8(play+0x5292)==3);
    }
    if(!*stage || !std::strncmp(stage,"sea_T",8) || !std::strncmp(stage,"Name",8) ||
       !std::strncmp(stage,"ENDumi",8) || !link || ld32(play+GI(0x5B2C))!=link ||
       (ld8(play+0x5292) && !conducting) || (!conducting && (ld8(play+GI(0x5BB2)) || ld8(play+GI(0x5BB3)))) ||
       ld8(play+0x5140+12) || ld32(GD(0x101F36CC)) || ld8(GD(0x101EA069)))return false;
    return true;
}
}  // namespace
// Normal play with the player's camera: no event, title, file select or ending, Link controlled.
// Uses the same HD event/control fields as portable saves and fast-forward.
bool gameplay_camera() { return play_camera(false); }
bool gameplay_or_conducting() { return play_camera(true); }
// The event control's mode (play +0x5292, dEvt_control_c::mMode at +0xC2 of play +0x51D0) is 1 in a conversation
// (dEvtMode_TALK_e; 2 a cutscene, 3 a compulsory event such as conducting). The message's own status and state (play
// +0x5BB2, +0x5BB3) are set all through it, so unlike play_camera they do not count; the stage, Link, a stage change,
// a scene overlap and the menus do
bool talk_camera() {
    const uint32_t play=GD(0x1046F0B0);
    const char* stage=reinterpret_cast<const char*>(mem::ptr(play+0x5134));
    const uint32_t link=ld32(play+GI(0x5B34));
    if(!*stage || !std::strncmp(stage,"sea_T",8) || !std::strncmp(stage,"Name",8) ||
       !std::strncmp(stage,"ENDumi",8) || !link || ld32(play+GI(0x5B2C))!=link)return false;
    return ld8(play+0x5292)==1 && !ld8(play+0x5140+12) && !ld32(GD(0x101F36CC)) && !ld8(GD(0x101EA069));
}
// The event running is the event control's id (play +0x52A8, dEvt_control_c::mEventId at +0xD8), set in the same call as
// its mode (2, a cutscene: 0253F138 from each of its starts), so it is known on the event's first frame. Its name is the
// first field of its record in the event manager's list (play +0x52C4: the header, its record count at +4; +4: the
// records, 0xB0 each), as the game finds an event by name (02543F10)
bool redead_camera() {
    const uint32_t play=GD(0x1046F0B0);
    if(ld8(play+0x5292)!=2)return false;
    const int16_t id=int16_t(ld16(play+0x52A8));
    const uint32_t header=ld32(play+0x52C4),records=ld32(play+0x52C8);
    if(id<0 || header<0x10000000u || header>=0x50000000u || records<0x10000000u || records>=0x50000000u-0x100000u ||
       uint32_t(id)>=ld32(header+4))return false;
    const char* name=reinterpret_cast<const char*>(mem::ptr(records+uint32_t(id)*0xB0));
    if(std::strncmp(name,"DEFAULT_RD_CRY",32) && std::strncmp(name,"DEFAULT_RD_ATTACK",32))return false;
    const uint32_t link=ld32(play+GI(0x5B34));
    return link && ld32(play+GI(0x5B2C))==link && !ld8(play+0x5140+12) && !ld32(GD(0x101F36CC)) && !ld8(GD(0x101EA069));
}
// A Poe (profile 0xD4) entering Link orders an event without a name (daPw_c 0244F960, its only one: order with id -1) and
// stops the camera where it was. The event control keeps its first actor's process id (play +0x5294, mPt1 at +0xC4), set
// with its mode, so the Poe is noted when it orders. Process ids are not used twice
namespace { std::atomic<uint32_t> g_poePid{~0u}; }
void event_ordered(uint32_t actor) {
    constexpr uint16_t kPoe=0xD4;
    if(actor>=0x10000000u && actor<0x50000000u && ld16(actor+8)==kPoe)g_poePid.store(ld32(actor+4));
}
bool poe_camera() {
    const uint32_t play=GD(0x1046F0B0),pid=g_poePid.load(std::memory_order_relaxed);
    if(pid==~0u || ld8(play+0x5292)!=2 || ld16(play+0x52A8)!=0xFFFF || ld32(play+0x5294)!=pid)return false;
    const uint32_t link=ld32(play+GI(0x5B34));
    return link && ld32(play+GI(0x5B2C))==link && !ld8(play+0x5140+12) && !ld32(GD(0x101F36CC)) && !ld8(GD(0x101EA069));
}
namespace {
float gameplay_fov_scale() {
    const float scale=g_fov_game.load();
    if(scale==1.0f)return scale;
    // Check at the camera/clipper call so an event beginning this tick is already
    // excluded. Never write the camera's authored FOV back into guest memory.
    return gameplay_camera() ? scale : 1.0f;
}

float clamp_aspect(float a) { return std::fmin(std::fmax(a, 1.0f), 4.0f); }

// horizontal/vertical widening of the 16:9 view for aspect a
void factors(float a, float& kx, float& ky) {
    kx = a >= kBase ? a / kBase : 1.0f;
    ky = a >= kBase ? 1.0f : kBase / a;
}

bool same(float a, float b) { return std::fabs(a - b) <= 1e-4f * std::fmax(1.0f, std::fabs(a)); }

// the main camera's projection: is this the game's standard aspect (16:9 or one we put there)?
// aspects this module stored into the camera (a switch back to 16:9 replaces leftovers)
float g_stored[4] = {};
bool ours(float v) {
    for (float x : g_stored)
        if (x && same(v, x)) return true;
    return false;
}
void remember(float v) {
    if (same(v, kBase) || ours(v)) return;
    memmove(g_stored + 1, g_stored, sizeof g_stored - sizeof *g_stored);
    g_stored[0] = v;
}
bool standard_aspect(float v) { return same(v, kBase) || same(v, g_game) || ours(v); }
float vert_plus_fovy_rad(float fovy, float ky) { return ky == 1.0f ? fovy : 2.0f * std::atan(std::tan(fovy * 0.5f) * ky); }
float vert_plus_fovy(float fovyDeg, float ky) {
    return ky == 1.0f ? fovyDeg : vert_plus_fovy_rad(fovyDeg * (float)M_PI / 180.0f, ky) * 180.0f / (float)M_PI;
}
// f(fovy), f(aspect) of a projection / clipper call of the main camera (fovy in degrees, or radians)
// With original FOV at 16:9 every hook leaves the game's values untouched.
bool original() { return g_game == kBase; }
// VR (vr/vr.h): the headset's field of view replaces the camera's, in the picture and the culling
bool vr_projection_args(Cpu* c, int fovyReg, int aspectReg, bool radians) {
#ifdef WWHD_VR
    vr::Fov f;
    if (!vr::projection(f)) return false;
    // the telescope (docs/VR_TELESCOPE.md): both eyes drawn with the headset's field of view narrowed by the game's
    // own magnification; the frame still goes to the compositor with the headset's field of view, so the narrower
    // picture fills the view: magnified, in stereo, with head tracking
    const float gameFovy = (float)c->f[fovyReg].ps0;
    const float mag = vr::game::telescope_magnification(radians ? gameFovy * 180.0f / (float)M_PI : gameFovy);
    if (mag > 1.0001f) {
        const float t = 1.0f / mag;
        f.up = std::atan(std::tan(f.up) * t);
        f.down = std::atan(std::tan(f.down) * t);
        f.left = std::atan(std::tan(f.left) * t);
        f.right = std::atan(std::tan(f.right) * t);
    }
    const float fovy = radians ? 2.0f * f.up : vr::fovy_degrees(f);
    c->f[aspectReg].ps0 = c->f[aspectReg].ps1 = vr::fov_aspect(f);
    c->f[fovyReg].ps0 = c->f[fovyReg].ps1 = fovy;
    return true;
#else
    (void)c; (void)fovyReg; (void)aspectReg; (void)radians;
    return false;
#endif
}
void adjust_projection_args(Cpu* c, int fovyReg, int aspectReg, bool radians = false, bool gameplayCamera = true) {
    if (vr_projection_args(c, fovyReg, aspectReg, radians)) return;
    const float fov = gameplayCamera ? gameplay_fov_scale() : 1.0f;
    if (original() && fov == 1.0f && !ours((float)c->f[aspectReg].ps0)) return;
    if (!standard_aspect((float)c->f[aspectReg].ps0)) return;  // a special aspect (demo): leave it
    remember(g_game);
    float kx, ky;
    factors(g_game, kx, ky);
    float fovy = (float)c->f[fovyReg].ps0;
    c->f[aspectReg].ps0 = c->f[aspectReg].ps1 = g_game;
    float angle = radians ? vert_plus_fovy_rad(fovy, ky * fov) : vert_plus_fovy(fovy, ky * fov);
    if (fov != 1.0f) angle = std::min(angle, radians ? 110.0f * (float)M_PI / 180.0f : 110.0f);
    c->f[fovyReg].ps0 = c->f[fovyReg].ps1 = angle;
}
}  // namespace

float layout_scale(float fovyDeg) {
    if (!(fovyDeg > 1.0f && fovyDeg < 170.0f)) return 0.0f;
    float kx = 1.0f, ky = 1.0f, fov = 1.0f;
    if (!original() || g_fov_game.load() != 1.0f) {  // (as adjust_projection_args: 16:9 at the authored FOV is the game's)
        factors(g_game, kx, ky);
        fov = gameplay_fov_scale();
    }
    float angle = vert_plus_fovy(fovyDeg, ky * fov);
    if (fov != 1.0f) angle = std::min(angle, 110.0f);
    const float t = std::tan(angle * (float)M_PI / 360.0f);
    return t > 0 ? 360.0f * ky / t : 0.0f;
}

float scene_tan_half_fovy(float fovyDeg) {
    if (!(fovyDeg > 1.0f && fovyDeg < 170.0f)) return 0.0f;
    float kx = 1.0f, ky = 1.0f, fov = 1.0f;
    if (!original() || g_fov_game.load() != 1.0f) {  // (as layout_scale)
        factors(g_game, kx, ky);
        fov = gameplay_fov_scale();
    }
    float angle = vert_plus_fovy(fovyDeg, ky * fov);
    if (fov != 1.0f) angle = std::min(angle, 110.0f);
    return std::tan(angle * (float)M_PI / 360.0f);
}

const char* mode_name(int m) {
    static const char* n[kModes] = {"16:9 (original)", "Match window", "16:10", "21:9", "32:9", "custom", "4:3"};
    return m >= 0 && m < kModes ? n[m] : "?";
}
float mode_value(int m) {
    switch (m) {
    case kOriginal: return kBase;
    case k4x3: return 4.0f / 3.0f;
    case k16x10: return 16.0f / 10.0f;
    case k21x9: return 64.0f / 27.0f;  // 2560x1080 / 3440x1440-class monitors sold as 21:9
    case k32x9: return 32.0f / 9.0f;
    case kCustom: return g_custom;
    default: return 0;
    }
}
int mode() { return g_mode.load(std::memory_order_relaxed); }
void set_mode(int m) {
    if (m < 0 || m >= kModes) return;
    g_mode = m;
    LOG("[aspect] %s", mode_name(m));
}
int hud_mode() { return g_hud_mode.load(std::memory_order_relaxed); }
void set_hud_mode(int m) {
    if (m < 0 || m >= kHudModes) return;
    if (g_hud_mode.load(std::memory_order_relaxed) == m) return;
    g_hud_mode = m;
    // No tree-wide dirty: calculate_aspect_pane marks a HUD pane dirty whenever the transform or the
    // offset applied to it changes (set_offset), including back to the authored place, so a pane picks
    // the new shape up on its next calculation, after a menu or a pause too.
    LOG("[aspect] HUD constrain %s", hud_mode_name(m));
}
const char* hud_mode_name(int m) {
    static const char* n[kHudModes] = {"Match display aspect ratio", "32:9", "21:9", "16:9"};
    return m >= 0 && m < kHudModes ? n[m] : "?";
}
float hud_mode_value(int m) {
    switch (m) {
    case kHud32x9: return 32.0f / 9.0f;
    case kHud21x9: return 64.0f / 27.0f;  // (as mode_value)
    case kHud16x9: return kBase;
    default: return 0;  // kHudMatch: the picture's own shape
    }
}
bool hud_mode_fits(int m, float display) {
    if (m == kHudMatch) return true;
    const float v = hud_mode_value(m);
    return v > 0.0f && (!(display > 0.0f) || v <= display + 1.0e-3f);
}
namespace {
float hud_aspect(float display) {
    if (!(display > 0.5f)) display = kBase;
    float h = hud_mode_value(hud_mode());
    if (!(h > 0.0f) || h > display) h = display;  // never wider than the picture the HUD sits in
    return h;
}
}
void hud_factors(float display, float& kx, float& ky) {
    if (!(display > 0.5f)) display = kBase;
    const float h = hud_aspect(display);
    if (h == display) { factors(display, kx, ky); return; }  // Match/unapplied: exactly the picture's factors
    ky = display >= kBase ? 1.0f : kBase / display;
    kx = (h / kBase) * ky;  // (h/kBase on a wide picture; on a tall one the HUD shares its vertical growth)
}
float hud_shape() { return hud_aspect(game()); }
float hud_anchor_extra(float base_width) {
    return 0.5f * base_width * (hud_aspect(game()) / kBase - 1.0f);
}
void set_window_aspect(float a) {
    if (!(a > 0.1f && a < 20.0f)) return;
    // Continuous resizes keep coarse steps, but exact preset-shaped windows must agree with
    // their presets (1280x960 otherwise rounds 4/3 to 1.335 and loses a target row).
    float q = std::round(a * 200.0f) / 200.0f;
    for (float preset : {4.0f / 3.0f, 16.0f / 10.0f, 64.0f / 27.0f, 32.0f / 9.0f})
        if (std::fabs(a - preset) <= 0.0025f) { q = preset; break; }
    if (std::fabs(q - kBase) < 0.006f) q = kBase;  // a 16:9 window (rounded pixel sizes) is 16:9
    g_window.store(q, std::memory_order_relaxed);
}
float requested() {
#ifdef WWHD_VR
    // VR: render targets shaped like the headset's eyes (often narrower than 1:1): the symmetric field both eyes
    // share (each eye drawn with its own projection only reshapes the targets: on_swap)
    if (vr::Fov f; vr::projection(f)) return std::fmin(std::fmax(vr::fov_aspect(f), 0.5f), 4.0f);
#endif
    if(float pack=mods::cemu::aspect_ratio())return pack;
    int m = mode();
    const float window = g_window.load(std::memory_order_relaxed) /
        (stereo::requestedMode == stereo::FullSBS ? 2.0f : 1.0f);
    if (m == kWindow) return clamp_aspect(window);
    float v = mode_value(m);
    // Monitors sold under one name differ (21:9 is 2560x1080 = 64:27 but 3440x1440 = 43:18),
    // so a preset within 1 % of the window fills it instead of leaving thin bars. g_window is
    // quantised by set_window_aspect, so the choice is stable while a window is resized.
    if ((m == k4x3 || m == k16x10 || m == k21x9 || m == k32x9) && std::fabs(window - v) <= 0.01f * v)
        v = window;
    return clamp_aspect(v);
}
float game() { return g_game; }
float fov_scale() { return g_fov_requested.load(); }
void set_fov_scale(float scale) {
    if(!std::isfinite(scale))return;
    g_fov_requested=std::clamp(scale,0.75f,2.5f);
    LOG("[camera] gameplay FOV scale %.2f (cutscenes excluded)",g_fov_requested.load());
}
static uint64_t g_swaps = 0, g_changed_swap = 0;
uint64_t game_frame() { return g_swaps; }
// the swap at which the wind compass (ControlWind_00's P_WindDirectionBase_00) was last drawn, +1 (0: never)
static std::atomic<uint64_t> g_wind_compass_drawn{0};
bool wind_compass_shown() {
    const uint64_t drawn = g_wind_compass_drawn.load(std::memory_order_relaxed);
    return drawn && game_frame() + 1 <= drawn + 4;
}
// (sea_chart_panel) the chart panel's two rectangles, the swap each was last drawn at (+1, 0: never) and the stage then;
// written by the render thread's Pane::Draw (hook_02877100), read by the game thread's tablet (vr_game.cpp
// update_handheld). (chart_live) the selected chart's live parts, from the same hook
static std::mutex g_chart_mu;
static ChartPanel g_chart_panel{};
static uint64_t g_chart_icon_drawn = 0, g_chart_pic_drawn = 0, g_chart_arrowL_drawn = 0, g_chart_arrowR_drawn = 0;
static char g_chart_stage[8] = {};
struct ChartParts {
    float baseX = 0, baseY = 0, baseScale = 0, markX = 0, markY = 0;
    uint64_t baseFrame = 0, markFrame = 0;
    uint8_t markAlpha = 0, layerAlpha = 0, posAlpha = 0;
};
static ChartParts g_chart_parts;
static void read_stage(char out[8]) {
    const char* st = reinterpret_cast<const char*>(mem::ptr(GD(0x1046F0B0) + 0x5134));  // (the stage's name, vr_hooks.cpp)
    std::memcpy(out, st, 8);
}
float on_swap() {
    // test aid: WWHD_ASPECT_AT=frame:aspect,... switches the aspect at those swaps (aspect 0 = window)
    static uint64_t swaps = 0;
    static std::vector<std::pair<uint64_t, float>> at = [] {
        std::vector<std::pair<uint64_t, float>> v;
        if (const char* e = getenv("WWHD_ASPECT_AT"))
            for (char* p = (char*)e; *p;) {
                uint64_t f = strtoull(p, &p, 10);
                if (*p++ != ':') break;
                v.push_back({f, (float)strtod(p, &p)});
                while (*p == ',') p++;
            }
        return v;
    }();
    swaps++;
    g_swaps = swaps;
    g_fov_game=g_fov_requested.load();
    for (auto& [f, v] : at)
        if (f == swaps) {
            if (v == 0) set_mode(kWindow);
            else if (same(v, kBase)) set_mode(kOriginal);
            else { g_custom = v; set_mode(kCustom); }
        }
    float a = requested();
    bool changed = !same(a, g_game);
    // the GPU work of the frame being submitted now was built with the camera of the previous
    // frame (the painter draws the previous pass's lists): render targets follow one swap later
    float render = g_game.load();
    g_game = a;
    if (changed) {
        LOG("[aspect] game aspect %.4f from swap %llu", a, (unsigned long long)swaps);
        g_changed_swap = swaps;
    }
#ifdef WWHD_VR
    // (docs/VR_EYE_PROJECTION.md) each eye drawn with its own projection: the render targets take the eyes' own shape
    // (one swap later, as the game's), while the game keeps the symmetric field's aspect for its camera and everything
    // sized from it (its shadow cascades, the water's reflection camera: given the eyes' narrower shape they covered
    // less than the picture, and shadows and reflections came out wrong in the headset, PS VR2 2026-11-03)
    static float shape = 0;
    const float previous = shape;
    const float eye = vr::eye_image_aspect();
    shape = eye > 0 ? std::fmin(std::fmax(eye, 0.5f), 4.0f) : 0.0f;
    if (previous > 0) return previous;
#endif
    return render;
}

}  // namespace aspect

// ---- instruction hooks (tools/recomp/hooks_aspect.txt)
using namespace aspect;
// camera_execute / init_phase2: stfs f0 (16/9), view.mAspect
// (the stored value is the 16/9 constant; at 16:9 nothing is touched)
static void store_aspect(Cpu* c) {
    if (original() || !standard_aspect((float)c->f[0].ps0)) return;
    remember(game());
    c->f[0].ps0 = c->f[0].ps1 = game();
}
extern "C" void site_024FFA98(Cpu* c) { store_aspect(c); }
extern "C" void site_025020E0(Cpu* c) { store_aspect(c); }
// camera_draw: C_MTXPerspective(view.mProjMtx, f1 fovy, f2 aspect, f3 near, f4 far)
extern "C" void site_024FFD60(Cpu* c) { adjust_projection_args(c, 1, 2); }
// camera_draw: sead::PerspectiveProjection::set(camera+0x66C, f1 near, f2 far, f3 mFovy * pi/180,
// f4 mAspect), the projection the HD renderer draws the scene with (its matrices at camera+0x8B8,
// +0x8F8). The aspect reaches it through view.mAspect, the fovy only through this hook: without it
// a taller screen got the 16:9 picture cropped at the sides instead of Vert+.
extern "C" void site_0250007C(Cpu* c) { adjust_projection_args(c, 3, 4, true); }
// view_setup: mDoLib_clipper::setup(f1 fovy, f2 aspect, f3 near, f4 far)
static void stereo_clipper(Cpu* c) {
    adjust_projection_args(c, 1, 2);
#ifdef WWHD_VR
    if (stereo::requestedXR) {
        // VR: both eyes are the centre camera moved sideways by up to the larger eye offset: widen the
        // culling by that offset at the near plane
        const float nearPlane = std::max(1.0f, float(c->f[3].ps0));
        const float eye = std::max(std::fabs(stereo::requestedEyeOffset[0].load()), std::fabs(stereo::requestedEyeOffset[1].load()));
        const float tanX = std::tan(float(c->f[1].ps0) * float(M_PI) / 360.0f) * float(c->f[2].ps0);
        c->f[2].ps0 *= 1.0f + eye / (nearPlane * std::max(tanX, 1e-3f));
        c->f[2].ps1 = c->f[2].ps0;
        // (vr.drawDistance, docs/VR_PERFORMANCE.md "Draw distance") the culling's far plane at that share of the far
        // plane the game asks for in this very call (it scales with the game's own distance changes): actors, scenery,
        // grass and trees past it are culled. Never in front of the near plane. vr::game::draw_distance says when
        // (the game's normal play camera only)
        const float share = vr::game::draw_distance();
        if (share < 1.0f) {
            const float far = float(c->f[4].ps0);
            const float cut = std::max(far * share, float(c->f[3].ps0));
            if (cut < far) {
                static float loggedFar = 0, loggedShare = 0;
                static int logs = 0;
                if ((far != loggedFar || share != loggedShare) && logs < 20) {
                    ++logs, loggedFar = far, loggedShare = share;
                    LOG("[vr] draw distance: culling to %.0f of the game's %.0f units (vr.drawDistance %.2f)", cut, far, share);
                }
                c->f[4].ps0 = c->f[4].ps1 = cut;
            }
        }
        return;
    }
#endif
    if (stereo::requestedMode == stereo::Off) return;
    // A conservative union of both off-axis views. Widen culling only, never
    // the visible camera. Include the largest shift at the near plane.
    const float nearPlane=std::max(1.0f,float(c->f[3].ps0));
    const float projectionX = 1.0f / (std::tan(float(c->f[1].ps0)*float(M_PI)/360.0f)*float(c->f[2].ps0));
    const float margin=stereo::requestedDepth.load()*stereo::eyeDistanceAtUnitDepth * projectionX *
        (1.0f/nearPlane + 1.0f/stereo::requestedConvergence.load());
    c->f[2].ps0 *= 1.0f+margin;
    c->f[2].ps1 = c->f[2].ps0;
}
void aspect::clipper_setup_args(Cpu* c) { stereo_clipper(c); }
extern "C" void site_024F811C(Cpu* c) { stereo_clipper(c); }
extern "C" void site_024F8168(Cpu* c) { stereo_clipper(c); }
// dScnName_c::setView: C_MTXPerspective (file select)
extern "C" void site_025ADB38(Cpu* c) { adjust_projection_args(c, 1, 2, false, false); }

// ---- The Picto Box (issue #303, aspect_picto.h): the photo and its subjects are the 16:9 part of the
// wider (taller) picture, as on a Wii U, not the whole picture squeezed into the 800x450 photo.
//   dSnap_packet::draw 025BF250: copies the finder's frame out of the TV picture (colour, then depth)
//     with drawColorTexture / drawDepthTexture(renderer, view, viewport, r6 scale, r7 position):
//     float pairs on the stack, texture coordinates of the 1280x720 screen. The depth copy reuses
//     the position (sp+0x28), so it is moved once, at the colour copy.
//   dSnap_packet::DebugDraw 025BFDC0 (the capture: draw, then the subjects): the TV projection, copied
//     to the stack and narrowed to the finder's frame, goes to matrixProjectionCtor (r4), which the
//     subjects are drawn with into the photo's alpha channel (their ids, counted by Judge), and,
//     halved, to setProjectionMtx(mpProjection, r4), which dSnap_project uses for the subjects'
//     expected areas (CalcArea2D).
// The factors are the frame's (game()), as the TV picture's targets and projection. The camera's
// projection is off-centre in the Picto Box (m[1][2] = 0.35: the finder sits above the screen
// centre), so in a taller picture its 16:9 part sits off the centre too; the rectangle follows it.
// At 16:9 nothing is touched.
// (VR fork, docs/VR_PICTO_BOX.md) In a VR session the TV picture is the left eye's, taller than 16:9 (Vert+), and the
// head aims it: parity with the Wii U's framing means nothing there, what counts is that the photo is what is seen
// inside the viewfinder's frame, a layout centred on the eye picture. So there the 16:9 part is the centred one: the
// copy's rectangle is not moved by the projection's off-centre terms, and the subjects' projection is narrowed about
// the screen's centre (its off-centre terms scaled with it), so the subjects counted are the ones in that same part.
namespace {
bool picto_vr() {
#ifdef WWHD_VR
    vr::Fov f;
    return vr::projection(f);
#else
    return false;
#endif
}
bool picto_log() {
    static const bool on = getenv("WWHD_PICTO_LOG") != nullptr;
    return on;
}
// test aid: WWHD_PICTO_FULL_PICTURE=1 keeps the earlier behaviour (the whole wider picture squeezed
// into the photo, subjects found in all of it), for comparisons
bool picto_16x9() {
    static const bool full = getenv("WWHD_PICTO_FULL_PICTURE") != nullptr;
    return !full;
}
void picto_factors(float& kx, float& ky) {
    factors(game(), kx, ky);
    if (!picto_16x9()) kx = ky = 1.0f;
#ifdef WWHD_VR
    // (VR fork) the viewfinder drawn at vr.pictoBoxSize of its size, centred: the frame's part is that much smaller
    // again, in both directions (the copy and the subjects' projection, about the screen's centre)
    if (picto_16x9() && picto_vr()) {
        const float s = vr::game::picto_frame_scale();
        if (s > 0.0f && s < 1.0f) kx /= s, ky /= s;
    }
#endif
}
// the off-centre terms m[0][2], m[1][2] of the TV projection the photo is taken from (DebugDraw's
// context: frame +0x18 the projection, its matrix at +0x44, as getProjectionMtx 0274D83C returns it)
float g_picto_m02 = 0.0f, g_picto_m12 = 0.0f;
// (VR fork) its scale terms m[0][0], m[1][1]: how much the finder's narrowing scaled the subjects' projection
float g_picto_m00 = 0.0f, g_picto_m11 = 0.0f;
// the TV copy's scale (and position) pairs at r6 (r7)
void picto_crop(Cpu* c, bool movePosition) {
    float kx, ky;
    picto_factors(kx, ky);
    const bool centred = picto_vr();  // (VR fork) the centred 16:9 part: the frame's
    const uint32_t scale = c->r[6], position = c->r[7];
    float sx = (float)ldf32(scale), sy = (float)ldf32(scale + 4);
    float px = (float)ldf32(position), py = (float)ldf32(position + 4);
    if (picto_log())
        LOG("[picto] %s copy: scale %.4f %.4f position %.4f %.4f, picture x%.4f wide x%.4f tall", movePosition ? "colour" : "depth",
            sx, sy, px, py, kx, ky);
    if (kx == 1.0f && ky == 1.0f) return;
#ifdef WWHD_VR
    // (VR fork) the picture copied is the left eye's, which covers its own field: off-centre across against the UI
    // layer's, where the viewfinder is drawn (each eye sees more to its own side; vr_vulkan.cpp eye_part places the
    // black the same way). The frame's part (picto_factors: the 16:9 share and the viewfinder's size) goes there
    vr::Fov drawn, eye;
    if (centred && picto_16x9() && vr::projection(drawn) && vr::eye_field(0, eye)) {
        const float l = std::tan(eye.left), r = std::tan(eye.right), u = std::tan(eye.up), d = std::tan(eye.down);
        picto::to_eye_picture(px, sx, 1.0f / kx, std::tan(drawn.right), l, r);
        picto::to_eye_picture(py, sy, 1.0f / ky, std::tan(drawn.up), -u, -d);
        if (picto_log())
            LOG("[picto] VR: the left eye's field %.3f..%.3f across, %.3f..%.3f up (tangents): copy scale %.4f %.4f position %.4f %.4f",
                l, r, d, u, sx, sy, px, py);
    } else
#endif
    {
        picto::crop_to_16x9(px, sx, kx, centred ? 0.0f : -g_picto_m02);
        picto::crop_to_16x9(py, sy, ky, centred ? 0.0f : g_picto_m12);
    }
    stf32(scale, sx);
    stf32(scale + 4, sy);
    if (!movePosition) return;
    stf32(position, px);
    stf32(position + 4, py);
}
// a row-major 4x4 projection on the stack
void picto_projection(uint32_t m) {
    float kx, ky;
    picto_factors(kx, ky);
    if (kx == 1.0f && ky == 1.0f && !picto_log()) return;
    float v[16];
    for (int i = 0; i < 16; i++) v[i] = (float)ldf32(m + 4 * i);
    if (picto_log())
        LOG("[picto] subject projection: x %.5f %.5f %.5f y %.5f %.5f %.5f, picture x%.4f wide x%.4f tall", v[0], v[1],
            v[2], v[4], v[5], v[6], kx, ky);
    if (kx == 1.0f && ky == 1.0f) return;
    const float m0 = v[0], m5 = v[5];
    picto::narrow_to_16x9(v, kx, ky);
    stf32(m, v[0]);
    stf32(m + 20, v[5]);
    // (VR fork) about the screen's centre, as the copy: the TV projection's off-centre term, scaled by the finder's
    // narrowing (this matrix's scale over the TV's), grows with the picture's factor too
    if (picto_vr()) {
        if (kx != 1.0f) v[2] = picto::centred_offset(v[2], m0, g_picto_m00, g_picto_m02, kx);
        if (ky != 1.0f) v[6] = picto::centred_offset(v[6], m5, g_picto_m11, g_picto_m12, ky);
        stf32(m + 8, v[2]);
        stf32(m + 24, v[6]);
        if (picto_log()) LOG("[picto] VR: subject projection about the screen's centre: off-centre %.5f %.5f", v[2], v[6]);
    }
}
}  // namespace
// DebugDraw: bl draw(packet, r4 context): note the TV projection's off-centre terms
extern "C" void site_025BFDF8(Cpu* c) {
    g_picto_m02 = g_picto_m12 = g_picto_m00 = g_picto_m11 = 0.0f;
    const uint32_t frame = ld32(c->r[4]), projection = frame ? ld32(frame + 0x18) : 0;
    if (!projection) return;
    g_picto_m02 = (float)ldf32(projection + 0x44 + 8);
    g_picto_m12 = (float)ldf32(projection + 0x44 + 24);
    g_picto_m00 = (float)ldf32(projection + 0x44);
    g_picto_m11 = (float)ldf32(projection + 0x44 + 20);
    if (picto_log()) LOG("[picto] TV projection off-centre %.5f %.5f", g_picto_m02, g_picto_m12);
}
// draw: bl drawColorTexture (the finder's frame of the TV colour picture)
extern "C" void site_025BF5D0(Cpu* c) { picto_crop(c, true); }
// draw: bl drawDepthTexture (the same frame of the TV depth; the position was moved at the colour copy)
extern "C" void site_025BF7C0(Cpu* c) { picto_crop(c, false); }
// DebugDraw: bl matrixProjectionCtor(adjusted, r4 matrix, 0): the subjects' projection
extern "C" void site_025BFFB0(Cpu* c) { picto_projection(c->r[4]); }
// DebugDraw: bl setProjectionMtx(mpProjection, r4 matrix, 0): dSnap_project's projection
extern "C" void site_025C0004(Cpu* c) { picto_projection(c->r[4]); }

// dSnap_packet::Execute, after Judge (r31 the packet): debug, WWHD_PICTO_LOG=1 logs each photo's
// result and its subjects (registered objects with pixels in the photo: id type, pixels, pixels per
// expected area, bounding box in the 800x450 photo)
extern "C" void site_025BE898(Cpu* c) {
    if (!picto_log()) return;
    const uint32_t snap = c->r[31];
    LOG("[picto] photo at aspect %.4f: result %u detail %u, %d registered", game(), ld32(snap + 0xF68),
        ld8(snap + 0xF6C), (int)ld32(snap + 0x9C));
    for (int i = 0, n = std::min<int>((int)ld32(snap + 0x9C), 63); i < n; i++) {
        const uint32_t o = snap + 0xA0 + 0x3C * i;
        const int pixels = (int)ld32(o + 0x20);
        if (!pixels) continue;
        LOG("[picto]   subject %d: type 0x%02X pixels %d ratio %.3f box %d,%d-%d,%d", i, ld8(o + 0x18), pixels,
            (float)ldf32(o + 0x24), (int16_t)ld16(o + 0x28), (int16_t)ld16(o + 0x2A), (int16_t)ld16(o + 0x2C),
            (int16_t)ld16(o + 0x2E));
    }
}

// ---- HD layouts (nw::lyt, WWHD's nw4f): TV draws see the 16:9 layout space centred in the wider
// screen, panes near the left/right edges move out to the new edges.
//   DrawInfo::LoadProjectionMtx 02874038: GX2SetVertexUniformReg(uProjection, 16, DrawInfo+0).
//     The layers' DrawInfos hold a perspective projection (fovy 40, aspect 16/9; the layout plane
//     at z = -989 maps 1 unit to 1 pixel). For TV-shaped render targets the x row is divided by kx
//     (y row by ky) for the upload: everything keeps its proportions, centred.
//   Pane (nw::lyt::Pane): +0x00 sibling link (next), +0x08 vtable, +0x0C parent, +0x14 child list
//     sentinel, +0x1C translate x/y/z, +0x34 scale x/y, +0x3C size w/h, +0x44 flags, +0x48 global
//     matrix 3x4, +0x80 name. Pane::CalculateMtx 028766CC (vtable, recursive over children),
//     Pane::Draw 02877100 (plain panes; layout roots).
//   Which screen a layout goes to is only known on the render thread (TV and GamePad layouts share
//     DrawInfos; they are recorded on threads that don't bind the target): projection uploads and
//     root draws are tagged in the command stream (OP_SET_PROJ_REGS, OP_LAYOUT_ROOT, gx2_core.cpp).
//   Anchoring, while a TV layout's root computes its matrices: each pane with a rule in the pane
//     table (aspect_panes.h kRules: HUD at the edges, full-screen backgrounds, frames, markers placed
//     at an actor...) gets its translation/scale from it, and roots the game moved off 0,0 to an
//     actor's projected position are scaled by kx, ky. The translation/scale is changed only for
//     the call (dirty bit forced so the matrix is recomputed), so animations and game code keep
//     their values. Draw calls of panes without a rule (menus, content) are clipped to the native
//     region; panes with one cover the expanded picture.
extern "C" {
void f_02874038_orig(Cpu* c);
void f_028766CC_orig(Cpu* c);
void f_02877100_orig(Cpu* c);
}
namespace aspect {
namespace {
constexpr uint32_t kPaneFlags = 0x44, kPaneMtxDirty = 0x10, kPaneGlobal = 0x48;
constexpr uint32_t kPaneParent = 0x0C, kPaneChildren = 0x14, kPaneTrans = 0x1C, kPaneScale = 0x34, kPaneSize = 0x3C, kPaneName = 0x80;

std::mutex g_root_mu;
// layout root pane -> the swaps at which it was last drawn to the TV and to the GamePad. Some layouts
// are drawn to both in the same frame with the same matrices (the Wind's Requiem compass, the
// screen wipes, the title menus): they are TV layouts while the TV draws them. Following the last
// report instead flipped them between anchored and not every few frames (the Wind's Requiem
// backdrop letterboxed and full screen in turn). Their GamePad draws then see TV matrices, which
// for these layouts only means full-screen backgrounds stretched past the GamePad's edges.
struct RootSeen { uint32_t root; uint64_t tv, drc; uint32_t loggedSeq = 0; };
std::vector<RootSeen> g_root_tv;
// (note_ui_scene_change) the game's UI scene changes counted; the frame and scene of the last one
std::atomic<uint32_t> g_uiSceneSeq{0}, g_uiSceneDescriptor{0};
std::atomic<uint64_t> g_uiSceneFrame{0};
bool root_on_tv(uint32_t root) {
    std::lock_guard<std::mutex> lk(g_root_mu);
    for (auto& e : g_root_tv)
        if (e.root == root) return e.tv && (e.tv >= e.drc || game_frame() + 1 <= e.tv + 3);
    return true;  // not reported (yet): layouts are TV layouts unless seen on the GamePad
}
// a layout's name for the log: its root's and its first child's (the layout's own top pane; the root's list sentinel +14
// holds the first child's link, at the child's +0)
std::string layout_name(uint32_t root) {
    auto pane_name = [](uint32_t p) {
        const char* n = (const char*)mem::ptr(p + kPaneName);
        return std::string(n, strnlen(n, 24));
    };
    const uint32_t first = ld32(root + kPaneChildren);
    const bool child = first && first != root + kPaneChildren && first >= mem::kMem2Start && first < mem::kMem2End;
    return pane_name(root) + "/" + (child ? pane_name(first) : std::string("-"));
}
// (2026-12-08, the owner: the save screen paused the game and did not show on the tablet; the first-seen log below
// cannot say where a layout drawn before goes) for 120 game frames after each change of the game's UI scene, every
// layout drawn, with the picture it went to, once a change; at most 60 lines a change
void log_layout_after_scene_change(RootSeen& e, bool tv) {
    const uint32_t seq = g_uiSceneSeq.load(std::memory_order_relaxed);
    if (!seq || e.loggedSeq == seq || game_frame() > g_uiSceneFrame.load(std::memory_order_relaxed) + 120) return;
    static uint32_t countedSeq = 0, count = 0;
    if (countedSeq != seq) countedSeq = seq, count = 0;
    if (++count > 60) return;
    e.loggedSeq = seq;
    LOG("[aspect] after the game's UI change to scene %08X: layout %s drawn to the %s", g_uiSceneDescriptor.load(),
        layout_name(e.root).c_str(), tv ? "TV picture" : "GamePad picture");
}
void set_root_tv(uint32_t root, bool tv) {
    std::lock_guard<std::mutex> lk(g_root_mu);
    uint64_t now = game_frame() + 1;  // +1: 0 means never
    for (auto& e : g_root_tv)
        if (e.root == root) {
            (tv ? e.tv : e.drc) = now;
            log_layout_after_scene_change(e, tv);
            return;
        }
    if (g_root_tv.size() > 256) g_root_tv.erase(g_root_tv.begin());
    g_root_tv.push_back({root, tv ? now : 0, tv ? 0 : now});
    log_layout_after_scene_change(g_root_tv.back(), tv);
    // (2026-12-08, VR's handheld GamePad: the treasure charts and the save screen missing on it) which screen each layout
    // is first drawn to, by its root's first child's name (the layout's own top pane; the root's list sentinel +14
    // holds the first child's link, at the child's +0). The first 300 layouts a session
    static int logged = 0;
    if (logged < 300) {
        ++logged;
        LOG("[aspect] layout %s first drawn to the %s", layout_name(root).c_str(), tv ? "TV picture" : "GamePad picture");
    }
}

// the anchoring state each root's matrices were last computed with: a root whose state changes
// (its screen became known, the aspect changed) recomputes its whole tree once
std::vector<std::pair<uint32_t, bool>> g_root_calc;
bool anchor_changed(uint32_t root, bool anchor) {
    std::lock_guard<std::mutex> lk(g_root_mu);
    for (auto& e : g_root_calc)
        if (e.first == root) {
            bool ch = e.second != anchor;
            e.second = anchor;
            return ch;
        }
    if (g_root_calc.size() > 256) g_root_calc.erase(g_root_calc.begin());
    g_root_calc.push_back({root, anchor});
    return true;  // first time seen: its cached matrices may come from another aspect (save state, earlier session)
}

// offsets applied to anchored panes in their last matrix calculation (root children and placed
// roots): the draw hook tells panes the game parked off the 16:9 screen from panes we moved there.
// Returns true when the pane's matrix was built with another offset: an offset that goes back to
// zero (the HUD constraint, a rule that stopped applying) leaves a stale matrix that must be
// recomputed just as a new offset does; the draw hook would otherwise take it for a parked pane.
std::unordered_map<uint32_t, std::pair<float, float>> g_offsets;
bool set_offset(uint32_t pane, float dx, float dy) {
    std::lock_guard<std::mutex> lk(g_root_mu);
    if (dx == 0.0f && dy == 0.0f) return g_offsets.erase(pane) != 0;
    auto it = g_offsets.find(pane);
    if (it != g_offsets.end() && it->second.first == dx && it->second.second == dy) return false;
    g_offsets[pane] = {dx, dy};
    return true;
}
std::pair<float, float> offset_of(uint32_t pane) {
    std::lock_guard<std::mutex> lk(g_root_mu);
    auto it = g_offsets.find(pane);
    return it == g_offsets.end() ? std::pair<float, float>{0, 0} : it->second;
}

std::string_view name_of(uint32_t pane) {
    const char* n = (const char*)mem::ptr(pane + kPaneName);
    return std::string_view(n, strnlen(n, 24));
}
bool is_leaf(uint32_t pane) { return ld32(pane + kPaneChildren) == pane + kPaneChildren; }
bool has_child(uint32_t pane, std::string_view n) {
    uint32_t sentinel = pane + kPaneChildren;
    for (uint32_t child = ld32(sentinel); child != sentinel; child = ld32(child))
        if (name_of(child) == n) return true;
    return false;
}
// the pane's rule (aspect_panes.h kRules), nullptr for content
// (2026-12-06, the 90 fps investigation) remembered per pane while everything rule_for reads is the same: its name, its
// place, size and scale, whether it is a leaf and a child of the root, and its first child (has_child's list). The
// spike lines of the owner's logs had this hook's work (calculate_aspect_pane, vr_pane_action) in the 60-70 ms frames
// as the HUD comes in after a load: every pane, every frame, looked up its own rule and each of its parents' again,
// a scan of the rule table with name compares and child scans each. The rule returned is the one rule_for would
// return for the same inputs: only the repeated lookups are saved. (Game thread and drawing threads: thread_local)
const panes::PaneRule* rule_of(uint32_t pane) {
    uint32_t parent = ld32(pane + kPaneParent);
    const uint32_t tx = ld32(pane + kPaneTrans), ty = ld32(pane + kPaneTrans + 4);
    const uint32_t sw = ld32(pane + kPaneSize), sh = ld32(pane + kPaneSize + 4);
    const uint32_t kx = ld32(pane + kPaneScale), ky = ld32(pane + kPaneScale + 4);
    const uint32_t firstChild = ld32(pane + kPaneChildren);
    const bool rootChild = parent && !ld32(parent + kPaneParent), leaf = is_leaf(pane);
    uint64_t name8 = 0;
    std::memcpy(&name8, mem::ptr(pane + kPaneName), 8);
    struct Memo {
        uint32_t tx, ty, sw, sh, kx, ky, firstChild;
        uint64_t name8;
        bool rootChild, leaf;
        std::string name;
        const panes::PaneRule* rule;
    };
    static thread_local std::unordered_map<uint32_t, Memo> memo;
    auto it = memo.find(pane);
    if (it != memo.end()) {
        const Memo& m = it->second;
        if (m.tx == tx && m.ty == ty && m.sw == sw && m.sh == sh && m.kx == kx && m.ky == ky &&
            m.firstChild == firstChild && m.name8 == name8 && m.rootChild == rootChild && m.leaf == leaf &&
            m.name == name_of(pane))
            return m.rule;
    }
    float w = (float)ldf32(pane + kPaneSize) * std::fabs((float)ldf32(pane + kPaneScale));
    float h = (float)ldf32(pane + kPaneSize + 4) * std::fabs((float)ldf32(pane + kPaneScale + 4));
    const panes::PaneRule* r = panes::rule_for(name_of(pane), rootChild, leaf,
                           (float)ldf32(pane + kPaneTrans), (float)ldf32(pane + kPaneTrans + 4), w, h,
                           [pane](std::string_view child) { return has_child(pane, child); });
    if (memo.size() > 8192) memo.clear();  // (layouts come and go: old panes' entries dropped now and then)
    memo[pane] = Memo{tx, ty, sw, sh, kx, ky, firstChild, name8, rootChild, leaf, std::string(name_of(pane)), r};
    return r;
}
// root children placed at the edges or at an actor: the draw hook tells panes the game parked off the
// 16:9 screen from panes these offsets moved there
bool moved_root_child(const panes::PaneRule* r) {
    return r && (r->rule == panes::Rule::Hud || r->rule == panes::Rule::Projected);
}
// HUD-only rules follow the constrained HUD aspect; full-screen fills, frames and world markers keep
// the picture's own aspect.
bool hud_rule(const panes::PaneRule* r) {
    return r && (r->rule == panes::Rule::Hud || r->rule == panes::Rule::Anchored ||
                 r->rule == panes::Rule::Slide);
}

bool has_world_anchor(uint32_t pane, int depth = 0) {
    if (depth > 32) return false;
    if (panes::is_marker(name_of(pane))) return true;
    uint32_t sentinel = pane + kPaneChildren;
    for (uint32_t child = ld32(sentinel); child != sentinel; child = ld32(child))
        if (has_world_anchor(child, depth + 1)) return true;
    return false;
}

thread_local uint32_t t_root = 0;   // layout root whose matrices are being computed
thread_local bool t_anchor = false; // ... and it is a TV layout at another aspect ratio
thread_local uint32_t t_native_pane = 0;  // VR: the pane calculated next keeps its 16:9 place (vr_ui.h)
}  // namespace
}  // namespace aspect

#ifdef WWHD_VR
// VR: which of the game's TV layouts' panes the VR view shows (vr_ui.h, docs/VR_UI.md). The gameplay HUD is not shown
// (the VR view's wrist HUD, vr_wrist_hud.h, takes its place); the action prompt and the dialogue are.
namespace aspect {
namespace {
constexpr uint32_t kPaneAlpha = 0x45;  // nw::lyt::Pane::m_Alpha (+0x44 flags, +0x46 global alpha)
}  // namespace
}  // namespace aspect
static bool calculate_baton_bar(Cpu* c, uint32_t pane);
static bool calculate_wind_compass(Cpu* c, uint32_t pane, uint32_t parent);
static bool calculate_vr_pane(Cpu* c, uint32_t pane, uint32_t parent);
static bool calculate_auction(Cpu* c, uint32_t pane, uint32_t parent);
static bool calculate_minigame_ui(Cpu* c, uint32_t pane, uint32_t parent);
// what the VR view does with `pane` of the layout rooted at `root` (vr_ui.h): its area from it and its parents, and the
// action for it now; `chainTop` gets the name of its parent that is the root's child (for the log)
static vr::ui::Action vr_pane_action(uint32_t pane, uint32_t root, vr::ui::Area& area, std::string_view& chainTop);
#endif

// Pane::CalculateMtx(this, DrawInfo&, bool parentDirty)
static void calculate_aspect_pane(Cpu* c) {
    using namespace aspect;
    uint32_t pane = c->r[3];
    uint32_t parent = ld32(pane + kPaneParent);
    float kx, ky, hkx, hky;
    factors(g_game, kx, ky);
    hud_factors(g_game, hkx, hky);
    if (!parent) {  // a layout's root: decide for the whole tree
        uint32_t saveRoot = t_root;
        bool saveAnchor = t_anchor;
        t_root = pane;
        t_anchor = (kx != 1.0f || ky != 1.0f) && root_on_tv(pane);
        // Only roots identified as world markers use projected placement. Menu selectors and map
        // layers also translate their roots, but those translations stay in native layout space.
        float tx = (float)ldf32(pane + kPaneTrans), ty = (float)ldf32(pane + kPaneTrans + 4);
        bool placed = t_anchor && (tx != 0.0f || ty != 0.0f) && has_world_anchor(pane);
        // debug: WWHD_ASPECT_LOG=1 logs each placed root (name, translation) once per name
        static const bool log_roots = getenv("WWHD_ASPECT_LOG") != nullptr;
        if (log_roots && placed) {
            static std::mutex mu;
            static std::unordered_map<std::string, int> seen;
            std::string nm(name_of(pane));
            std::lock_guard<std::mutex> lk(mu);
            if (seen[nm]++ == 0) LOG("[aspect] placed root '%s' at %.1f, %.1f", nm.c_str(), tx, ty);
        }
        // matrices are only recomputed for dirty panes: after an aspect change, the whole tree
        if (anchor_changed(pane, t_anchor) || (g_changed_swap && g_swaps - g_changed_swap < 4)) c->r[5] = 1;
        if (placed) { stf32(pane + kPaneTrans, tx * kx); stf32(pane + kPaneTrans + 4, ty * ky); }
        set_offset(pane, placed ? tx * (kx - 1.0f) : 0.0f, placed ? ty * (ky - 1.0f) : 0.0f);
        f_028766CC_orig(c);
        if (placed) { stf32(pane + kPaneTrans, tx); stf32(pane + kPaneTrans + 4, ty); }
        t_root = saveRoot;
        t_anchor = saveAnchor;
        return;
    }
#ifdef WWHD_VR
    if (calculate_baton_bar(c, pane)) return;
    if (calculate_wind_compass(c, pane, parent)) return;
    if (calculate_auction(c, pane, parent)) return;
    if (calculate_minigame_ui(c, pane, parent)) return;
    if (calculate_vr_pane(c, pane, parent)) return;
#endif
    if (!t_anchor) {
        if (parent == t_root) set_offset(pane, 0, 0);
        f_028766CC_orig(c);
        return;
    }
    float tx = (float)ldf32(pane + kPaneTrans), ty = (float)ldf32(pane + kPaneTrans + 4);
    float sx = (float)ldf32(pane + kPaneScale), sy = (float)ldf32(pane + kPaneScale + 4);
    float nx = tx, ny = ty, nsx = sx, nsy = sy;
    const panes::PaneRule* rule = rule_of(pane);
#ifdef WWHD_VR
    // the VR view keeps this pane at its 16:9 place (vr_ui.h Action::NativePlace: the dialogue's box while layouts
    // are shrunk), decided by calculate_vr_pane for this pane
    if (rule && t_native_pane == pane) rule = nullptr;
    t_native_pane = 0;
#endif
    if (rule) {
        float w = (float)ldf32(pane + kPaneSize) * std::fabs(sx), h = (float)ldf32(pane + kPaneSize + 4) * std::fabs(sy);
        const float rkx = hud_rule(rule) ? hkx : kx, rky = hud_rule(rule) ? hky : ky;
        auto t = panes::apply(*rule, tx, ty, sx, sy, w, h, rkx, rky);
        nx = t.x; ny = t.y; nsx = t.sx; nsy = t.sy;
    }
    bool moved = nx != tx || ny != ty, scaled = nsx != sx || nsy != sy, offset_changed = false;
    // debug: WWHD_ASPECT_LOG=1 logs each moved or stretched pane once per layout root and name
    static const bool log_panes = getenv("WWHD_ASPECT_LOG") != nullptr;
    if (log_panes && (moved || scaled)) {
        static std::mutex mu;
        static std::unordered_map<std::string, int> seen;
        std::string key = std::string(name_of(t_root)) + "/" + std::string(name_of(pane));
        std::lock_guard<std::mutex> lk(mu);
        if (seen[key]++ == 0) LOG("[aspect] %s '%s' %.1f,%.1f x%.3f,%.3f -> %.1f,%.1f x%.3f,%.3f", scaled ? "stretched" : "moved",
                                  key.c_str(), tx, ty, sx, sy, nx, ny, nsx, nsy);
    }
#ifdef WWHD_VR
    // VR normal play: the edge HUD drawn nearer the view's centre and smaller (vr::game::hud_layout; panes placed at
    // actors and everything else keep their places and sizes)
    if (float inset = 1, size = 1; rule && rule->rule == panes::Rule::Hud && parent == t_root &&
                                   vr::game::hud_layout(inset, size)) {
        nx *= inset;
        ny *= inset;
        nsx *= size;
        nsy *= size;
        moved = nx != tx || ny != ty;
        scaled = nsx != sx || nsy != sy;
    }
#endif
    if (parent == t_root || rule) offset_changed = set_offset(pane, nx - tx, ny - ty);
    if (moved || scaled || offset_changed) st8(pane + kPaneFlags, ld8(pane + kPaneFlags) | kPaneMtxDirty);  // recompute with the offsets
    if (moved) { stf32(pane + kPaneTrans, nx); stf32(pane + kPaneTrans + 4, ny); }
    if (scaled) { stf32(pane + kPaneScale, nsx); stf32(pane + kPaneScale + 4, nsy); }
    f_028766CC_orig(c);
    if (moved) { stf32(pane + kPaneTrans, tx); stf32(pane + kPaneTrans + 4, ty); }
    if (scaled) { stf32(pane + kPaneScale, sx); stf32(pane + kPaneScale + 4, sy); }
}

#ifdef WWHD_VR
// the mini-game the game runs (dComIfG_play_c::mMiniGameType, gameInfo + 0x5CEA; mods/play_context.h): 0 none, set by
// the games themselves (vr_ui.h minigame_display_shown)
static uint8_t minigame_type() { return ld8(GD(0x1046F0B0) + GI(0x5CEA)); }
// the boat race's result layout (BoatRaceResult_00: its rupees N_GetRupy_00 and Perfect N_Perfect_00 beside its time)
static bool is_boat_race_result(uint32_t root) {
    return root && aspect::has_child(root, "N_GetRupy_00") && aspect::has_child(root, "N_Perfect_00") &&
           aspect::has_child(root, "N_Time_00");
}
// a pane of a TV layout as the VR view has it (vr_ui.h): calculated transparent (true: done here), or kept at its 16:9
// place (t_native_pane, for calculate_aspect_pane), or as the game calculates it
static vr::ui::Action vr_pane_action(uint32_t pane, uint32_t root, vr::ui::Area& area, std::string_view& chainTop) {
    using namespace aspect;
    // the pane and its parents up to the layout's root
    vr::ui::Link chain[16];
    int n = 0;
    uint32_t top = 0;
    for (uint32_t p = pane; p && n < 16; p = ld32(p + kPaneParent)) {
        const uint32_t up = ld32(p + kPaneParent);
        if (!up) break;  // the root
        const panes::PaneRule* r = rule_of(p);
        chain[n++] = {name_of(p), up == root, r && r->rule == panes::Rule::Hud};
        if (up == root) top = p;
    }
    // the telescope's overlay: the layout's child of the root is Telescope_00's N_All_00 (with N_Mode_00 in it)
    const bool telescope = top && name_of(top) == "N_All_00" && has_child(top, "N_Mode_00");
    area = vr::ui::classify(chain, n, telescope);
    chainTop = top ? name_of(top) : std::string_view{};
    // the main HUD's green timer (L_Time_00, "0:00"): gameplay HUD as the other timers are (N_Time_00, the swim timer),
    // hidden in first person; it has no aspect rule of its own, so it was shown (reported in the headset at load-in)
    if (area == vr::ui::Area::Other && chainTop == "L_Time_00") area = vr::ui::Area::Hud;
    // (2026-12-09, the owner: the mini-games' displays seen in first person, and only during them) the mini-games'
    // displays the wrist HUD has nothing of: shown while the game runs one of them, hidden as before everywhere else
    if (vr::ui::minigame_display_shown(chainTop, minigame_type(), top && is_boat_race_result(root)))
        area = vr::ui::Area::Other;
    const bool anchorItself = n > 0 && chain[0].parentIsRoot && chain[0].name == "N_Position_00";
    return vr::ui::action(area, anchorItself, vr::ui::state());
}

// VR, while Link conducts: the Wind Waker's bar (BatonInput_00: the beat N_InputPoint_00 at y 321, the notes
// N_BatonSign_00 at 245, at the top of the TV picture) drawn about the middle of the view instead, the notes just above
// its centre and the beat just below. At the top it was at the edge of what the lenses show (reported in the headset:
// the notes to play and the ones played could not be seen). The message window's own N_BatonSign_00 (a song's notes
// at -26) is not moved
static bool calculate_baton_bar(Cpu* c, uint32_t pane) {
    using namespace aspect;
    constexpr float kBarMiddle = (245.0f + 321.0f) * 0.5f;
    if (!t_root || !root_on_tv(t_root) || !vr::game::conducting_view()) return false;
    const std::string_view name = name_of(pane);
    if (name != "N_InputPoint_00" && name != "N_BatonSign_00") return false;
    const float ty = (float)ldf32(pane + kPaneTrans + 4);
    if (ty < 200) return false;
    const float ny = ty - kBarMiddle;
    set_offset(pane, 0, ny - ty);
    st8(pane + kPaneFlags, ld8(pane + kPaneFlags) | kPaneMtxDirty);
    stf32(pane + kPaneTrans + 4, ny);
    f_028766CC_orig(c);
    stf32(pane + kPaneTrans + 4, ty);
    return true;
}

// VR: the wind compass after the Wind's Requiem (ControlWind_00: everything in its N_All_00 round the compass's centre
// at 446,-169, the TV picture's lower right) drawn in the middle of the view, at kWindCompassSize of its TV size
// whatever the layouts are drawn at (outside normal play a third: vr.textZoomOut). In the corner, and shrunk with the
// layouts, it was not seen in the headset, in first person or third. Its backdrop W_BG_00 (a full-screen window) stays.
// The OK button (ControlWindOK_00's L_Btn_00 at 446,50, above it) moves with it
static bool calculate_wind_compass(Cpu* c, uint32_t pane, uint32_t parent) {
    using namespace aspect;
    constexpr float kCentreX = 446, kCentreY = -169, kWindCompassSize = 0.6f;
    if (!t_root || !vr::active() || !root_on_tv(t_root)) return false;
    const float tx = (float)ldf32(pane + kPaneTrans), ty = (float)ldf32(pane + kPaneTrans + 4);
    if (ld32(parent + kPaneParent) == t_root) {
        // in the compass's N_All_00 (told apart from other layouts' by its N_JpJa_00, the compass letters)
        if (name_of(parent) != "N_All_00" || name_of(pane) == "W_BG_00" || !has_child(parent, "N_JpJa_00")) return false;
    } else if (parent != t_root || !wind_compass_shown() || name_of(pane) != "L_Btn_00" ||
               std::fabs(tx - kCentreX) > 1 || std::fabs(ty - 50) > 1) {
        return false;
    }
    const float k = kWindCompassSize / std::max(0.1f, vr::layout_scale());
    const float sx = (float)ldf32(pane + kPaneScale), sy = (float)ldf32(pane + kPaneScale + 4);
    const float nx = (tx - kCentreX) * k, ny = (ty - kCentreY) * k;
    set_offset(pane, nx - tx, ny - ty);
    st8(pane + kPaneFlags, ld8(pane + kPaneFlags) | kPaneMtxDirty);
    stf32(pane + kPaneTrans, nx);
    stf32(pane + kPaneTrans + 4, ny);
    stf32(pane + kPaneScale, sx * k);
    stf32(pane + kPaneScale + 4, sy * k);
    f_028766CC_orig(c);
    stf32(pane + kPaneTrans, tx);
    stf32(pane + kPaneTrans + 4, ty);
    stf32(pane + kPaneScale, sx);
    stf32(pane + kPaneScale + 4, sy);
    return true;
}

// VR first person: the Auction's bid round (Auction_00) in the middle of the view. Its A meter (N_Meter_00, at -7,-280:
// the bottom edge) and its bid box (N_AuctionRupy_00, which slides to the top-left corner while bidding) sat at the
// TV picture's edges, outside what the lenses show; the meter, hidden as HUD before, was never seen and no bid could
// be made (a player's log, 2026-12-06; asked for: "make sure its in view in the center so you can see it in 1st
// person"). Both are moved, at kAuctionSize of their TV size whatever the layouts are drawn at: the meter just below
// the view's centre, the bid box just above it. The game's own fades and animations still run (only the place and
// size are set for the calculation, then given back)
static bool calculate_auction(Cpu* c, uint32_t pane, uint32_t parent) {
    using namespace aspect;
    constexpr float kAuctionSize = 0.6f, kMeterY = -70.0f, kBoxY = 80.0f;
    if (!t_root || !vr::active() || !root_on_tv(t_root) || !vr::ui::state().firstPerson) return false;
    if (ld32(parent + kPaneParent) != t_root || name_of(parent) != "N_All_00") return false;
    const std::string_view name = name_of(pane);
    const bool meter = name == "N_Meter_00", box = name == "N_AuctionRupy_00";
    if (!meter && !box) return false;
    if (!has_child(parent, "N_Meter_00") || !has_child(parent, "N_AuctionRupy_00")) return false;  // (Auction_00's)
    const float ls = std::max(0.1f, vr::layout_scale());
    const float k = kAuctionSize / ls;
    const float tx = (float)ldf32(pane + kPaneTrans), ty = (float)ldf32(pane + kPaneTrans + 4);
    const float sx = (float)ldf32(pane + kPaneScale), sy = (float)ldf32(pane + kPaneScale + 4);
    const float nx = 0.0f, ny = (meter ? kMeterY : kBoxY) / ls;
    static bool logged = false;
    if (!logged) {
        logged = true;
        LOG("[vr] auction: its meter and bid box drawn in the middle of the view (first person; %.2f of their TV size)",
            double(kAuctionSize));
    }
    set_offset(pane, nx - tx, ny - ty);
    st8(pane + kPaneFlags, ld8(pane + kPaneFlags) | kPaneMtxDirty);
    stf32(pane + kPaneTrans, nx);
    stf32(pane + kPaneTrans + 4, ny);
    stf32(pane + kPaneScale, sx * k);
    stf32(pane + kPaneScale + 4, sy * k);
    f_028766CC_orig(c);
    stf32(pane + kPaneTrans, tx);
    stf32(pane + kPaneTrans + 4, ty);
    stf32(pane + kPaneScale, sx);
    stf32(pane + kPaneScale + 4, sy);
    return true;
}

// VR: the mini-games' displays brought into view (2026-12-09, the owner: "make sure the UI would be visible", and only
// during the mini-games). At the TV picture's edges they were outside what the lenses show, as the Auction's meter was
// (the edge HUD at 0.5 of the way out was still out of view: vr.hudInset). Each is drawn as the edge HUD is, at
// vr.hudInset of the way from the view's centre and vr.hudSize of its size, whatever the layouts are drawn at:
// - Sploosh Kaboom (BattleshipGame_00's N_All_00, with N_Score_00 and N_Squid_00): the shots left, squids, score;
// - the cannon game (CannonGame_00's N_All_00, with N_Battleship_00 and N_Battery_00): the cannonballs left, the
//   targets, the cannon's angle;
// - the boat race's result (BoatRaceResult_00): its rupees, time and Perfect;
// - the main HUD's green timer (L_Time_00: its clock at 0,-300 in the part) and hit counter (L_RupySwordCounter_00),
//   only while the game runs a mini-game (minigame_type), as they are shown (vr_ui.h minigame_display_shown).
// Those layouts are the mini-games' own (no other layout has those panes), which the game shows only in them. The
// game's own fades and animations still run (only the place and size are set for the calculation, then given back)
static bool calculate_minigame_ui(Cpu* c, uint32_t pane, uint32_t parent) {
    using namespace aspect;
    if (!t_root || !vr::active() || !root_on_tv(t_root) || !parent) return false;
    const std::string_view name = name_of(pane);
    float cx = 0, cy = 0;  // the display's own centre in the pane's frame (the green timer's clock is below its origin)
    const char* what = nullptr;
    if (parent == t_root) {
        if (name == "L_Time_00" || name == "L_RupySwordCounter_00") {
            if (minigame_type() == 0) return false;
            what = name == "L_Time_00" ? "the green timer" : "the hit counter";
            if (name == "L_Time_00") cy = -300;
        } else if (is_boat_race_result(t_root)) {
            what = "the boat race's result";
        } else {
            return false;
        }
    } else if (ld32(parent + kPaneParent) == t_root && name_of(parent) == "N_All_00") {
        if (has_child(parent, "N_Score_00") && has_child(parent, "N_Squid_00")) what = "Sploosh Kaboom's display";
        else if (has_child(parent, "N_Battleship_00") && has_child(parent, "N_Battery_00")) what = "the cannon game's display";
        else return false;
    } else {
        return false;
    }
    float inset = 1, size = 1;
    vr::game::hud_inset_size(inset, size);
    const float ls = std::max(0.1f, vr::layout_scale());
    const float tx = (float)ldf32(pane + kPaneTrans), ty = (float)ldf32(pane + kPaneTrans + 4);
    const float sx = (float)ldf32(pane + kPaneScale), sy = (float)ldf32(pane + kPaneScale + 4);
    const float k = size / ls;
    // its centre (the pane's place plus its own centre) drawn at `inset` of the way out, its size at `size`
    const float nx = (tx + cx * sx) * inset / ls - cx * sx * k, ny = (ty + cy * sy) * inset / ls - cy * sy * k;
    static std::string logged;
    if (logged.find(what) == std::string::npos) {
        logged += what;
        LOG("[vr] mini-game: %s drawn in view (%.0f%% of the way to the edges, %.0f%% of its size; mini-game %u)", what,
            double(inset * 100.0f), double(size * 100.0f), unsigned(minigame_type()));
    }
    set_offset(pane, nx - tx, ny - ty);
    st8(pane + kPaneFlags, ld8(pane + kPaneFlags) | kPaneMtxDirty);
    stf32(pane + kPaneTrans, nx);
    stf32(pane + kPaneTrans + 4, ny);
    stf32(pane + kPaneScale, sx * k);
    stf32(pane + kPaneScale + 4, sy * k);
    f_028766CC_orig(c);
    stf32(pane + kPaneTrans, tx);
    stf32(pane + kPaneTrans + 4, ty);
    stf32(pane + kPaneScale, sx);
    stf32(pane + kPaneScale + 4, sy);
    return true;
}

static bool calculate_vr_pane(Cpu* c, uint32_t pane, uint32_t parent) {
    using namespace aspect;
    if (!t_root || !root_on_tv(t_root) || !parent) return false;
    vr::ui::Area area;
    std::string_view topName;
    const vr::ui::Action act = vr_pane_action(pane, t_root, area, topName);
    // (diagnostics) each layout element drawn on the TV in VR, once: its name, area and what VR does with it (finding
    // the green "0:00" banner that showed at load-in)
    if (!topName.empty()) {
        static std::mutex seenMu;
        static std::vector<std::string> seen;
        std::lock_guard<std::mutex> lk(seenMu);
        if (std::find(seen.begin(), seen.end(), std::string(topName)) == seen.end() && seen.size() < 200) {
            seen.emplace_back(topName);
            LOG("[vr ui] layout element %.*s: area %d, %s", int(topName.size()), topName.data(), int(area),
                act == vr::ui::Action::Transparent ? "hidden" : act == vr::ui::Action::NativePlace ? "16:9 place" : "shown");
        }
    }
    if (act == vr::ui::Action::NativePlace) t_native_pane = pane;
    if (act != vr::ui::Action::Transparent) return false;
    // the gameplay HUD: calculated with alpha 0, the game's alpha again after the call (nothing else changes)
    if (!topName.empty()) {  // logged by the HUD element (the root's child), once
        static std::mutex mu;
        static std::vector<std::string> logged;
        std::lock_guard<std::mutex> lk(mu);
        if (std::find(logged.begin(), logged.end(), std::string(topName)) == logged.end() && logged.size() < 64) {
            logged.emplace_back(topName);
            LOG("[vr] HUD: %.*s not shown in VR (%s)", int(topName.size()), topName.data(),
                area == vr::ui::Area::Telescope ? "the telescope's overlay, outside its view"
                                                : "the wrist HUD shows hearts, items and rupees");
        }
    }
    const uint8_t alpha = ld8(pane + kPaneAlpha);
    st8(pane + kPaneAlpha, 0);
    st8(pane + kPaneFlags, ld8(pane + kPaneFlags) | kPaneMtxDirty);
    f_028766CC_orig(c);
    st8(pane + kPaneAlpha, alpha);
    st8(pane + kPaneFlags, ld8(pane + kPaneFlags) | kPaneMtxDirty);
    return true;
}
#endif

extern "C" void hook_028766CC(Cpu* c) {
    // HUD fades (mods/hud_fade.h): the hearts, rupees and magic bar fade by their own alpha (+0x45), which
    // the calculation passes on to the children that inherit alpha; set only for the call
    const uint32_t pane = c->r[3];
    // a pane no fade or prompt check is about (pane_name_filter.h)
    if (pane_name_filter::skip((const char*)mem::ptr(pane + kPaneName))) return calculate_aspect_pane(c);
    const float fade = mods::hud_fade_alpha_of(pane);
    if (fade < 1.f) {
        const uint8_t a0 = ld8(pane + 0x45);
        st8(pane + 0x45, uint8_t(a0 * fade));
        button_glyphs::calculate_pane(c, calculate_aspect_pane);
        st8(pane + 0x45, a0);
        return;
    }
    button_glyphs::calculate_pane(c, calculate_aspect_pane);
}

// Private bounded producer diagnostics: count Draw and DrawSelf separately so an
// inherited-alpha skip remains visible without changing any selection/render gate.
static void trace_gamepad_backdrop_pane(const char* stage, uint32_t pane) {
    using namespace aspect;
    static const uint64_t first = [] {
        const char* e = std::getenv("WWHD_GAMEPAD_BACKDROP_LOG");
        return e && *e ? std::strtoull(e, nullptr, 10) : ~uint64_t{0};
    }();
    if (game_frame() < first) return;
    const auto name = name_of(pane);
    const bool exact = name == "P_BgPattern_00";
    char lower[25]{};
    for (size_t i = 0; i < name.size(); ++i) {
        const char ch = name[i];
        lower[i] = ch >= 'A' && ch <= 'Z' ? char(ch + ('a' - 'A')) : ch;
    }
    const float width = float(ldf32(pane+kPaneSize));
    const float height = float(ldf32(pane+kPaneSize+4));
    const bool candidate = !std::strcmp(stage, "DrawSelf") &&
        (std::strstr(lower, "bg") || std::strstr(lower, "back") ||
         (width >= 1200.f && height >= 680.f));
    if (!exact && !candidate) return;
    // Separate quotas keep inactive exact-name panes from hiding actual candidates.
    static std::atomic<unsigned> exactCount{0}, candidateCount{0};
    auto& count = exact ? exactCount : candidateCount;
    if (count.fetch_add(1, std::memory_order_relaxed) >= 100) return;
    LOG("[backdrop producer] stage=%s name=%.*s game_frame=%llu pane=%08X flags=%02X alpha=%u inheritedAlpha=%u enabled=%d requested=%d capture=%d recording=%d size=%.3f,%.3f",
        stage, int(name.size()), name.data(), (unsigned long long)game_frame(), pane, ld8(pane+0x44),
        ld8(pane+0x45), ld8(pane+0x46),
        int(gfx::gamepad_backdrop::enabled.load()),
        int(gfx::gamepad_backdrop::capture_requested.load()),
        int(gfx::gamepad_backdrop::capture_enabled()), int(gx2::recording_display_list()),
        float(ldf32(pane+kPaneSize)), float(ldf32(pane+kPaneSize+4)));
}

// Pane::Draw(this, DrawInfo&): the render thread reports where each layout root is drawn. The
// game thread can't tell: TV and GamePad layouts share DrawInfos and are recorded on threads that
// don't bind the targets.
extern "C" void hook_02877100(Cpu* c) {
    using namespace aspect;
    uint32_t pane = c->r[3];
    trace_gamepad_backdrop_pane("Draw", pane);
    if(guestmods::maphud::hide_pane(pane))return;
    static const uint64_t trace_frame = getenv("WWHD_ASPECT_TRACE_FRAME") ? strtoull(getenv("WWHD_ASPECT_TRACE_FRAME"), nullptr, 10) : 0;
    if (trace_frame && game_frame() == trace_frame) {
        auto trace = [](auto&& self, uint32_t p, int depth) -> void {
            if (depth > 32) return;
            LOG("[pane] %08X parent=%08X name=%.24s flags=%02X base=%02X t=%.3f,%.3f size=%.3f,%.3f global=%.3f,%.3f scale=%.3f,%.3f", p, ld32(p + kPaneParent), (const char*)mem::ptr(p+kPaneName), ld8(p+kPaneFlags), ld8(p+0x47), (float)ldf32(p+kPaneTrans), (float)ldf32(p+kPaneTrans+4), (float)ldf32(p+kPaneSize), (float)ldf32(p+kPaneSize+4), (float)ldf32(p+kPaneGlobal+12), (float)ldf32(p+kPaneGlobal+28), (float)ldf32(p+kPaneGlobal), (float)ldf32(p+kPaneGlobal+20));
            uint32_t sentinel=p+kPaneChildren;
            for(uint32_t ch=ld32(sentinel);ch!=sentinel;ch=ld32(ch)) self(self,ch,depth+1);
        };
        if (!ld32(pane+kPaneParent)) trace(trace,pane,0);
    }
    // a pane no play-context, hiding or prompt check is about (pane_name_filter.h)
    const bool plain = pane_name_filter::skip((const char*)mem::ptr(pane + kPaneName));
    if (!plain || mods::play_context_logs_panes())
        mods::play_context_pane(pane);  // the message's parts, the Picto Box screens... (returns at once unless wanted)
#ifdef WWHD_VR
    if (vr::active() && name_of(pane) == "P_WindDirectionBase_00" && (ld8(pane + kPaneFlags) & 1))
        g_wind_compass_drawn.store(game_frame() + 1, std::memory_order_relaxed);
    // (2026-12-09, the handheld GamePad's chart copy: sea_chart_panel) the sea map menu's chart icon and chart picture
    // (MenuMap_00's L_BtnMapIcon_01 / L_TreMap_00, names no other layout has), as drawn: the pane's global matrix
    // (+0x48, rows of 4: x scale/skew, translation at +12; y at +16.., translation at +28) and size (+0x3C), in the
    // layout's 1280x720 centred, y-up units, here as the GamePad picture's 0..1 from its top left. Both are centred on
    // their place (origin 0 in MenuMap_00.bflyt). Read only
    if (vr::active() && (ld8(pane + kPaneFlags) & 1)) {
        const std::string_view n = name_of(pane);
        const bool icon = n == "L_BtnMapIcon_01", pic = !icon && n == "L_TreMap_00";
        const bool arrowL = !icon && !pic && n == "L_TreMapArrowL_00", arrowR = !icon && !pic && !arrowL && n == "L_TreMapArrowR_00";
        if (arrowL || arrowR) {  // (the paging arrows: their place, as the icon's below)
            const float m00 = ldf32(pane + kPaneGlobal), m01 = ldf32(pane + kPaneGlobal + 4);
            const float m10 = ldf32(pane + kPaneGlobal + 16), m11 = ldf32(pane + kPaneGlobal + 20);
            const float x = ldf32(pane + kPaneGlobal + 12), y = ldf32(pane + kPaneGlobal + 28);
            const float w = ldf32(pane + kPaneSize) * std::hypot(m00, m10), h = ldf32(pane + kPaneSize + 4) * std::hypot(m01, m11);
            if (std::isfinite(x) && std::isfinite(y) && w > 1.0f && h > 1.0f && w < 4000.0f && h < 4000.0f) {
                const float r[4] = {0.5f + (x - w * 0.5f) / 1280.0f, 0.5f - (y + h * 0.5f) / 720.0f,
                                    0.5f + (x + w * 0.5f) / 1280.0f, 0.5f - (y - h * 0.5f) / 720.0f};
                std::lock_guard<std::mutex> lk(g_chart_mu);
                std::memcpy(arrowL ? g_chart_panel.arrowL : g_chart_panel.arrowR, r, sizeof r);
                (arrowL ? g_chart_arrowL_drawn : g_chart_arrowR_drawn) = game_frame() + 1;
            }
        }
        if (icon || pic) {
            const float m00 = ldf32(pane + kPaneGlobal), m01 = ldf32(pane + kPaneGlobal + 4);
            const float m10 = ldf32(pane + kPaneGlobal + 16), m11 = ldf32(pane + kPaneGlobal + 20);
            const float x = ldf32(pane + kPaneGlobal + 12), y = ldf32(pane + kPaneGlobal + 28);
            const float w = ldf32(pane + kPaneSize) * std::hypot(m00, m10), h = ldf32(pane + kPaneSize + 4) * std::hypot(m01, m11);
            if (std::isfinite(x) && std::isfinite(y) && w > 1.0f && h > 1.0f && w < 4000.0f && h < 4000.0f) {
                const float r[4] = {0.5f + (x - w * 0.5f) / 1280.0f, 0.5f - (y + h * 0.5f) / 720.0f,
                                    0.5f + (x + w * 0.5f) / 1280.0f, 0.5f - (y - h * 0.5f) / 720.0f};
                char stage[8];
                read_stage(stage);
                std::lock_guard<std::mutex> lk(g_chart_mu);
                std::memcpy(icon ? g_chart_panel.icon : g_chart_panel.chart, r, sizeof r);
                (icon ? g_chart_icon_drawn : g_chart_pic_drawn) = game_frame() + 1;
                std::memcpy(g_chart_stage, stage, 8);
                static float logged[2][4] = {{-9, -9, -9, -9}, {-9, -9, -9, -9}};
                float* l = logged[icon ? 0 : 1];
                if (std::fabs(l[0] - r[0]) + std::fabs(l[1] - r[1]) + std::fabs(l[2] - r[2]) + std::fabs(l[3] - r[3]) > 0.02f) {
                    std::memcpy(l, r, sizeof r);
                    LOG("[vr] sea map's chart %s drawn at %.0f,%.0f to %.0f,%.0f of the GamePad screen (854x480)",
                        icon ? "icon" : "picture", r[0] * 854, r[1] * 480, r[2] * 854, r[3] * 480);
                }
            }
        }
        // (chart_live) the selected chart's parts (TreMap_00's panes inside L_TreMap_00, not the sliding L_TreMapL_00 /
        // L_TreMapR_00): the paper's global place and scale, the treasure mark's global place, and the own alphas (+0x45)
        // of the mark, the first drawing layer and the layers' parent
        const bool base = n == "P_TreMapBase_00", mark = !base && n == "P_TreasureMark_00";
        const bool layer = !base && !mark && n == "P_DummyTreMap_00", pos = !base && !mark && !layer && n == "N_StandardPos_00";
        if (base || mark || layer || pos) {
            bool inCentre = false;
            uint32_t up = ld32(pane + kPaneParent);
            for (int i = 0; i < 10 && up >= mem::kMem2Start && up < mem::kMem2End; ++i, up = ld32(up + kPaneParent))
                if (name_of(up) == "L_TreMap_00") { inCentre = true; break; }
            if (inCentre) {
                const uint64_t f = game_frame() + 1;
                std::lock_guard<std::mutex> lk(g_chart_mu);
                ChartParts& cp = g_chart_parts;
                if (base) {
                    cp.baseX = ldf32(pane + kPaneGlobal + 12), cp.baseY = ldf32(pane + kPaneGlobal + 28);
                    cp.baseScale = std::hypot(ldf32(pane + kPaneGlobal), ldf32(pane + kPaneGlobal + 16));
                    cp.baseFrame = f;
                } else if (mark) {
                    cp.markX = ldf32(pane + kPaneGlobal + 12), cp.markY = ldf32(pane + kPaneGlobal + 28);
                    cp.markAlpha = ld8(pane + 0x45), cp.markFrame = f;
                } else if (layer) {
                    cp.layerAlpha = ld8(pane + 0x45);
                } else {
                    cp.posAlpha = ld8(pane + 0x45);
                }
            }
        }
    }
#endif
    {
        // the game's HUD parts the port hides: a faded-out heart / rupee / magic display, the button cluster
        // while the touch controls show the context buttons (only TV layouts: the GamePad keeps its own)
        const int hide = plain ? 0 : mods::hud_pane_hide(pane);
        if (hide == 1) return;
        if (hide == 2) {
            uint32_t root = pane;
            for (int i = 0; i < 32 && ld32(root + kPaneParent); i++) root = ld32(root + kPaneParent);
            if (root != pane && root_on_tv(root)) return;
        }
    }
    // 60 fps (generated, framegen.h), FXAA before the HUD: the first layout on the TV picture ends its
    // scene (only while one of them is on; hud_layout.h)
    if (!ld32(pane + kPaneParent) && hud_layout::marked()) gx2::emit(gx2::OP_HUD_LAYOUT, {});
    if (original()) { plain ? f_02877100_orig(c) : button_glyphs::draw_pane(c, f_02877100_orig); return; }
    uint32_t parent = ld32(pane + kPaneParent);
#ifdef WWHD_VR
    // what the VR view does not show (vr_ui.h) is not drawn either, nor anything in it: a layout the game draws again
    // without calculating it (the telescope's overlay fading out after its view) kept its last look, shrunk in the
    // middle of the view (seen in the headset)
    if (parent) {
        uint32_t root = parent;
        for (int i = 0; i < 32 && ld32(root + kPaneParent); ++i) root = ld32(root + kPaneParent);
        vr::ui::Area area;
        std::string_view top;
        if (root_on_tv(root) && vr_pane_action(pane, root, area, top) == vr::ui::Action::Transparent) return;
    }
#endif
    if (!parent) {
        gx2::emit(gx2::OP_LAYOUT_ROOT, {pane});
    } else {
        // Preserve the existing hiding rule for anchored HUD/world markers. Menu containers
        // use per-DrawSelf clipping instead: their visible children may cross this boundary.
        uint32_t child = pane, root = parent;
        for (int i = 0; i < 16 && ld32(root + kPaneParent); i++) { child = root; root = ld32(root + kPaneParent); }
        bool world = !ld32(root + kPaneParent) &&
            (ldf32(root + kPaneTrans) != 0 || ldf32(root + kPaneTrans + 4) != 0) && has_world_anchor(root);
        if (!ld32(root + kPaneParent) && root_on_tv(root) && (world || moved_root_child(rule_of(child)))) {
            // where the game put it: the drawn position less every offset applied on the way down
            float gx = (float)ldf32(pane + kPaneGlobal + 12), gy = (float)ldf32(pane + kPaneGlobal + 28);
            for (uint32_t p = pane; p; p = ld32(p + kPaneParent)) {
                auto o = offset_of(p);
                gx -= o.first;
                gy -= o.second;
            }
            if (panes::parked_hud(gx, gy)) return;
        }
    }
    plain ? f_02877100_orig(c) : button_glyphs::draw_pane(c, f_02877100_orig);
}

// the projection matrix uploaded during `fn` is tagged: the render thread narrows it (rows x and y
// divided by kx, ky) when the target is the TV picture (gx2_core.cpp OP_SET_PROJ_REGS)
static thread_local int t_tag = 0;
static void with_tv_projection(Cpu* c, void (*fn)(Cpu*)) {
    if (aspect::original()) { fn(c); return; }
    t_tag++;
    fn(c);
    t_tag--;
}
namespace aspect {
bool tagged_projection() { return t_tag > 0; }
void layout_root_target(uint32_t root, bool tv) { set_root_tv(root, tv); }
}  // namespace aspect

// DrawInfo::LoadProjectionMtx(this): TV layouts are drawn into the wider screen undistorted
extern "C" void hook_02874038(Cpu* c) { with_tv_projection(c, f_02874038_orig); }
// nw::font text drawing (TextBox panes): content+4 -> projection matrix (multiplied with the view
// matrix at content+8 and uploaded)
extern "C" void f_028F8250_orig(Cpu* c);
extern "C" void hook_028F8250(Cpu* c) { with_tv_projection(c, f_028F8250_orig); }


// a loaded save state brings layout matrices cached under whatever aspect was active when it was
// saved: forget which roots were computed, so each recomputes its whole tree once
void aspect::ss_reset() {
    std::lock_guard<std::mutex> lk(aspect::g_root_mu);
    aspect::g_root_calc.clear();
}

// Scope clipping to DrawSelf, not the subtree: a background and menu content can be siblings
// under the same container, and tabs may have an offscreen origin but visible descendants.
static thread_local std::vector<bool> t_layoutScopes;
static thread_local std::vector<bool> t_backdropScopes;
extern "C" void site_0287714C(Cpu* c) {
    using namespace aspect;
    trace_gamepad_backdrop_pane("DrawSelf", c->r[3]);
    // Scope only this Picture DrawSelf, never its children or the containing UI.
    // (VR fork) only while the option is on (it is off by default and never on in a VR start): a display list
    // recorded while it was off has no scope, and its backdrop falls back to the edge colours
    const bool backdrop = gfx::gamepad_backdrop::enabled.load(std::memory_order_relaxed) &&
                          (gfx::gamepad_backdrop::capture_enabled() ||
                           gx2::recording_display_list()) &&
        gfx::gamepad_backdrop::is_background(name_of(c->r[3]),
            float(ldf32(c->r[3] + kPaneSize)), float(ldf32(c->r[3] + kPaneSize + 4)));
    if (backdrop || !t_backdropScopes.empty()) t_backdropScopes.push_back(backdrop);
    if (backdrop) gx2::emit(gx2::OP_GAMEPAD_BACKDROP, {1});
    // Cached prompts/dialogue can be recorded in mono and replayed after 3D is
    // enabled. Keep their 2D identity in the list, independent of the mode at
    // recording time. Immediate original-aspect mono still needs no markers.
    const bool scoped=gx2::recording_display_list()||!original()||stereo::requestedMode!=stereo::Off;
    // Remember the decision until the matching return, even if the user changes
    // modes during DrawSelf.
    if(scoped||!t_layoutScopes.empty())t_layoutScopes.push_back(scoped);
    if(!scoped)return;
    uint32_t pane = c->r[3];
    // The Pictobox and album display a captured photograph in this pane.
    // Its pixels, like the guest's saved photo, belong to one camera.
    const uint32_t photograph = name_of(pane) == "PF_Pictograph_00";
    if (original()) { gx2::emit(gx2::OP_LAYOUT_CONTENT, {0,1,photograph}); return; }
    // content unless the pane or one of its parents has a rule (it may reach past the 16:9 region)
    // or the layout is placed at an actor
    bool content = true;
    for (uint32_t p = pane; p && content; p = ld32(p + kPaneParent)) {
        if (ld32(p + kPaneParent) ? rule_of(p) != nullptr
                                  : (ldf32(p + kPaneTrans) != 0 || ldf32(p + kPaneTrans + 4) != 0) && has_world_anchor(p))
            content = false;
    }
    gx2::emit(gx2::OP_LAYOUT_CONTENT, {content ? 1u : 0u,1,photograph});
}
extern "C" void site_02877150(Cpu*) {
    if (!t_backdropScopes.empty()) {
        const bool backdrop = t_backdropScopes.back();
        t_backdropScopes.pop_back();
        if (backdrop) gx2::emit(gx2::OP_GAMEPAD_BACKDROP, {0});
    }
    if(t_layoutScopes.empty())return;
    const bool scoped=t_layoutScopes.back();t_layoutScopes.pop_back();
    if(!scoped)return;
    gx2::emit(gx2::OP_LAYOUT_CONTENT, {0,0});
}
namespace aspect {
// set and read by whichever thread executes GX2 commands (the render thread; inline without it,
// under the execution lock): a plain variable, no TLS lookup in the draw's scissor path
static bool g_content_clip = false;
void set_content_clip(bool clip) { g_content_clip = clip; }
static thread_local const bool* t_content_clip = nullptr;
void set_thread_content_clip(const bool* clip) { t_content_clip = clip; }
bool content_clip() { return t_content_clip ? *t_content_clip : g_content_clip; }
}

// HUD particles copy pane coordinates, sometimes only at screen setup. Keep the
// pane association on the host so their draw projection can follow its live anchor.
namespace {
struct ParticlePane { uint32_t pane; std::string name; float dx,dy; };
std::pair<float,float> particle_pane_offset(uint32_t pane) {
    float dx=0,dy=0;
    for(unsigned depth=0;pane && depth<32;++depth,pane=ld32(pane+aspect::kPaneParent)) {
        const auto offset=aspect::offset_of(pane);
        const uint32_t parent=ld32(pane+aspect::kPaneParent);
        if(parent) {
            dx+=float(ldf32(parent+aspect::kPaneGlobal))*offset.first+
                float(ldf32(parent+aspect::kPaneGlobal+4))*offset.second;
            dy+=float(ldf32(parent+aspect::kPaneGlobal+16))*offset.first+
                float(ldf32(parent+aspect::kPaneGlobal+20))*offset.second;
        } else { dx+=offset.first;dy+=offset.second; }
    }
    return {dx,dy};
}
// HUD particles are separate from the layout draw tree. Follow the source pane's ancestors
// explicitly so a sparkle emitted by a child inherits the counter/heart/magic fade as well.
float particle_pane_fade(uint32_t pane) {
    float alpha=1.f;
    for(unsigned depth=0;pane && depth<32;++depth,pane=ld32(pane+aspect::kPaneParent))
        alpha*=mods::hud_fade_alpha_of(pane);
    return alpha;
}
bool particle_pane_follows_aspect(uint32_t pane) {
    for(unsigned depth=0;pane && depth<32;++depth,pane=ld32(pane+aspect::kPaneParent)) {
        if(!ld32(pane+aspect::kPaneParent)) {
            return (ldf32(pane+aspect::kPaneTrans)!=0 || ldf32(pane+aspect::kPaneTrans+4)!=0) &&
                aspect::has_world_anchor(pane);
        }
        const auto* rule=aspect::rule_of(pane);
        if(rule && (rule->rule==aspect::panes::Rule::Hud || rule->rule==aspect::panes::Rule::Anchored ||
                    rule->rule==aspect::panes::Rule::Slide || rule->rule==aspect::panes::Rule::Projected))return true;
    }
    return false;
}
std::mutex particle_mu;
constexpr size_t kMaxParticlePanes=16384;
std::unordered_map<uint64_t, ParticlePane> particle_panes;
struct ParticleBinding { uint64_t position; ParticlePane source; };
std::unordered_map<uint32_t,ParticleBinding> particle_bindings;
uint64_t particle_key(float x, float y) {
    if(x==0)x=0; if(y==0)y=0; // canonicalise signed zero
    uint32_t xb, yb;
    std::memcpy(&xb,&x,4); std::memcpy(&yb,&y,4);
    return (uint64_t(xb)<<32)|yb;
}
}
extern "C" void f_02704D2C_orig(Cpu*);
extern "C" void hook_02704D2C(Cpu* c) {
    const uint32_t out=c->r[3], pane=c->r[4];
    f_02704D2C_orig(c);
    if (!pane || !particle_pane_follows_aspect(pane)) return;
    const float x=ldf32(out), y=ldf32(out+4);
    if(!std::isfinite(x)||!std::isfinite(y))return;
    std::lock_guard<std::mutex> lock(particle_mu);
    if(particle_panes.size()>=kMaxParticlePanes && !particle_panes.count(particle_key(x,-y)))return;
    const auto offset=particle_pane_offset(pane);
    particle_panes[particle_key(x,-y)]={pane,std::string(aspect::name_of(pane)),offset.first,offset.second};
    if (getenv("WWHD_EFFECT_ASPECT_TRACE")) {
        static std::unordered_map<uint32_t,uint64_t> seen;
        auto& frame=seen[pane];
        if (!frame || aspect::game_frame()-frame>=120) {
            frame=aspect::game_frame();
            LOG("[effect-pane] frame=%llu aspect=%.6f pane=%08X name=%s position=%.3f/%.3f",(unsigned long long)frame,aspect::game(),pane,particle_panes[particle_key(x,-y)].name.c_str(),x,y);
        }
    }
}
// The shared 2D/3D particle factory returns pooled emitters. Bind at creation,
// before later UI queries can reuse the same coordinate for another pane.
extern "C" void f_025A847C_orig(Cpu*);
extern "C" void hook_025A847C(Cpu* c) {
    const uint32_t group=c->r[4],position=c->r[6];
    ParticlePane source{};bool found=false;
    if(group>=7 && group<=10 && position) {
        const auto key=particle_key(ldf32(position),-float(ldf32(position+4)));
        std::lock_guard<std::mutex> lock(particle_mu);
        const auto it=particle_panes.find(key);
        if(it!=particle_panes.end()) { source=it->second;found=true; }
    }
    f_025A847C_orig(c);
    const uint32_t emitter=c->r[3];
    if(!emitter)return;
    std::lock_guard<std::mutex> lock(particle_mu);
    particle_bindings.erase(emitter);
    if(found && particle_bindings.size()<kMaxParticlePanes) {
        const auto key=particle_key(ldf32(emitter+0x22c),ldf32(emitter+0x230));
        particle_bindings.emplace(emitter,ParticleBinding{key,source});
        if(getenv("WWHD_EFFECT_ASPECT_TRACE"))
            LOG("[effect-create] frame=%llu aspect=%.6f emitter=%08X group=%u pane=%08X anchor=%.3f/%.3f",(unsigned long long)aspect::game_frame(),aspect::game(),emitter,group,source.pane,source.dx,source.dy);
    }
}
extern "C" void f_0282D9C0_orig(Cpu*);
extern "C" void hook_0282D9C0(Cpu* c) {
    const uint32_t emitter=c->r[3]-0x9c, projection=c->r[5];
    const uint32_t group=ld8(emitter+0x262);
    if (group<7 || group>10) { f_0282D9C0_orig(c); return; }
    const float x=ldf32(emitter+0x22c), y=ldf32(emitter+0x230);
    float dx=0,dy=0,fade=1.f;
    {
        std::lock_guard<std::mutex> lock(particle_mu);
        const auto key=particle_key(x,y);
        auto bound=particle_bindings.find(emitter);
        if(bound==particle_bindings.end() || bound->second.position!=key) {
            const auto source=particle_panes.find(key);
            if(source!=particle_panes.end() && particle_bindings.size()<kMaxParticlePanes)
                bound=particle_bindings.insert_or_assign(emitter,ParticleBinding{key,source->second}).first;
            else { particle_bindings.erase(emitter);bound=particle_bindings.end(); }
        }
        if(bound!=particle_bindings.end()) {
            const auto& source=bound->second.source;
            if(aspect::name_of(source.pane)==source.name) {
                fade=particle_pane_fade(source.pane);
                const auto offset=particle_pane_offset(source.pane);
                dx=offset.first-source.dx;
                dy=source.dy-offset.second;
            }
        }
    }
    // dPa::set (025A854C) writes the emitter's global primary alpha at +0x247.
    // Scale only for this draw: do not alter animation, particle simulation or the authored alpha.
    if(fade<=0.f)return;
    const auto draw=[&] {
        const uint8_t alpha=ld8(emitter+0x247);
        if(fade<1.f)st8(emitter+0x247,uint8_t(std::lround(float(alpha)*fade)));
        f_0282D9C0_orig(c);
        if(fade<1.f)st8(emitter+0x247,alpha);
    };
    float kx,ky; aspect::factors(aspect::game(),kx,ky);
    if (kx==1 && ky==1 && dx==0 && dy==0) { draw(); return; }
    uint32_t saved[8];
    for (unsigned i=0;i<8;++i) saved[i]=ld32(projection+4*i);
    stf32(projection+12,float(ldf32(projection+12))+float(ldf32(projection))*dx);
    stf32(projection+28,float(ldf32(projection+28))+float(ldf32(projection+20))*dy);
    for (unsigned i=0;i<4;++i) {
        stf32(projection+4*i,float(ldf32(projection+4*i))/kx);
        stf32(projection+16+4*i,float(ldf32(projection+16+4*i))/ky);
    }
    if (getenv("WWHD_EFFECT_ASPECT_TRACE")) {
        static std::unordered_map<uint32_t,uint64_t> seen;
        auto& frame=seen[emitter];
        if (!frame || aspect::game_frame()-frame>=120) {
            frame=aspect::game_frame();
            LOG("[effect-draw] frame=%llu aspect=%.6f emitter=%08X group=%u position=%.3f/%.3f shift=%.3f/%.3f scale=%.6f/%.6f",(unsigned long long)frame,aspect::game(),emitter,group,x,y,dx,dy,kx,ky);
        }
    }
    draw();
    for (unsigned i=0;i<8;++i) st32(projection+4*i,saved[i]);
}

// Exact full states can be opened in another process. Preserve both cached
// coordinates and live emitter bindings, independent of the new host's UI history.
namespace {
void write_particle_source(ss::Writer& w,const ParticlePane& source) {
    w.u32(source.pane);w.str(source.name);w.pod(source.dx);w.pod(source.dy);
}
ParticlePane read_particle_source(ss::Reader& r) {
    ParticlePane source;
    source.pane=r.u32();source.name=r.str();source.dx=r.pod<float>();source.dy=r.pod<float>();
    return source;
}
bool valid_particle_source(const ParticlePane& source) {
    return source.pane>=mem::kMem2Start && source.pane<=mem::kMem2End-0xa0 && !(source.pane&3) &&
        source.name.size()<=24 && std::isfinite(source.dx) && std::isfinite(source.dy);
}
}
void aspect::ss_save_particles(ss::Writer& w) {
    std::lock_guard<std::mutex> lock(particle_mu);
    w.u32(1);w.u32(uint32_t(particle_panes.size()));
    for(const auto& entry:particle_panes) { w.u64(entry.first);write_particle_source(w,entry.second); }
    w.u32(uint32_t(particle_bindings.size()));
    for(const auto& entry:particle_bindings) {
        w.u32(entry.first);w.u64(entry.second.position);write_particle_source(w,entry.second.source);
    }
}
bool aspect::ss_validate_particles(ss::Reader r) {
    if(r.at_end())return true; // older states have no optional presentation metadata
    if(r.u32()!=1)return false;
    const auto count=r.u32();if(count>kMaxParticlePanes)return false;
    for(uint32_t i=0;i<count;++i) {
        r.u64();const auto source=read_particle_source(r);
        if(!r.ok || !valid_particle_source(source))return false;
    }
    const auto bindings=r.u32();if(bindings>kMaxParticlePanes)return false;
    for(uint32_t i=0;i<bindings;++i) {
        const auto emitter=r.u32();r.u64();const auto source=read_particle_source(r);
        if(!r.ok || !valid_particle_source(source) || emitter<mem::kMem2Start ||
           emitter>mem::kMem2End-0x3fc || (emitter&3))return false;
    }
    return r.ok && r.at_end();
}
void aspect::ss_load_particles(ss::Reader r) {
    if(!ss_validate_particles(r))return;
    std::lock_guard<std::mutex> lock(particle_mu);
    particle_panes.clear();particle_bindings.clear();
    if(r.at_end())return;
    r.u32();const auto count=r.u32();
    for(uint32_t i=0;i<count;++i) {
        const auto key=r.u64();particle_panes.emplace(key,read_particle_source(r));
    }
    const auto bindings=r.u32();
    for(uint32_t i=0;i<bindings;++i) {
        const auto emitter=r.u32();const auto key=r.u64();
        particle_bindings.emplace(emitter,ParticleBinding{key,read_particle_source(r)});
    }
}

namespace aspect {
// (aspect.h) the game's UI scene changed: the layouts drawn in the next 120 game frames are logged (set_root_tv)
void note_ui_scene_change(uint32_t descriptor) {
    g_uiSceneDescriptor.store(descriptor, std::memory_order_relaxed);
    g_uiSceneFrame.store(game_frame(), std::memory_order_relaxed);
    g_uiSceneSeq.fetch_add(1, std::memory_order_release);
}
}  // namespace aspect

// (2026-12-09) the chart panel and the selected chart for VR's handheld GamePad (aspect.h; recorded in hook_02877100)
namespace aspect {
bool sea_chart_panel(ChartPanel& out, const char** why) {
    char stage[8];
    read_stage(stage);
    std::lock_guard<std::mutex> lk(g_chart_mu);
    out = g_chart_panel;
    out.arrows = g_chart_arrowL_drawn && g_chart_arrowR_drawn;
    const char* no = !g_chart_icon_drawn ? "the chart icon not drawn yet" : !g_chart_pic_drawn ? "the chart picture not drawn yet"
                     : std::memcmp(stage, g_chart_stage, 8) != 0 ? "the stage changed since the panel was drawn" : nullptr;
    if (why) *why = no;
    return !no;
}
bool chart_live(ChartLive& out) {
    std::lock_guard<std::mutex> lk(g_chart_mu);
    const ChartParts& p = g_chart_parts;
    if (!p.baseFrame || !(p.baseScale > 0)) return false;
    out.markX = (p.markX - p.baseX) / p.baseScale;
    out.markY = (p.markY - p.baseY) / p.baseScale;
    out.mark = p.markFrame == p.baseFrame && p.markAlpha > 0 && p.posAlpha > 0;
    out.layers = float(p.layerAlpha) / 160.0f * float(p.posAlpha) / 255.0f;  // (160: the layers' alpha in TreMap_00.bflyt)
    return true;
}
}  // namespace aspect
