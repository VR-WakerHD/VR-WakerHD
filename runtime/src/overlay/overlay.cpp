#include "render_objects.h"
#include "tooltip.h"
#include "controls_options.h"
#include "gfx/display_modes.h"
#include "gfx/gamepad_backdrop_options.h"
#include "gfx/auto_pip_options.h"
#include "platform/touch_options.h"
#include <mutex>
// In-game settings overlay: the Dear ImGui user interface (see overlay.h). The renderers draw the
// resulting ImDrawData (gfx/overlay_metal.mm, gfx/vulkan/overlay.cpp); the hosts feed input and apply
// changes on their main thread (hostui.h).
#include "overlay.h"
#include "imgui_internal.h"
#include "pointer.h"
#ifdef WWHD_SDL_HOST
#include "window_target.h"
#endif
#include "gfx/shader_prebuild.h"
#include "gfx/shader_prepare.h"
#include "gfx/post_color.h"
#include "../audio_out.h"
#include "guest_hud.h"
#include "setup_test.h"
#include "setup_flow.h"
#include "mods_tab.h"
#include "editor_panel.h"
#include "graphics_switch.h"
#include "restart_dialog.h"
#include "quit_dialog.h"
#include "../file_select_quit.h"
#include "gyro_popup.h"
#include "controller_setup.h"
#include "touch_question.h"
#include "controller_details.h"
#include "popup.h"
#ifdef WWHD_VR
#include "vr/vr.h"
#include "vr/vr_game.h"
#include "vr/vr_test_env.h"
#endif
#include "widgets.h"
#include "gamepad_nav.h"
#include "perf_average.h"
#include "../framegen.h"
#ifdef __ANDROID__
#include "android_telemetry.h"
#include <SDL3/SDL_system.h>
#include <jni.h>
#endif

#include <algorithm>
#include <cstdarg>
#include <functional>
#include <atomic>
#include <chrono>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <set>
#include <thread>
#include <vector>

#include "imgui.h"
#include "trace.h"
#include "hostui.h"
#include "../mods/game_progress_host.h"
#include "../mods/achievements_host.h"
#include "../mods/menu_sounds_port.h"
#include "../mods/link_poses.h"
#include "../mods/code_mods.h"
#include "../dll_loader.h"
#include "../mods/save_folder.h"
#include "controls_view.h"
#include "binding_widget.h"
#include "extensions.h"
#include "release_gate.h"
#include "text_entry.h"
#include "../aspect.h"
#include "gfx/stereo.h"
#include "gfx/hdr.h"
#include "../crashrec.h"
#include "../game_languages.h"
#include "../gfx/renderer.h"
#ifdef __ANDROID__
#include "../gfx/vulkan/android_driver.h"
#endif
#ifdef WWHD_HAS_VULKAN
#include "../gfx/vulkan/settings.h"
namespace gfxvk { bool buffer_cache_enabled(); unsigned submission_pool_slots(); }  // buffer_cache.h, submission_pool.h
namespace gfxvk::ngx_vk { std::string status(); }  // gfx/vulkan/ngx_vk.h
namespace gfxvk { std::string texture_pack_status(); }  // gfx/vulkan/texture_pack_vk.h (empty with no pack loaded)
#if !defined(__ANDROID__)
#include "../gfx/vulkan/ngx_core.h"
namespace gfxvk::ngx_vk {  // gfx/vulkan/ngx_vk.h: DLSS 5 while playing
struct NrLive {
    bool available = false, runs = false, on = false, failed = false;
    ngx::NrSettings settings;
};
NrLive nr_live();
void set_nr_live(bool on, const ngx::NrSettings& settings);
}  // namespace gfxvk::ngx_vk
#endif
#endif
#include "../input.h"
#include "../input_map.h"
#include "../mods/climb.h"
#include "../editor/editor_game.h"
#include "../mods/mods.h"
#include "../mods/camera_mouse.h"
#include "../mods/player_name.h"
#include "../mods/manager.h"
#include "../mods/game_settings.h"
#include "../mods/packages.h"
#include "../mods/catalogue_client.h"
#include "../platform/https.h"
#include "guest_addr.h"
#include "../motion/motion.h"
#include "../platform/keycodes.h"
#include "../rumble.h"
#include "../remote_pad/remote_pad.h"
#ifdef __ANDROID__
#include "../platform/phone_rumble.h"
#include "../platform/heat_guard.h"
#include "../platform/core_choice.h"
#include "../platform/android_documents.h"
#include "../mods/mod_archive.h"
#endif
#include "../interp.h"
#if WWHD_DECOMP
#include "../t60/t60.h"  // (Frame rate: true logic)
#endif
#include "../interp_pacing.h"
#include "../runtime.h"
#include "../savestate.h"
#include "../save_convenience.h"
#include "../screenshot.h"
#ifndef __ANDROID__
#include "template_export.h"
#endif
#include "../render_prof.h"
#include "../background_shaders.h"
#include <cctype>
#include "../perf_metrics.h"
#include "../build_info.h"
#include "settings_shortcut.h"
#include "layer_escape.h"
#include "toggle_guard.h"
#include "open_reason.h"
#include "host_focus.h"
#include "binding_capture.h"
#include "mobile_ui.h"
#include "../report_header.h"
#include "../dynres.h"
#ifdef WWHD_DECOMP_FAST
#include "../cheapib/render_replay.h"  // Frame rate: "Faster rendering" (decomp build, fast mode)
#endif
#ifdef WWHD_VK_SMOOTH
#include "gfx/vulkan/smooth_defaults.h"
#endif

namespace gx2 { uint64_t flips_presented(); bool uncapped(); void set_uncapped(bool on); }

namespace overlay {
namespace {

using clock = std::chrono::steady_clock;
double now_s() { return std::chrono::duration<double>(clock::now().time_since_epoch()).count(); }

std::atomic<bool> g_open{false};
std::atomic<int> g_perf{int(PerfOverlay::Off)};  // PerfOverlay
std::atomic<bool> g_stereo_pointer_visible{false};
PerfAverage g_average;
#if WWHD_DECOMP
// the decomp build's true logic: logic steps a second with every true-60 step counted (t60::steps_run; the logic
// steps/s of g_average count 30 Hz frames: 30 while true 60 runs), over 2-second windows (sampled with g_average)
struct T60Rate {
    double t0 = 0, rate = 0;
    uint64_t s0 = 0;
    void sample(double t) {
        const uint64_t s = t60::steps_run();
        if (t0 == 0 || t < t0) t0 = t, s0 = s;
        else if (t - t0 >= 2.0) rate = double(s - s0) / (t - t0), t0 = t, s0 = s;
    }
    // "True logic: N 2 chosen, 59.9 steps/s" (empty while N 1 is chosen and no true-60 step ran)
    std::string line() const {
        const int n = t60::requested_n();
        if (n <= 1 && rate < 31) return {};
        char b[96];
        snprintf(b, sizeof b, "True logic: %d steps per frame chosen, %.1f logic steps/s", n, rate);
        return b;
    }
};
T60Rate g_t60_rate;
#endif
std::atomic<float> g_density{1.0f};
std::atomic<float> g_android_dpi{160.0f};
std::atomic<int> g_ui_size{0};
std::atomic<double> g_last_frame{0};      // frame() ran (alive(): the game's text prompt can show)
const bool g_no_host = getenv("WWHD_NO_HOST_INPUT") != nullptr;  // test runs ignore the user's input
// ... except keys a test posts itself (WWHD_TEST_POST_KEYS, gfx/input.mm; the hidden test window never
// has the user's keyboard)
const bool g_no_host_keys = g_no_host && !getenv("WWHD_TEST_POST_KEYS");
// ... and the mouse events a test posts (WWHD_TEST_POST_MOUSE, gfx/overlay_appkit.mm: only those reach here then)
const bool g_no_host_mouse = g_no_host && !getenv("WWHD_TEST_POST_MOUSE");
bool g_pad_b_used = false;  // B answered a dialog this frame: it does not also close the menu
// a dialog (or a list) is open in Settings: Esc and Android's Back close it, not the menu (popup.h)
std::atomic<bool> g_dialog_open{false};
// A host shortcut requests the render thread's existing confirmation. Keep the source until it is
// answered: cancelling a shortcut used in play returns to play; Settings > Quit stays in Settings.
enum class QuitShortcut { None, PendingGame, PendingSettings, Game, Settings };
std::atomic<QuitShortcut> g_quit_shortcut{QuitShortcut::None};

// input events from the host's main thread, replayed into ImGui on the render thread
struct Event {
    enum Kind { Key, MousePos, MouseButton, Wheel, Focus, Text } kind;
    int code = 0;
    bool down = false;
    float x = 0, y = 0;
    int mods = 0;
    bool touch = false;
    std::string text = {};  // Text: typed characters (UTF-8)
};
std::mutex g_mu;
std::vector<Event> g_events;
// the system clipboard as the host last read it (main thread, before it passes the paste shortcut on);
// Dear ImGui reads it on the render thread when Ctrl/Cmd+V reaches a text field
std::string g_clipboard;
std::atomic<bool> g_wants_text{false};  // a text field of the overlay has the keyboard
std::atomic<bool> g_shortcut_capture{false};
std::atomic<int> g_capture_mods{0};
std::atomic<int> g_capture_key{-2};  // remap: key pressed while capturing (-2 means none)
std::atomic<bool> g_capturing_keys{false};
std::atomic<bool> g_external_capture{false}, g_external_capture_finished{false};
// keys held while the overlay is open (the Controls tab lights them; the game never sees them)
std::atomic<bool> g_held_keys[256];

void push(const Event& e) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_events.size() < 4096) g_events.push_back(e);
}

ImGuiKey imgui_key(int code) {
    switch (code) {
    case kVK_ANSI_A: return ImGuiKey_A; case kVK_ANSI_B: return ImGuiKey_B; case kVK_ANSI_C: return ImGuiKey_C;
    case kVK_ANSI_D: return ImGuiKey_D; case kVK_ANSI_E: return ImGuiKey_E; case kVK_ANSI_F: return ImGuiKey_F;
    case kVK_ANSI_G: return ImGuiKey_G; case kVK_ANSI_H: return ImGuiKey_H; case kVK_ANSI_I: return ImGuiKey_I;
    case kVK_ANSI_J: return ImGuiKey_J; case kVK_ANSI_K: return ImGuiKey_K; case kVK_ANSI_L: return ImGuiKey_L;
    case kVK_ANSI_M: return ImGuiKey_M; case kVK_ANSI_N: return ImGuiKey_N; case kVK_ANSI_O: return ImGuiKey_O;
    case kVK_ANSI_P: return ImGuiKey_P; case kVK_ANSI_Q: return ImGuiKey_Q; case kVK_ANSI_R: return ImGuiKey_R;
    case kVK_ANSI_S: return ImGuiKey_S; case kVK_ANSI_T: return ImGuiKey_T; case kVK_ANSI_U: return ImGuiKey_U;
    case kVK_ANSI_V: return ImGuiKey_V; case kVK_ANSI_W: return ImGuiKey_W; case kVK_ANSI_X: return ImGuiKey_X;
    case kVK_ANSI_Y: return ImGuiKey_Y; case kVK_ANSI_Z: return ImGuiKey_Z;
    case kVK_ANSI_0: return ImGuiKey_0; case kVK_ANSI_1: return ImGuiKey_1; case kVK_ANSI_2: return ImGuiKey_2;
    case kVK_ANSI_3: return ImGuiKey_3; case kVK_ANSI_4: return ImGuiKey_4; case kVK_ANSI_5: return ImGuiKey_5;
    case kVK_ANSI_6: return ImGuiKey_6; case kVK_ANSI_7: return ImGuiKey_7; case kVK_ANSI_8: return ImGuiKey_8;
    case kVK_ANSI_9: return ImGuiKey_9;
    case kVK_Return: case kVK_ANSI_KeypadEnter: return ImGuiKey_Enter;
    case kVK_Tab: return ImGuiKey_Tab;
    case kVK_Space: return ImGuiKey_Space;
    case kVK_Delete: return ImGuiKey_Backspace;
    case kVK_ForwardDelete: return ImGuiKey_Delete;
    case kVK_Escape: return ImGuiKey_Escape;
    case kVK_LeftArrow: return ImGuiKey_LeftArrow; case kVK_RightArrow: return ImGuiKey_RightArrow;
    case kVK_UpArrow: return ImGuiKey_UpArrow; case kVK_DownArrow: return ImGuiKey_DownArrow;
    case kVK_Home: return ImGuiKey_Home; case kVK_End: return ImGuiKey_End;
    case kVK_PageUp: return ImGuiKey_PageUp; case kVK_PageDown: return ImGuiKey_PageDown;
    case kVK_Shift: return ImGuiKey_LeftShift; case kVK_RightShift: return ImGuiKey_RightShift;
    case kVK_Control: return ImGuiKey_LeftCtrl; case kVK_RightControl: return ImGuiKey_RightCtrl;
    case kVK_Option: return ImGuiKey_LeftAlt; case kVK_RightOption: return ImGuiKey_RightAlt;
    case kVK_Command: return ImGuiKey_LeftSuper; case kVK_RightCommand: return ImGuiKey_RightSuper;
    default: return ImGuiKey_None;
    }
}

// ---------------------------------------------------------------- UI state (render thread)
// the built-in tabs (extensions.h kBuiltinTabs: ids and names); the tab bar is ext::tabs(), which a
// platform may extend (added tabs, hidden ones)
enum Tab { kSaves, kGraphics, kVr, kDisplay, kAudio, kMods, kControls, kShortcuts, kAbout, kTabs };
static_assert(kTabs == ext::kBuiltinCount, "a built-in tab per kBuiltinTabs entry");
// the VR tab: with VR built in and the Vulkan renderer (the headset's images are Vulkan's)
static bool vr_tab_shown() {
#ifdef WWHD_VR
    return render::g_backend && render::g_backend->api == render::Api::Vulkan;
#else
    return false;
#endif
}
static const bool g_vr_tab_hook = (ext::builtin_vr_shown = vr_tab_shown, true);
#ifdef WWHD_VR
// the VR tab edits each held item's offset as three floats in a row (SliderFloat3)
#define WWHD_VR_XYZ(f) static_assert(offsetof(vr::Config, f##Y) == offsetof(vr::Config, f##X) + sizeof(float) && \
                                     offsetof(vr::Config, f##Z) == offsetof(vr::Config, f##X) + 2 * sizeof(float), #f)
WWHD_VR_XYZ(gripOffset);
WWHD_VR_XYZ(stickOffset);
WWHD_VR_XYZ(shieldOffset);
WWHD_VR_XYZ(swordOffset);
#undef WWHD_VR_XYZ
#endif

struct Ui {
    bool init = false;
    // tab: the open tab, an index in ext::tabs() (remembered while the game runs); select_tab: switch to
    // this one next frame (shoulder buttons, tests)
    int tab = 0, select_tab = -1;
    double last_time = 0;
    // controller
    float values[input_map::kPadCount] = {};
    float prev[input_map::kPadCount] = {};
    PadValues nav_values{}, nav_prev{};
    ReleaseGate capture_navigation_gate;
    bool capture_completed = false;
    GamepadNavigation gamepad_navigation;
    ImVec2 mouse_position = {-FLT_MAX, -FLT_MAX};
    // remap capture: action, column (0, 1 keys; 2 controller)
    int cap_action = -1, cap_col = 0;
    BindingCapture binding_capture;
    double cap_started = 0;
    std::string cap_note;
    // save state slots, refreshed twice a second while the Saves tab is shown
    ss::SlotInfo slots[ss::kSlots + 1];
    crashrec::AutoInfo autos[crashrec::kAutoSlots + 1];
    ss::SlotInfo last_session, auto_saves[ss::convenience::kAutoSaves + 1];
    double slots_time = -1;
    // performance
    double fps_t0 = 0, fps = 0;
    uint64_t fps_n0 = 0;
    float frame_ms[120] = {};
    int frame_i = 0;
    double last_present = 0;
    // language (applies on the next start)
    int language = -1;
    int language_at_start = -1;  // the language this start runs with (game_lang: the one on the disc)
    int language_region = 0;     // game_lang region of a language source (0: the installed game)
    int language_region_at_start = 0;
    bool linearized = false;
    bool just_opened = false;
    int controls_page = 0, select_controls_page = -1;
#ifdef __ANDROID__
    bool list_view = true;
#else
    bool list_view = false;
#endif  // Controls: the table instead of the drawing
    int hover_action = -1;   // Controls: input under the cursor (status line)
};
Ui U;

bool navigation_pressed(int p) { return U.cap_action < 0 && !U.capture_completed && U.gamepad_navigation.pressed(U.nav_values.data(), U.nav_prev.data(), p); }
int shown_builtin() { return ext::builtin_tab(U.tab); }  // the open tab's Tab, -1 for an added one

void post_changed(std::function<void()> fn) {
    hostui::post([fn] {
        fn();
        hostui::graphics_changed();
    });
}

// ---------------------------------------------------------------- style
void setup_style() {
    ImGuiStyle& s = ImGui::GetStyle();
    ImGui::StyleColorsDark(&s);
    s.WindowRounding = 10;
    s.ChildRounding = 6;
    s.FrameRounding = 5;
    s.PopupRounding = 6;
    s.GrabRounding = 5;
    s.TabRounding = 6;
    s.WindowPadding = ImVec2(16, 14);
    s.FramePadding = ImVec2(9, 5);
#ifdef __ANDROID__
    mobile_ui::apply_touch_style(s, mobile_ui::Layout{});  // touch-sized controls; each frame sizes them for the screen
#endif
    s.ItemSpacing = ImVec2(10, 7);
    s.WindowBorderSize = 1;
    s.FrameBorderSize = 1;  // unchecked boxes and radio buttons stay visible on the dark background
    // Locked controls must look locked (issue #593): ImGui's 0.6 barely dims them, the more so as
    // sRGB targets blend in linear light.
    s.DisabledAlpha = 0.35f;
    s.WindowTitleAlign = ImVec2(0.5f, 0.5f);
    ImVec4* c = s.Colors;
    // deep sea blue with a teal accent
    c[ImGuiCol_WindowBg] = ImVec4(0.03f, 0.07f, 0.12f, 0.975f);  // sRGB targets blend in linear light: keep it dense
    c[ImGuiCol_ChildBg] = ImVec4(0.06f, 0.13f, 0.20f, 0.35f);
    c[ImGuiCol_PopupBg] = ImVec4(0.05f, 0.11f, 0.18f, 0.98f);
    c[ImGuiCol_Border] = ImVec4(0.30f, 0.62f, 0.70f, 0.45f);
    c[ImGuiCol_TitleBg] = ImVec4(0.05f, 0.20f, 0.30f, 1.0f);
    c[ImGuiCol_TitleBgActive] = ImVec4(0.06f, 0.27f, 0.38f, 1.0f);
    c[ImGuiCol_FrameBg] = ImVec4(0.10f, 0.22f, 0.32f, 0.85f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.14f, 0.34f, 0.46f, 0.90f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.17f, 0.42f, 0.54f, 1.0f);
    c[ImGuiCol_Button] = ImVec4(0.12f, 0.36f, 0.48f, 0.90f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.18f, 0.50f, 0.62f, 1.0f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.22f, 0.60f, 0.70f, 1.0f);
    c[ImGuiCol_Header] = ImVec4(0.12f, 0.36f, 0.48f, 0.70f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.18f, 0.50f, 0.62f, 0.85f);
    c[ImGuiCol_HeaderActive] = ImVec4(0.22f, 0.60f, 0.70f, 1.0f);
    c[ImGuiCol_Tab] = ImVec4(0.08f, 0.24f, 0.34f, 0.90f);
    c[ImGuiCol_TabHovered] = ImVec4(0.20f, 0.52f, 0.64f, 1.0f);
    c[ImGuiCol_TabSelected] = ImVec4(0.16f, 0.44f, 0.56f, 1.0f);
    c[ImGuiCol_CheckMark] = ImVec4(0.55f, 0.95f, 0.85f, 1.0f);
    c[ImGuiCol_SliderGrab] = ImVec4(0.40f, 0.80f, 0.80f, 1.0f);
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.55f, 0.95f, 0.90f, 1.0f);
    c[ImGuiCol_Separator] = ImVec4(0.30f, 0.62f, 0.70f, 0.35f);
    c[ImGuiCol_NavCursor] = ImVec4(1.0f, 0.85f, 0.35f, 1.0f);  // controller cursor: gold, easy to follow
    c[ImGuiCol_TableHeaderBg] = ImVec4(0.08f, 0.24f, 0.34f, 1.0f);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
}

// a font with arrows and accents if the system has one; Dear ImGui's own scalable font otherwise
void setup_fonts() {
    ImGuiIO& io = ImGui::GetIO();
    if (const ext::FontLoader& load = ext::font_loader(); load && load(io)) return;  // the platform's (extensions.h)
    static const char* const candidates[] = {
#if defined(__APPLE__)
        "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
#elif defined(_WIN32)
        "C:/Windows/Fonts/segoeui.ttf",
        "C:/Windows/Fonts/arial.ttf",
#else
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
#endif
    };
    for (const char* path : candidates) {
        if (FILE* f = fopen(path, "rb")) {
            fclose(f);
            if (io.Fonts->AddFontFromFileTTF(path, 17.0f)) {
                LOG("[overlay] font %s", path);
                return;
            }
        }
    }
    ImFontConfig cfg;
    cfg.SizePixels = 17.0f;
    io.Fonts->AddFontDefaultVector(&cfg);
}

// Kana and kanji for Japanese games only (the Japanese build, a Japanese start through a language source, or
// the game's text prompt in Japanese): a system font merged into the overlay's font as a fallback, so a run
// without Japanese text never reads it (these fonts are 9-14 MB). Dear ImGui bakes glyphs on demand, so the
// merge can come after the first frames (the game reads its language after the overlay starts); called
// before NewFrame, while the atlas is not locked. Tried once.
bool japanese_text_wanted() {
    return strcmp(g_guest_build_name, "JP") == 0 || game_lang::started() == 0 || text_entry::japanese_requested();
}
void merge_japanese_font() {
    static bool tried = false;
    if (tried || !japanese_text_wanted()) return;
    tried = true;
    static const char* const candidates[] = {
#if defined(__APPLE__)
        "/System/Library/Fonts/\xE3\x83\x92\xE3\x83\xA9\xE3\x82\xAE\xE3\x83\x8E\xE8\xA7\x92\xE3\x82\xB4\xE3\x82\xB7\xE3\x83\x83\xE3\x82\xAF W3.ttc",  // Hiragino Kaku Gothic W3 (UTF-8)
        "/System/Library/Fonts/Hiragino Sans GB.ttc",
        "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
#elif defined(_WIN32)
        "C:/Windows/Fonts/YuGothM.ttc",
        "C:/Windows/Fonts/meiryo.ttc",
        "C:/Windows/Fonts/msgothic.ttc",
#elif defined(__ANDROID__)
        "/system/fonts/NotoSansCJK-Regular.ttc",
#else
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/opentype/noto/NotoSansCJKjp-Regular.otf",
        "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf",
#endif
    };
    ImGuiIO& io = ImGui::GetIO();
    if (io.Fonts->Fonts.empty()) return;
    for (const char* path : candidates) {
        if (FILE* f = fopen(path, "rb")) {
            fclose(f);
            ImFontConfig cfg;
            cfg.MergeMode = true;           // a fallback: the main font's own glyphs come first
            cfg.DstFont = io.Fonts->Fonts[0];
            cfg.SizePixels = 0.0f;          // the main font's scale (it may have an implicit size: the platform's)
            if (io.Fonts->AddFontFromFileTTF(path, 0.0f, &cfg)) {
                LOG("[overlay] Japanese font %s", path);
                return;
            }
        }
    }
    LOG("[overlay] no Japanese font found: kana and kanji show as boxes");
}

void init_context() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // nothing written next to the game
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.BackendPlatformName = "wwhd";
    io.ConfigNavCaptureKeyboard = true;
#ifdef NDEBUG
    // Dear ImGui's red "conflicting ID" box is for developers: release builds never show it to players (debug
    // builds and the offscreen tests keep it, and mods_tab_ids checks the Mods tab for conflicts)
    io.ConfigDebugHighlightIdConflicts = false;
#endif
    ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
    pio.Platform_GetClipboardTextFn = [](ImGuiContext*) -> const char* {
        static std::string copy;
        std::lock_guard<std::mutex> lk(g_mu);
        copy = g_clipboard;
        return copy.c_str();
    };
    pio.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
        std::string copy = text ? text : "";
        { std::lock_guard<std::mutex> lk(g_mu); g_clipboard = copy; }
        hostui::post([copy] { hostui::set_clipboard(copy); });
    };
    setup_style();
    setup_fonts();
    ImGui::GetStyle().FontSizeBase = 17.0f;
    U.init = true;
}

// ---------------------------------------------------------------- test switch
struct TestSwitch {
    bool open = false, perf = false, perf_minimal = false, quit = false;
    int tab = -1;
    uint64_t at = 1;
    bool done = false;
};
TestSwitch parse_test() {
    TestSwitch t;
    const char* e = getenv("WWHD_TEST_OVERLAY");
    if (!e || !*e) { t.done = true; return t; }
    std::string s = e;
    if (size_t at = s.find('@'); at != std::string::npos) {
        t.at = strtoull(s.c_str() + at + 1, nullptr, 10);
        s.resize(at);
    }
    std::string what = s, tab;
    if (size_t c = s.find(':'); c != std::string::npos) { what = s.substr(0, c); tab = s.substr(c + 1); }
    // quit: open the menu and choose Quit Game (its confirmation stays up unless WWHD_TEST_QUIT_ANSWER answers)
    t.quit = what == "quit";
    t.open = what == "open" || t.quit;
    t.perf = what == "perf";
    t.perf_minimal = what == "perf-minimal";
    if (!tab.empty()) t.tab = ext::tab_index(tab);  // built-in or added (extensions.h)
    return t;
}

// ---------------------------------------------------------------- controller
// debug: WWHD_TEST_PAD=320-400:B+LeftStickRight:0.8+LeftStickUp:0.4 holds host controller inputs
// (controls.json names, value 1 unless given) during TV frames 320..400. They reach only the
// Controls tab's live display and the game's text prompt (not the menu navigation, capture or the game).
void test_pad(float* v) {
    struct Hold { uint64_t from, to; int pad; float value; };
    static const std::vector<Hold> holds = [] {
        std::vector<Hold> out;
        const char* e = getenv("WWHD_TEST_PAD");
        while (e && *e) {
            unsigned long long a, b;
            int n;
            if (sscanf(e, "%llu-%llu:%n", &a, &b, &n) != 2) break;
            e += n;
            for (;;) {
                size_t len = strcspn(e, "+,");
                std::string item(e, len), id = item;
                float value = 1;
                if (size_t c = item.find(':'); c != std::string::npos) { id = item.substr(0, c); value = (float)atof(item.c_str() + c + 1); }
                int p = input_map::pad_from_id(id);
                if (p > 0) out.push_back({a, b, p, value});
                else LOG("[overlay] WWHD_TEST_PAD: unknown controller input %s", id.c_str());
                e += len;
                if (*e != '+') break;
                e++;
            }
            if (*e != ',') break;
            e++;
        }
        return out;
    }();
    const uint64_t f = render::frame_count();
    for (const Hold& h : holds)
        if (f >= h.from && f <= h.to) v[h.pad] = std::max(v[h.pad], h.value);
}

static std::mutex g_vr_pad_mu;
static float g_vr_pad[input_map::kPadCount] = {};
static bool g_vr_pad_on = false;
// the VR controller (set_vr_controller) on top of the host's: the stronger of the two for each input
static void merge_vr_controller(float* values) {
    std::lock_guard<std::mutex> lk(g_vr_pad_mu);
    if (!g_vr_pad_on) return;
    for (int i = 0; i < input_map::kPadCount; ++i) values[i] = std::max(values[i], g_vr_pad[i]);
}
static std::atomic<bool> g_scroll_to_vr{false};  // open_vr_settings: the VR tab scrolls to its top
static std::atomic<bool> g_vr_tab_pending{false};  // open_vr_settings: the VR tab chosen (render thread)
void read_controller() {
    if (g_vr_tab_pending.exchange(false)) {
        const int t = ext::tab_index("vr");
        if (t >= 0) U.select_tab = U.tab = t;
    }
    std::copy(std::begin(U.values), std::end(U.values), std::begin(U.prev));
    if (g_no_host) {
        std::fill(std::begin(U.values), std::end(U.values), 0.0f);
#ifndef WWHD_SDL_HOST
        if (getenv("WWHD_TEST_PAD")) { test_pad(U.values); poll_controller_shortcuts(U.values); }
#endif
        return;
    }
    input::host_controller_values(U.values);
    merge_vr_controller(U.values);
    if (ext::text_input()) {
        // a platform keyboard of a text field (text_entry::field) has the controller: the inputs held
        // there stay from the menu until each one is released, as from the game (release_gate.h)
        static ReleaseGate keyboard_gate;
        keyboard_gate.filter(U.values, text_entry::field_active());
    }
    using namespace input_map;
#ifndef WWHD_SDL_HOST
    // The AppKit host still supplies controller state on its render path.
    poll_controller_shortcuts(U.values);
#endif
}

// ---------------------------------------------------------------- widgets
using widgets::help;
using widgets::note;
using widgets::radio;
using widgets::check;
using widgets::selectable;
void heading(const char* text) {
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.95f, 0.85f, 1.0f));
    ImGui::SeparatorText(text);
    ImGui::PopStyleColor();
}
void warn(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void warn(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.80f, 0.35f, 1.0f));
    ImGui::TextWrappedV(fmt, ap);
    ImGui::PopStyleColor();
    va_end(ap);
}

bool combo(const char* label, int* current, const char* items) {
#ifndef __ANDROID__
    return ImGui::Combo(label, current, items);
#else
    const char* preview = items;
    for (int i = 0; i < *current && *preview; ++i) preview += strlen(preview) + 1;
    bool changed = false;
    if (ImGui::BeginCombo(label, preview)) {
        int index = 0;
        for (const char* item = items; *item; item += strlen(item) + 1, ++index) {
            const bool selected = index == *current;
            if (selectable(item, selected)) { *current = index; changed = true; }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
#endif
}

// ---------------------------------------------------------------- tabs
void refresh_slots(bool force) {
    double t = now_s();
    if (!force && U.slots_time >= 0 && t - U.slots_time < 0.5) return;
    U.slots_time = t;
    for (int i = 1; i <= ss::kSlots; i++) U.slots[i] = ss::slot_info(i);
    for (int i = 1; i <= crashrec::kAutoSlots; i++) U.autos[i] = crashrec::auto_info(i);
    U.last_session = ss::slot_info(ss::convenience::kLastSessionSlot);
    for (int i = 1; i <= ss::convenience::kAutoSaves; i++) U.auto_saves[i] = ss::slot_info(ss::convenience::kAutoSaveBase + i);
}

void tab_saves_screenshots();
void tab_saves_crash_recovery();
void tab_saves_folder();
void tab_saves_convenience();
void tab_saves() {
    refresh_slots(false);
    std::string msg = ss::last_message();
    if (!msg.empty()) note("%s", msg.c_str());
    heading("Save file");
    {   // Link's name on the save file being played (mods/player_name.h), as the settings page's Game tab;
        // the prompt shows over the game, not over this window, so Change closes it
        const bool loaded = player_name::loaded();
        ImGui::AlignTextToFramePadding();
        if (loaded) ImGui::Text("Link's name: %s", player_name::current().c_str());
        else ImGui::TextDisabled("Link's name");
        ImGui::SameLine();
        ImGui::BeginDisabled(!loaded);
        if (ImGui::Button("Change...")) {
            set_open(false, OpenReason::API);
            hostui::post([] { player_name::ask(); });
        }
        ImGui::EndDisabled();
        if (loaded) help("Gives your hero a new name on this save file, up to 16 characters (the file select shows the first 8). It's kept the next time you save.");
        else note("Load a save file first.");
    }
    heading("Save states");
    const bool full = ss::full_states();
    const char* keys = ext::features().keyboard ? " Shift+F1..F5 save in game, F6 loads slot 1, F2..F5 load slots 2..5 (Esc or F1 opens this menu)." : "";
    if (full)
        note("Full save states: the whole running game (large, contain game data: never share them).%s", keys);
    else
        note("A save state keeps your progress and where Link stands (a few KB, no game data). Loading enters that place "
             "with that progress; enemies and cutscenes start fresh.%s", keys);
    if (ImGui::BeginTable("slots", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Slot", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("Saved");
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed);
        for (int i = 1; i <= ss::kSlots; i++) {
            const ss::SlotInfo& s = U.slots[i];
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::Text("Slot %d", i);
            ImGui::TableNextColumn();
            if (!s.used) ImGui::TextDisabled("empty");
            else {
                std::string d = s.when + (s.area.empty() ? "" : "  -  " + s.area);
                if (!s.controller.empty()) d += "  -  " + s.controller;
                if (!s.portable) d += "  (full)";
                if (!s.compatible) d += "  (incompatible)";
                ImGui::TextUnformatted(d.c_str());
                if (s.older_other && s.portable) {
                    // decision: an older full state stays on disk; say so (it is large and must not be shared)
                    ImGui::TextDisabled("also holds an older full state (slot%d.bin, %.0f MB)", i, s.older_bytes / 1048576.0);
                    if (overlay::tooltip_hovered())
                        ImGui::SetTooltip("Kept on disk, not loaded: the newer portable state is. It contains game data: "
                                          "don't share it. Delete it in the states folder if you no longer need it.");
                } else if (s.older_other) {
                    ImGui::TextDisabled("also holds an older portable state (slot%d.wwstate)", i);
                }
            }
            ImGui::TableNextColumn();
            if (ImGui::Button("Save")) {
                ss::request_save(i);
                U.slots_time = -1;
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(!s.used || !s.compatible);
            if (ImGui::Button("Load")) {
                ss::request_load(i);
                set_open(false, OpenReason::LoadSlot);
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    tab_saves_convenience();
    // bug reports: the portable state and the save file, never a full state
    const ext::Features& features = ext::features();
    if (features.clipboard) {
        static double copiedAt = -10;
        if (ImGui::Button("Copy save for bug report")) {
            std::string text = ss::bug_report_text();
            hostui::post([text] { hostui::set_clipboard(text); });
            copiedAt = ImGui::GetTime();
        }
        if (ImGui::GetTime() - copiedAt < 2.0) {
            ImGui::SameLine();
            ImGui::TextDisabled("Copied");
        }
        help("Copies the paths of your newest save state and of your save file (cking.sav): attach both files to the bug "
             "report. Save a state at the place of the problem first.");
    } else {
        // no clipboard on this host: the paths are shown (looked up at most once a second)
        static std::string paths;
        static double pathsAt = -10;
        if (ImGui::GetTime() - pathsAt > 1.0) {
            paths = ss::bug_report_text();
            pathsAt = ImGui::GetTime();
        }
        note("For a bug report, attach your newest save state and your save file (cking.sav). Save a state at the "
             "place of the problem first.");
        note("%s", paths.c_str());
    }
    note("States folder: %s", ss::states_dir().c_str());
    if (features.full_states) {
        bool fs;
        if (check("Full save states (large, contain game data, don't share) - for debugging", full, &fs, !ss::full_states_forced()))
            ss::set_full_states(fs);
        help(ss::full_states_forced() ? "Set by WWHD_FULL_SAVE_STATES or a test variable for this start."
                                      : "Saves the whole running game instead (about 300 MB per slot), exactly as it is. "
                                        "These files contain game code and data: never attach them to a bug report.");
        int savePath=int(ss::save_path());
        if (ImGui::Combo("Full-state save path", &savePath, "Auto\0Streaming (less memory)\0Fast (background compression)\0"))
            ss::set_save_path(ss::SavePath(savePath));
        help("Auto uses less-memory streaming on Android and fast background compression on desktop. "
             "Applies to manual full states and Crash Recovery; loading works with either path.");

    }
#ifndef __ANDROID__
    tab_saves_folder();
#endif
    if (features.screenshots) tab_saves_screenshots();
    if (features.full_states) tab_saves_crash_recovery();  // its automatic states are full states
}

// Settings > Saves > Save folder (mods/save_folder.h): for example a cloud folder, from the next start.
void tab_saves_folder() {
    heading("Save folder");
    const save_folder::View v = save_folder::view();
    if (!v.notice.empty()) note("%s", v.notice.c_str());
    note("In use: %s%s", v.folder.c_str(), v.custom ? "" : " (the default folder)");
    if (v.pending)
        note("From the next start: %s. Your save is copied there then (never moved).",
             v.chosen.empty() ? "the default folder" : v.chosen.c_str());
    if (ImGui::Button("Choose save folder...")) hostui::choose_save_folder([](std::string path) { save_folder::choose(path); });
    ImGui::SameLine();
    ImGui::BeginDisabled(!v.custom && v.chosen.empty());
    if (ImGui::Button("Back to default")) save_folder::choose("");
    ImGui::EndDisabled();
    help("Keeps your save in a folder you choose, for example in OneDrive, Dropbox, iCloud Drive or Google Drive, so the "
         "cloud app keeps it the same on your computers. Only the save goes there: save states and settings stay on this "
         "computer. The change takes effect the next time you start the game. Close the game on one computer before "
         "playing on another.");
}

void tab_saves_screenshots() {
    heading("Screenshots");
    {
        // The Screenshot shortcut and any migrated single-button controller binding.
        const input_map::Mapping m = input_map::current();
        std::string keys;
        for (auto k : m.shortcuts[input_map::kPhoto].keys)
            if (k.code != input_map::kNoKey) keys += (keys.empty() ? "" : " or ") + input_map::shortcut_key_label(k);
        if (m.pad[input_map::kScreenshot] != input_map::kPadNone)
            keys += (keys.empty() ? "controller " : " or controller ") + std::string(input_map::pad_short_label(m.pad[input_map::kScreenshot]));
        if (keys.empty()) note("Screenshot is not bound: set a key in the Shortcuts tab.");
        else note("%s in game saves the TV picture as a PNG at the internal resolution, without this menu (change the key in Controls).", keys.c_str());
    }
    bool gp;
    if (check("Also save the GamePad screen (while it is shown)", screenshot::gamepad_too(), &gp))
        hostui::post([gp] { screenshot::set_gamepad_too(gp); });
    help("A second file, ..._GamePad.png, while the GamePad picture is on screen (its window or the overlay in the TV picture).");
    if (hostui::can_open_folder()) {
        if (ImGui::Button("Open screenshots folder")) {
            std::string d = screenshot::dir();
            hostui::post([d] { hostui::open_folder(d); });
        }
        ImGui::SameLine();
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", screenshot::dir().c_str());
}

// Last session, Auto save and At start (save_convenience.h): portable states in their own slots
void tab_saves_convenience() {
    namespace conv = ss::convenience;
    heading("Last session and auto saves");
    auto row = [](int id, const char* name, const ss::SlotInfo& s) {
        ImGui::PushID(id);
        ImGui::BeginDisabled(!s.used || !s.compatible);
        if (ImGui::Button("Load")) {
            ss::request_load(id);
            set_open(false, OpenReason::LoadSlot);
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        if (s.used && s.compatible) ImGui::Text("%s:  %s%s%s", name, s.when.c_str(), s.area.empty() ? "" : "  -  ", s.area.c_str());
        else ImGui::TextDisabled("%s:  %s", name, s.used ? "incompatible" : "empty");
        ImGui::PopID();
    };
    row(conv::kLastSessionSlot, "Last session", U.last_session);
    help("Taken when you quit the game (on Android also when the app goes to the background), unless a cutscene or "
         "dialogue is running then. A small portable state: your progress and where Link stands.");
    for (int i = 1; i <= conv::kAutoSaves; i++) {
        char name[32];
        snprintf(name, sizeof name, "Auto save %d", i);
        row(conv::kAutoSaveBase + i, name, U.auto_saves[i]);
    }
    const int minutes = ss::auto_save_minutes();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Auto save every");
    for (int m : conv::kAutoSaveMinutes) {
        ImGui::SameLine();
        char label[16];
        if (m) snprintf(label, sizeof label, "%d min", m);
        else snprintf(label, sizeof label, "Off");
        if (radio(label, minutes == m)) ss::set_auto_save_minutes(m);
    }
    help("Saves a small portable state in the background into Auto save 1 to 3, the oldest first. If the game is in a "
         "cutscene or dialogue, it tries again a little later. Separate from Crash Recovery.");
    const conv::StartChoice start = conv::parse_start(ss::at_start());
    int current = start.what == conv::Start::kLastSession ? 1 : start.what == conv::Start::kSlot ? 1 + start.slot : 0;
    if (combo("At start", &current, "Intro as usual\0Continue last session\0Slot 1\0Slot 2\0Slot 3\0Slot 4\0Slot 5\0\0"))
        ss::set_at_start(current == 0 ? "intro" : current == 1 ? "last" : "slot" + std::to_string(current - 1));
    help("Loads that state when the game starts, as soon as you continue a Quest Log on the title screen. An empty "
         "slot starts the game as usual.");
}

void tab_saves_crash_recovery() {
    heading("Crash Recovery");
    bool on;
    if (check("Crash Recovery (automatic state every few minutes)", crashrec::enabled(), &on)) crashrec::set_enabled(on);
    help("Saves the game into automatic states in the background and records the controller input since the latest "
         "one. After a crash, the crash log says how to load it. Saving freezes the game for a moment.");
    for (int i = 1; i <= crashrec::kAutoSlots; i++) {
        const crashrec::AutoInfo& a = U.autos[i];
        ImGui::PushID(100 + i);
        ImGui::BeginDisabled(!a.used);
        if (ImGui::Button("Load")) {
            crashrec::request_load(i);
            set_open(false, OpenReason::LoadSlot);
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        if (a.used) ImGui::Text("Automatic state %d:  %s%s%s", i, a.when.c_str(), a.area.empty() ? "" : "  -  ", a.area.c_str());
        else ImGui::TextDisabled("Automatic state %d:  empty", i);
        ImGui::PopID();
    }
}

std::string performance_device() {
    std::string device = render::device();
#ifdef __APPLE__
    if (!render::vulkan()) device += ", driver: " + reporthdr::os_description();
#endif
#ifdef __ANDROID__
    const auto driver = gfxvk::drivers::active_name();
    if (!driver.empty()) device += " (" + driver + ")";
#endif
    return device.empty() ? "GPU/driver: n/a" : device;
}

std::string performance_report() {
    float sum = 0, worst = 0;
    for (float f : U.frame_ms) { sum += f; worst = std::max(worst, f); }
    char frame[180];
    snprintf(frame, sizeof frame, "Output FPS %.1f (average %.1f), render interval %.2f ms (worst %.2f), average logic steps/s %.1f\n",
             U.fps, g_average.fps, sum / 120.0f, worst, g_average.logic);
    std::string report = std::string(frame);
#if WWHD_DECOMP
    if (const std::string t60line = g_t60_rate.line(); !t60line.empty()) report += t60line + "\n";
#endif
    report += perf::summary();
    report += render_objects::line() + "\n";  // live shaders/pipelines, memory mappings (render_objects.h)
    report += dynres::status() + "\n";
#ifdef WWHD_HAS_VULKAN
    if (render::vulkan()) report += gfxvk::ngx_vk::status() + "\n";  // NVIDIA DLSS: what the driver offers (ngx_vk.h)
    if (render::vulkan()) {  // replacement texture packs: their images' VRAM used / budget (texture_pack_vk.h)
        const std::string packs = gfxvk::texture_pack_status();
        if (!packs.empty()) report += packs + "\n";
    }
#endif
#ifdef __ANDROID__
    report += android_telemetry() + "\n";
    if (bool available = false; core_choice::chosen()) report += "Keep off the fastest cores: " + core_choice::device_status(available) + "\n";
#endif
    report += "CPU time is thread running time per output frame. GPU submission intervals may include stalls; not GPU load.\n";
    report += bgshaders::report_line();  // Shader compile level: draws left out, waits
    report += rprof::report_section();  // the detailed sections, or a line on how to turn them on
    // which build, system, GPU and rendering-path switches (report_header.h)
    reporthdr::Info h;
    h.version = build::version();
    h.commit = build::commit();
    h.variant = build::variant();
    h.os = reporthdr::os_description();
    h.gpu = performance_device();
    h.renderer = render::api_name(render::active());
    h.host = hostui::name();
    h.fps = framegen::requested() ? "60 fps (generated)" : interp::mode() == 1 ? std::to_string(interp::fps()) + " fps interpolation" : "30 fps";
    if (interp::mode() == 1) h.keepGameSpeed = interp::paced_interpolation();  // at that rate
    h.scale = hostui::res_scale();
#ifdef WWHD_HAS_VULKAN
    if (render::vulkan()) {
        h.bufferCache = gfxvk::buffer_cache_enabled();
        h.submissionPool = int(gfxvk::submission_pool_slots());
        h.overrides = reporthdr::vulkan_overrides([](const char* n) -> const char* { return getenv(n); });
    }
#endif
    if (const int g = motion::settings().source; g != motion::kOff) h.gyro = motion::source_id(g);
    reporthdr::Display d;
    d.hz = interp::display_hz();
    d.overridden = interp::display_hz_overridden();
    d.requestedHz = interp::requested_display_hz();
    interp::display_hz_seen(&d.seenLo, &d.seenHi);
    // the drawn rate: frame interpolation's (capped to the display) or the original 30
    d.fps = interp::mode() == 1 ? interp::output_fps() : 30;
    h.display = reporthdr::display_line(d);
    report = reporthdr::format(h) + report;
    return report;
}

// (VR fork) Prepare shaders at start (gfx/shader_prepare.h), in Graphics > Shader cache and VR > Graphics and frame
// rate: one setting, applied at the next start
static void prepare_shaders_option() {
#ifdef WWHD_HAS_VULKAN
    std::string saved;
    const bool on = shaderprep::saved_on(hostui::get(shaderprep::kSettingKey, saved), saved.c_str());
    const char* env = shaderprep::env_override();
    bool v = on;
    if (check("Prepare shaders at start", on, &v, !env))
        hostui::post([v] { hostui::set(shaderprep::kSettingKey, v ? "1" : "0"); });
    help("Before the game starts, builds every shader pipeline saved from earlier play (and the shader cache's), while "
         "the game waits; then first visits to a place do not stutter while they are built. The wait is longer the more "
         "was saved (seconds to a minute or two; progress in the log). On by default. Off: they are built in the "
         "background during the title screen. Vulkan only; applies at the next start.");
    if (env) note("WWHD_PREPARE_SHADERS=%s is set for this start and takes precedence.", env);
    else if (on != shaderprep::requested.load()) note("Applies at the next start.");
#endif
}

// Graphics > Shader cache. Left out with a platform backend (gfx/renderer_ext.h), which keeps its own
// shader caches: the rebuild request and the template export work on Metal's and Vulkan's.
static void shader_cache_section() {
    heading("Shader cache");
    prepare_shaders_option();
    static bool rebuildFailed = false;
    if (ImGui::Button("Rebuild shader cache"))
        rebuildFailed = !shaderprebuild::request_rebuild();
    if (rebuildFailed) note("Could not save the request. Check that the settings folder is writable.");
    else if (shaderprebuild::requested()) note(shaderprebuild::setup_hint());
    help(shaderprebuild::setup_hint());
#ifndef __ANDROID__
    {
        const auto exported = template_export::status();
        ImGui::BeginDisabled(exported.running);
        if (ImGui::Button("Export shader template")) template_export::start();
        ImGui::EndDisabled();
        if (!exported.line.empty()) note("%s", exported.line.c_str());
        help("Saves my-template.bin in the screenshots folder: the shader states and pipelines this computer\n"
             "recorded, as hashes and settings only (no shader code, no game data). Attach it to issue #177\n"
             "so the next release prepares them for everyone.");
    }
#endif
}

#ifndef __ANDROID__
// Graphics > Extra DLLs (dll_loader.h, docs/dll-loader.md): any DLL, loaded from where it was chosen at every start
// (settings.ini "extraDlls"); Load now loads one into this start too
static void extra_dlls_section() {
    static std::mutex mutex;  // the picker's answer arrives on the main thread
    static std::vector<std::string> dlls = [] {
        std::string v;
        hostui::get(dll_loader::kSettingKey, v);
        return dll_loader::split_setting(v);
    }();
    static std::string message;
    auto save = [] { hostui::post([value = dll_loader::join_setting(dlls)] { hostui::set(dll_loader::kSettingKey, value); }); };
    heading("Extra DLLs");
    std::lock_guard<std::mutex> lock(mutex);
    if (dlls.empty()) note("None chosen.");
    for (size_t i = 0; i < dlls.size(); ++i) {
        ImGui::PushID(int(i));
        const std::string state = dll_loader::result(dlls[i]);
        ImGui::TextWrapped("%s", dlls[i].c_str());
        if (state.empty()) note("Loads at the next start.");
        else if (state == "loaded") note("Loaded.");
        else warn("Not loaded: %s", state.c_str() + (state.rfind("failed: ", 0) == 0 ? 8 : 0));
        if (state != "loaded") {
            if (ImGui::Button("Load now")) {
                std::string error;
                message = dll_loader::load_one(dlls[i], error) ? std::string() : "Cannot load: " + error;
            }
            ImGui::SameLine();
        }
        bool removed = false;
        if (ImGui::Button("Remove")) {
            dlls.erase(dlls.begin() + i);
            save();
            removed = true;
        }
        ImGui::PopID();
        if (removed) break;
    }
    if (ImGui::Button("Add DLL...")) {
        hostui::choose_file("DLL", "dll", false, [save](std::string path) {
            std::lock_guard<std::mutex> lock(mutex);
            if (std::find(dlls.begin(), dlls.end(), path) == dlls.end()) dlls.push_back(path);
            save();
        });
    }
    if (!message.empty()) warn("%s", message.c_str());
    help("Any DLL you choose is loaded from where it is every time the game starts, before the renderer and VR start\n"
         "(so a DLL that hooks Vulkan or OpenXR is in place). Load now also loads it into this start, after they have\n"
         "started. Remove takes effect at the next start. Only choose DLLs you trust: they run with the game's rights.\n"
         "The VR launcher's Graphics tab has the same list. Each DLL's result is in the log ([dlls] lines).");
}
#endif

#if defined(WWHD_HAS_VULKAN) && !defined(__ANDROID__)
#endif

void tab_graphics() {
    if (!render::platform()) shader_cache_section();
#ifdef __ANDROID__
    heading("GPU driver (Snapdragon / Adreno)");
    note("Active: %s", gfxvk::drivers::active_name().c_str());
    auto driver_action = [](auto fn) { hostui::post([fn] { try { fn(); } catch (const std::exception& e) { LOG("[vulkan driver] %s", e.what()); } }); };
    if (ImGui::Button("Install driver ZIP...")) driver_action([] { gfxvk::drivers::request_install(); });
    auto selected = gfxvk::drivers::selection();
    if (radio("System driver", selected.empty())) driver_action([] { gfxvk::drivers::select(""); });
    for (const auto& driver : gfxvk::drivers::installed()) {
        ImGui::PushID(driver.id.c_str());
        auto id = driver.id;
        if (radio((driver.name + " " + driver.version).c_str(), selected == id))
            driver_action([id] { gfxvk::drivers::select(id); });
        ImGui::SameLine();
        if (ImGui::Button("Remove")) driver_action([id] { gfxvk::drivers::remove(id); });
        ImGui::PopID();
    }
    note("%s", gfxvk::drivers::message().c_str());
    help("Driver changes take effect on restart. An unfinished first 120-frame probe selects the system driver on the next start.");
#endif
    if (render::can_choose()) {
        heading("Renderer (takes effect after a restart)");
        for (render::Api a : {render::Api::Metal, render::Api::Vulkan}) {
            std::string label = a == render::Api::Vulkan ? "Vulkan (MoltenVK)" : "Metal";
            if (a == render::active()) label += "  - in use";
            if (radio(label.c_str(), render::preferred() == a, render::compiled(a)))
                post_changed([a] { render::set_preferred(a); });
            ImGui::SameLine();
        }
        ImGui::NewLine();
        if (!render::fallback_reason().empty()) note("This start: %s", render::fallback_reason().c_str());
        if (render::restart_pending()) {
            note("The game uses %s after a restart. Progress since your last save is lost.", render::api_name(render::preferred()));
            if (ImGui::Button("Restart now")) hostui::post([] { render::restart(); });
        }
    }
    heading("Frame rate");
    int m = interp::mode(), f = interp::fps();
#if WWHD_DECOMP
    // the decomp build's true logic (t60/t60.h): its own choices below; every other choice returns to 30 logic steps
    const int tn = t60::requested_n();
    static constexpr auto logic30 = [] { interp::set_true_logic(1); };
#else
    constexpr int tn = 1;
    static constexpr auto logic30 = [] {};
#endif
    // 60 fps (generated, framegen.h): Vulkan only; one choice with the others (picking another clears it)
    const bool genShown = framegen::available(), gen = genShown && m == 0 && framegen::chosen(), genFixed = framegen::env_override();
    if (radio("30 fps (original)", m == 0 && !gen && tn <= 1)) post_changed([] { logic30(); interp::set_mode(0); framegen::set_chosen(false); });
    for (int r : {40, 60, 90, 120, 240}) {
        ImGui::SameLine();
        char label[16];
        snprintf(label, sizeof label, "%d fps", r);
        if (radio(label, m == 1 && f == r && tn <= 1))
            post_changed([r] { logic30(); framegen::set_chosen(false); interp::set_fps(r); interp::set_mode(1); });
    }
    help("40, 60, 90, 120 and 240 fps: frame interpolation. The game logic keeps its 30 steps a second, and the\n"
         "frames in between are drawn blended (1 in-between frame per step at 60 fps, 2 at 90 fps, 3 at 120 fps,\n"
         "7 at 240 fps). The display shows at most its refresh rate: higher choices draw that many.\n"
         "90 fps needs a 90 or 180 Hz display, or one with variable refresh (Adaptive-Sync,\n"
         "FreeSync, G-Sync; phones with an adaptive refresh rate) at 90 Hz or more; elsewhere 60 fps are drawn.\n"
         "40 fps draws 4 frames for every 3 steps (1 in-between frame per 3 steps), for 40, 80 and\n"
         "120 Hz screens (a Steam Deck set to 40 Hz or 80 Hz, phones with a 120 Hz panel).");
    if (genShown) {
        if (radio("60 fps (generated, experimental)", gen && tn <= 1, !genFixed))
            post_changed([] { logic30(); interp::set_mode(0); framegen::set_chosen(true); });
        help("The game runs at its own 30 fps, and every other frame is made on the graphics chip from the\n"
             "frame before it: the picture moves on by half the camera's last step (and objects by half of\n"
             "their own), while the HUD stays where it is. Costs much less than frame interpolation, so it\n"
             "holds 60 where the processor cannot draw 60 frames. Moving edges can look less exact than\n"
             "real frames. Not with fast forward or stereo 3D (the real 30 frames are shown then).");
        if (genFixed) note("Set by WWHD_FRAMEGEN for this start.");
    }
#if WWHD_DECOMP
    if (radio("60 fps (true logic)", tn == 2)) post_changed([] { interp::set_true_logic(2); });
    ImGui::SameLine();
    if (radio("90 fps (true logic)", tn == 3)) post_changed([] { interp::set_true_logic(3); });
    ImGui::SameLine();
    if (radio("120 fps (true logic, experimental)", tn == 4)) post_changed([] { interp::set_true_logic(4); });
    help("True logic (this build only): the game itself runs 60 (90, 120) steps a second instead of 30,\n"
         "and every frame is drawn from its own step. Takes effect at once (with the next frame). Events,\n"
         "messages, menus and stage changes still run at 30 steps. 90 needs a 90 or 180 Hz display or variable\n"
         "refresh (as 90 fps above; elsewhere it runs as 60 fps true logic). 120 needs a 120 Hz display and a\n"
         "fast computer (experimental).");
    if (t60::n_from_env()) note("Set by WWHD_T60_STEPS for this start (not saved).");
#endif
    // the display's refresh rate, and what the chosen rate draws on it (interp::output_fps)
    if (const int hz = interp::display_hz(); hz > 0) {
        const int out = interp::output_fps();
        if (m == 1 && f == 90 && out < f)
            note("Your display: %d Hz%s. 90 fps needs a 90 or 180 Hz display or variable refresh (VRR) at\n"
                 "90 Hz or more: here 90 fps would be shown unevenly, so an even 60 fps is drawn%s.", hz,
                 interp::display_vrr() ? " (VRR, below 90 Hz)" : "", tn == 3 ? " (true logic at 60 steps)" : "");
        else if (m == 1 && f == 90 && interp::display_vrr())
            note("Your display: %d Hz with variable refresh (VRR%s): 90 fps are shown evenly.", hz,
                 interp::display_vrr_overridden() ? ", WWHD_DISPLAY_VRR" : interp::display_vrr_detected() ? ", detected" : ", as you chose");
        else if (m == 1 && f == 40 && !interp::pacing::even_on_display(40, hz))
            note("Your display: %d Hz. 40 fps needs a 40, 80 or 120 Hz screen: here each frame stays on\n"
                 "screen for 1 or 2 refreshes in turn (uneven motion). Choose 30 or 60 fps, or set the\n"
                 "screen to 40, 80 or 120 Hz.", hz);
        else if (m == 1 && out < f)
            note("Your display: %d Hz. %d fps needs a %d Hz display; %d fps are drawn (the display cannot show more).", hz, f, f, out);
        else if (m == 1 && f > hz + 2)
            note("Your display: %d Hz. Frames beyond %d a second are drawn but not shown (presentation without vsync).", hz, hz);
        else
            note("Your display: %d Hz", hz);
    } else if (m == 1 && f > 60) {
        note("Display refresh rate unknown: %d fps are drawn; frames beyond the display's rate are not shown.", f);
    }
    // 90 fps: FreeSync / G-Sync (Vulkan cannot see them) as the player says (saved: displayVrr); hosts that detect
    // variable refresh (Android's adaptive refresh rate) need no choice
#ifndef __ANDROID__  // (Android detects an adaptive refresh rate itself)
    if (m == 1 && f == 90 && !interp::display_vrr_detected()) {
        bool vrr;
        if (check("My display has variable refresh (FreeSync / G-Sync / Adaptive-Sync)", interp::vrr_chosen(), &vrr,
                  !interp::display_vrr_overridden()))
            post_changed([vrr] { interp::set_vrr_chosen(vrr); });
        help("Turn on only if variable refresh is on for this display (in its menu and the graphics driver)\n"
             "and the game runs in full screen: the display then refreshes when a frame comes, and 90 fps\n"
             "are shown evenly at any refresh rate of 90 Hz or more. Without it 90 fps would be shown for\n"
             "1 and 2 refreshes in turn (uneven), so an even 60 fps is drawn instead. A Mac's ProMotion screen\n"
             "does not count: it shows the frames on its 120 Hz grid.");
        if (interp::display_vrr_overridden()) note("Set by WWHD_DISPLAY_VRR for this start.");
    }
#endif
    if (m == 1) {
        bool paced;
        if (check("Keep game speed (recommended)", interp::paced_interpolation(), &paced, !getenv("WWHD_INTERP_PACED")))
            post_changed([paced] { interp::set_paced_interpolation(paced); });
        help("When the computer cannot draw all frames, skip in-between frames instead of slowing the\n"
             "whole game down. The performance overlay shows how many are drawn.\n"
             "Off: every logic step waits for all of its frames, so if the frame target is not reached\n"
             "(e.g. 120/240 fps at a high internal resolution) the whole game runs in slow motion.\n"
             "Saved separately for 40/60 fps (off by default; on by default on Android and Windows on ARM)\n"
             "and 90/120/240 fps (on by default).");
        if (!interp::paced_interpolation())
            note("Off: if this computer cannot reach %d fps, the whole game slows down (the performance\n"
                 "overlay then shows fewer than 30 logic steps/s). Turn it on to keep the game's speed.", interp::fps());
#if WWHD_DECOMP
        else if (t60::requested_n() > 1)
            note("With true logic: a frame that doesn't fit in time runs as one 30 fps step instead of %d\n"
                 "steps, so the game keeps its speed and that moment is shown at 30 fps.", t60::requested_n());
#endif
    }
#ifdef WWHD_DECOMP_FAST
    // decomp build, fast mode: cheap in-between frames + c2 as one set (cheapib/render_replay.h; saved, read at start)
    {
        static bool renderReplay = cheapib::render_replay::chosen();
        const bool fixed = getenv("WWHD_RENDER_REPLAY") != nullptr;
        bool on;
        if (check("Faster rendering (replays unchanged draws)", renderReplay, &on, !fixed)) {
            renderReplay = on;
            hostui::post([on] { hostui::set("renderReplay", on ? "1" : "0"); });
        }
        help("Applies after restarting the game. On by default. With 40-240 fps, the frames between two game\n"
             "steps replay the step's draws and update only what moves, instead of drawing everything again,\n"
             "and no more of them are planned than the GPU can draw in time: faster, steadier rendering (on a\n"
             "phone at 120 fps about a quarter less render time, up to a tenth more frames, fewer late frames).\n"
             "Needs the Vulkan renderer and \"Record graphics on a second thread\" (Advanced; on by default\n"
             "on phones).");
        if (fixed) note("Set by WWHD_RENDER_REPLAY for this start.");
        else if (renderReplay != cheapib::render_replay::chosen()) note("Restart the game to apply.");
        else if (const char* why = cheapib::render_replay::inactive_reason()) note("%s", why);
    }
#endif
#ifdef __ANDROID__
    // the heat guard exists on Android only (platform/perf_hint.cpp); WWHD_HEAT_GUARD wins and is not saved
    {
        const int hg = heat_guard::choice.load();
        const bool editable = !heat_guard::env_override();
        ImGui::TextUnformatted("Heat guard");
        static const char* const hgNames[] = {"Normal", "Relaxed", "Off"};
        for (int i = heat_guard::kNormal; i <= heat_guard::kOff; i++) {
            ImGui::SameLine();
            char label[24];
            snprintf(label, sizeof label, "%s##heatguard", hgNames[i]);
            if (radio(label, hg == i, editable)) post_changed([i] { heat_guard::choice = i; });
        }
        help("When the device gets hot, 60 fps pauses until it cools down. Relaxed and Off keep 60 fps\n"
             "longer, but the device may slow down or get warm. Normal suits this device; Relaxed waits\n"
             "longer on any device; Off never pauses 60 fps for heat.");
    }
    // Android only too (platform/core_choice.cpp, #810); saved as avoidFastestCores, WWHD_AVOID_FASTEST_CORES wins
    {
        bool available = false, on = false;
        const std::string state = core_choice::device_status(available);
        if (check("Keep off the fastest cores", core_choice::chosen(), &on,
                  (available || core_choice::chosen()) && !core_choice::env_override()))
            hostui::post([on] { core_choice::choose(on); hostui::set("avoidFastestCores", on ? "1" : "0"); });
        help("Off by default: the game runs on the device's fastest processor cores, which also use the most power.\n"
             "On: it runs on the next fastest ones. That can save battery and heat where they are fast enough (try\n"
             "it on your device). Where they aren't, you see fewer frames, and in busy places the game may slow down.\n"
             "Applies at once.");
        note("%s", state.c_str());
    }
#endif
    // debug only, not saved (gx2::uncapped)
    bool unc;
    if (check("Uncapped (debug: the game runs too fast)", gx2::uncapped(), &unc)) hostui::post([unc] { gx2::set_uncapped(unc); });
    help("Debug only, to see how many frames a second this computer can draw: no frame limit and no\n"
         "vsync. The game counts frames, so it runs faster than normal. The frame rate is in the window\n"
         "title and the performance overlay. Not saved. (With frame interpolation and Keep game speed\n"
         "on, the game logic still keeps 30 steps a second.)");

    heading("Internal resolution");
    // (0.5x and 0.75x: the 3D view drawn smaller, dynres.h fixed_factor; for slow processors' graphics, the Quest and
    // the Steam Frame)
    // (4x, the renderer's highest: added 2026-11-04 for PC VR; four times the pixels of 2x, for a fast graphics card)
    static const float scales[] = {0.5f, 0.75f, 1.0f, 1.5f, 2.0f, 3.0f, 4.0f};
    static const char* const names[] = {"0.5x  (640x360)", "0.75x  (960x540)", "1x  (1280x720)", "1.5x  (1920x1080)",
                                        "2x  (2560x1440)", "3x  (3840x2160)", "4x  (5120x2880)"};
    float cur = hostui::res_scale();
    for (int i = 0; i < 7; i++) {
        if (i && i != 3 && i != 6) ImGui::SameLine();  // (rows of three, 4x on its own)
        float s = scales[i];
        if (radio(names[i], std::fabs(cur - s) < 0.01f)) post_changed([s] { hostui::set_res_scale(s); });
    }
    if (dynres::fixed_applies_at_start())
        help("On this headset a new internal resolution is drawn from the next start.");
#ifdef WWHD_VR
    if (uint32_t w = 0, h = 0; vr::picture_size(w, h))
        help("In VR the eyes are drawn at the VR tab's Headset resolution; this sets the shadows and other buffers.");
#endif

    heading("Dynamic resolution");
    {
        static const float mins[] = {0.0f, 0.75f, 0.5f};
        static const char* const dnames[] = {"Off##dynres", "Down to 75%##dynres", "Down to 50%##dynres"};
        const float dm = dynres::min_factor();
        for (int i = 0; i < 3; i++) {
            if (i) ImGui::SameLine();
            const float m = mins[i];
            if (radio(dnames[i], std::fabs(dm - m) < 0.01f, !dynres::min_from_env()))
                post_changed([m] { dynres::set_min(m); hostui::set("dynResMin", m > 0 ? std::to_string(m) : "0"); });
        }
        help("Lowers the internal resolution while the graphics chip cannot keep up with the frame rate, down to\n"
             "the chosen share of it, and raises it again when there is room. The picture is softer while it is\n"
             "lower. Helps where the graphics chip is the limit (phones, older computers at a high resolution);\n"
             "when the processor is the limit, the resolution stays.");
        if (dynres::on()) note("%s", dynres::status().c_str());
    }

#ifdef WWHD_HAS_VULKAN
    if (render::g_backend->api == render::Api::Vulkan) {
        heading("Grass draw distance");
        static const int dists[] = {0, 4000, 3000, 2000};
        static const char* const gnames[] = {"All (original)##grass", "Far##grass", "Medium##grass", "Near##grass"};
        const int gd = render::grass_distance();
        const bool editable = !getenv("WWHD_GRASS_DISTANCE");
        for (int i = 0; i < 4; i++) {
            if (i) ImGui::SameLine();
            const int d = dists[i];
            if (radio(gnames[i], gd == d, editable)) post_changed([d] { render::set_grass_distance(d); });
        }
        help("Tall grass patches farther than this from the camera are not drawn. The forest's tall grass is drawn as\n"
             "thousands of separate patches; drawing fewer of them frees the processor where it is the limit.\n"
             "Near: about 60 fps instead of 46 in the thickest grass on a dual-core laptop; distant grass gets\n"
             "thinner. All draws every patch, as the original game. Applies immediately.");
    }
#endif
    float fovPercent=aspect::fov_scale()*100.0f;
    if(ImGui::SliderFloat("Gameplay FOV", &fovPercent,75.0f,250.0f,"%.0f%%",ImGuiSliderFlags_AlwaysClamp))
        hostui::post([fovPercent] { game_settings::set_fov_scale(fovPercent / 100.0f); });  // (game_settings.h, as the item menu's page)
    help("100% keeps the original field of view. Higher values show more of the world and make Link\n"
         "appear smaller. Applies to gameplay and combat in 2D and 3D. Cutscenes, dialogue,\n"
         "scene transitions and menus keep their authored FOV. First-person view, item aiming and\n"
         "the Telescope are widened by the same factor, so their zoom is weaker above 100%.\n"
         "Maximum vertical FOV: 110 degrees. Wider settings also widen visibility/culling checks.");

    heading("Aspect ratio");
    int am = aspect::mode();
    for (const auto i : aspect::kPresets) {
        if (i) flow::next(flow::check(aspect::mode_name(i)));
        if (radio(aspect::mode_name(i), am == i))
            post_changed([i] { aspect::set_mode(i); hostui::set("aspectMode", std::to_string(i)); });
    }

    heading("Constrain HUD to aspect ratio");
    {
        const float display = aspect::requested();
        const int hm = aspect::hud_mode();
        // A saved choice from a wider display is inactive here; show Match as the effective choice.
        const bool chosen = aspect::hud_mode_fits(hm, display);
        // "21:9"/"32:9" repeat the Aspect ratio radios above: a scope keeps their IDs apart.
        ImGui::PushID("hudAspect");
        for (const auto i : aspect::kHudPresets) {
            if (i) flow::next(flow::check(aspect::hud_mode_name(i)));
            const bool enabled = aspect::hud_mode_fits(i, display);
            if (radio(aspect::hud_mode_name(i), chosen ? hm == i : i == aspect::kHudMatch, enabled))
                post_changed([i] { aspect::set_hud_mode(i); hostui::set("hudAspectMode", std::to_string(i)); });
        }
        ImGui::PopID();
        help("Keeps gameplay HUD elements (hearts, magic, rupees, button prompts, the minimap and other\n"
             "mod UI) at the edges of a narrower picture shape. The world, enemy health bars, menus and\n"
             "full-screen screens keep their places. The choice cannot be wider than the picture; those\n"
             "options are greyed out. Match display leaves the HUD where it is now.");
    }

#ifdef WWHD_HAS_VULKAN
    if (render::g_backend->api == render::Api::Vulkan) {
        heading("Stereoscopic 3D (experimental)");
        const char* modes[] = {"Off", "Half SBS", "Full SBS", "Top and bottom (TAB)"};
        int mode = stereo::requestedMode.load();
        if (ImGui::Combo("3D output", &mode, modes, stereo::Count))
            post_changed([mode] { stereo::set_mode(mode); hostui::set("stereoMode", std::to_string(mode)); });
        float depth = stereo::requestedDepth.load(), convergence = stereo::requestedConvergence.load();
        if (ImGui::SliderFloat("3D depth", &depth, 0.0f, 5.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp))
            post_changed([depth] { stereo::set_depth(depth); hostui::set("stereoDepth", std::to_string(depth)); });
        if (ImGui::SliderFloat("Convergence", &convergence, 10.0f, 10000.0f, "%.0f", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp))
            post_changed([convergence] { stereo::set_convergence(convergence); hostui::set("stereoConvergence", std::to_string(convergence)); });
        bool swap = stereo::requestedSwap.load();
        if (ImGui::Checkbox("Swap eyes", &swap))
            post_changed([swap] { stereo::requestedSwap = swap; hostui::set("stereoSwap", swap ? "1" : "0"); });
        help("Separate geometry rendering for each eye. Half SBS and TAB are anamorphic; Full SBS preserves each eye's pixels. Experimental: scene and effect validation is in progress.");
    }
#endif
#if defined(WWHD_HAS_VULKAN) && defined(WWHD_HDR_OUTPUT)
    if(render::vulkan()) {
        heading("HDR output");
        note("HDR expands the game's SDR picture; it cannot recover clipped lighting. Highlight expansion controls the HDR effect. For an SDR comparison, use Gamma 2.2, exposure 0 and highlight expansion 0. SDR screenshots remain SDR.");
        // On XWayland the saved HDR choice applies from the next start (it falls back to SDR now).
        const bool restart=hdr::waylandAfterRestart.load();
        const bool chosen=hdr::enabled.load()||(restart&&hdr::fellBackToSdr.load());
        if(radio("SDR",!chosen))post_changed([] {hdr::enabled=false;hdr::fellBackToSdr=false;hostui::set("hdrEnabled","0");});
        ImGui::SameLine();
        // Report the active swapchain; Auto prefers scRGB (backend.cpp make_swapchain).
        const bool pq=hdr::enabled.load()?hdr::pqOutput.load():!hdr::scrgbSupported.load()&&hdr::pqSupported.load();
        const bool display=hdr::displayEnabled.load(),formatOk=hdr::formatSupported.load();
        if(radio(restart?"HDR (after restart)":pq?"HDR (HDR10 PQ)":"HDR (scRGB)",chosen,
                 restart||hdr::selectable(hdr::kWindowsHost,display,formatOk)))
            post_changed([] {hdr::enabled=true;hdr::fellBackToSdr=false;hostui::set("hdrEnabled","1");});
        if(restart)note("The game is running through XWayland, which has no HDR. Choose HDR and restart the game to use Wayland.");
        else {
            if(hdr::fellBackToSdr.load())note("HDR is unavailable on this display. Using SDR output.");
#ifdef _WIN32
            // Issue #593: Windows' own HDR state for this window's monitor (DXGI), not SDL's flag. HDR stays
            // selectable whenever the GPU offers an HDR format; Windows shows it as SDR until HDR is on.
            switch(hdr::availability_note(display,formatOk)) {
            case hdr::Note::NoFormat: note("Your GPU driver offers neither scRGB nor HDR10 output for this window, so HDR can't be chosen."); break;
            case hdr::Note::DisplayOff:
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.80f, 0.35f, 1.0f));
                ImGui::TextWrapped("Windows reports HDR off for the display this window is on. You can still choose HDR, but it "
                                   "will look like SDR until \"Use HDR\" is turned on for this display in Settings > System > Display.");
                ImGui::PopStyleColor();
                break;
            case hdr::Note::None: break;
            }
#else
            if(!hdr::displayEnabled.load())note("Enable HDR in your compositor for the display containing this window.");
            else if(!hdr::formatSupported.load())note("This Vulkan surface supports neither scRGB nor HDR10 PQ output.");
#endif
        }
        auto slider=[](const char* label,const char* key,std::atomic<float>& setting,float lo,float hi,const char* fmt) {
            float v=setting.load();ImGui::SetNextItemWidth(260);
            if(ImGui::SliderFloat(label,&v,lo,hi,fmt,ImGuiSliderFlags_AlwaysClamp)) {
                auto* dst=&setting;
                post_changed([dst,v,lo,hi,key] {hdr::set(*dst,v,lo,hi);hostui::set(key,std::to_string(v));});
            }
        };
        if(hdr::enabled.load() && hdr::format.load()!=0 &&
           ((hdr::format.load()==1 && hdr::pqOutput.load()) || (hdr::format.load()==2 && !hdr::pqOutput.load())))
            note(hdr::pqOutput.load()?"scRGB is unavailable on this surface. Using HDR10 (PQ).":"HDR10 (PQ) is unavailable on this surface. Using scRGB.");
        ImGui::BeginDisabled(!hdr::enabled.load());
        int curve=hdr::sdrCurve.load();
        if(combo("SDR curve in HDR",&curve,"Gamma 2.2\0Gamma 2.4\0sRGB\0"))
            post_changed([curve] {hdr::sdrCurve=curve;hostui::set("hdrSdrCurve",std::to_string(curve));});
        help("How the game's picture is turned into HDR. Gamma 2.2 matches most monitors in SDR; try 2.4 for a darker, TV-like look; sRGB is the old setting.");
        int format=hdr::format.load();
        if(combo("HDR format",&format,"Auto\0scRGB\0HDR10 (PQ)\0"))
            post_changed([format] {hdr::format=format;hostui::set("hdrFormat",std::to_string(format));});
        help("Which HDR signal is sent to the display. Auto is best for most setups.");
        slider("Paper white","hdrPaperWhite",hdr::paperWhite,80,500,"%.0f nits");
        help("Brightness of normal whites, including the HUD. The value that matches SDR depends on your desktop; see docs/hdr.md.");
        bool autoPeak=hdr::peakAuto.load();
        if(ImGui::Checkbox("Automatic peak brightness",&autoPeak))
            post_changed([autoPeak] {hdr::peakAuto=autoPeak;hostui::set("hdrPeakAuto",autoPeak?"1":"0");});
        help("Recommended. Uses the peak reported by your display or desktop. Turn it off if the value shown looks wrong. Your manual value is kept.");
        if(autoPeak) {
            ImGui::Text("Peak brightness: %.0f nits",hdr::parameters().peak);
            if(!hdr::valid_automatic_peak(hdr::paperWhite.load(),hdr::headroom.load()))
#ifdef _WIN32
                note("The display reports no peak brightness above the Windows SDR content brightness. Auto uses "
                     "1025 nits; disable Auto to set Peak manually.");
#else
                note("HDR headroom is unavailable. Auto uses 1025 nits; disable Auto to set Peak manually.");
#endif
        }
        else {
            slider("Peak brightness","hdrPeak",hdr::peak,200,4000,"%.0f nits");
            help("The brightest the game can go. Only needed with Automatic peak brightness off.");
        }
        slider("Exposure","hdrExposure",hdr::exposure,-3,3,"%+.2f EV");
        help("Makes the whole picture brighter or darker. Keep it at 0 to match SDR.");
        slider("Highlight expansion","hdrHighlights",hdr::highlights,0,1,"%.2f");
        help("This controls the HDR effect. At 0, HDR aims to match SDR. Higher values brighten highlights beyond normal white. Try 0.15-0.30.");
        slider("Settings menu brightness","hdrMenuWhite",hdr::menuWhite,80,500,"%.0f nits");
        help("Brightness of this settings menu only. It does not change the game's picture.");
        ImGui::EndDisabled();
    }
#endif
    heading("Effects");
    bool v;
    float bloom = render::bloom_strength() * 100.0f;
    ImGui::SetNextItemWidth(260);
    if (ImGui::SliderFloat("Bloom strength", &bloom, 0.0f, 200.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
        post_changed([bloom] { render::set_bloom_strength(bloom / 100.0f); });
    flow::next(flow::button("Off##bloom"));
    if (ImGui::Button("Off##bloom")) post_changed([] { render::set_bloom_strength(0.0f); });
    flow::next(flow::button("Default##bloom"));
    if (ImGui::Button("Default##bloom")) post_changed([] { render::set_bloom_strength(1.0f); });
    help("Glow around bright areas. 100% matches the original game; 0% turns bloom off. Applies immediately.");
    float haze = render::horizon_haze() * 100.0f;
    ImGui::SetNextItemWidth(260);
    if (ImGui::SliderFloat("Horizon haze", &haze, 0.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
        post_changed([haze] { render::set_horizon_haze(haze / 100.0f); });
    flow::next(flow::button("Default##haze"));
    if (ImGui::Button("Default##haze")) post_changed([] { render::set_horizon_haze(1.0f); });
    help("The pale band low in the sky. 100% matches the original game; lower values give a clearer, deeper blue "
         "sky near the horizon. Together with less bloom it gives a more vivid sky. Applies immediately.");
    static const char* const cloudStyles[] = {"Clouds: original", "Toon clouds (Lite)", "Toon clouds (High)"};
    for (int i = 0; i < 3; i++) {
        if (i) flow::next(flow::check(cloudStyles[i]));
        if (radio(cloudStyles[i], render::cloud_style() == i)) post_changed([i] { render::set_cloud_style(i); });
    }
    help("Original keeps the game's painted clouds. Toon clouds draws them as puffy cel-shaded clouds with sunlit "
         "tops, shaded undersides and banks along the horizon, from the same clouds the game places, so weather and "
         "time of day still drive them. Lite is lighter on the GPU (phones, handhelds); High adds self-shadowing.");
    if (check("Cloud shadows", render::cloud_shadows(), &v)) post_changed([v] { render::set_cloud_shadows(v); });
    help("Soft shadows of the drifting sky clouds on the sea, islands and characters. Weaker at dusk, off at night. "
         "Off matches the original game.");
    const bool ao_ok = render::feature_available(render::kFeatureAO);
    static const char* const ao[] = {"AO: original", "AO: centre fix", "AO: centre + noise fix"};
    for (int i = 0; i < 3; i++) {
        if (i) flow::next(flow::check(ao[i]));
        if (radio(ao[i], render::ao_mode() == i, ao_ok)) post_changed([i] { render::set_ao_mode(i); });
    }
    if (check("Full-size occlusion depth", render::ao_hires(), &v, render::feature_available(render::kFeatureAOHires)))
        post_changed([v] { render::set_ao_hires(v); });
    flow::next(flow::check("Full-size torchlight"), 30);
    if (check("Full-size torchlight", render::full_light(), &v)) post_changed([v] { render::set_full_light(v); });
    help("Torches and other point lights at the screen's resolution. Off lights them at half size, as the original "
         "game does, which gives lit objects such as torches blocky, flickering outlines.");
    // the sun shadow's softening at outlines: the game's blur, depth-aware both ways, or Hybrid
    // (render::shadow_edges, render::shadow_rims)
    {
        static const char* const blur[] = {"Original", "Depth-aware", "Hybrid"};
        static const char* const blurHelp[] = {
            "The game's own shadow blur, with a halo on both sides of an outline: outer (on the background behind "
            "an object) and inner (on the object's own edge).",
            "Blurs each surface only with itself: no halos. Shading stops exactly at outlines, a little flatter on "
            "characters. Costs extra GPU time and VRAM (about 83 MB at 3x, 150 MB at 4x), and switching on compiles "
            "new pipelines the first time. (Vulkan)",
            "No outer halo on backgrounds behind objects, while keeping the original inner shadow softening and "
            "rounded character shading. Costs extra GPU time and VRAM (about 120 MB at 3x, 205 MB at 4x), and "
            "switching on compiles new pipelines the first time. (Vulkan)"};
        const char* label = "Shadow blur";
        // Vulkan only: off on the Metal renderer (a disabled combo never opens, so its popup is never inside)
        const bool blurOk = render::feature_available(render::kFeatureShadowBlur);
        const int mode = !blurOk || !render::shadow_edges() ? 0 : render::shadow_rims() ? 2 : 1;
        flow::next(flow::labeled(200, label), 30);
        ImGui::SetNextItemWidth(200);
        ImGui::BeginDisabled(!blurOk);
        if (!blurOk) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        const bool open = ImGui::BeginCombo(label, blur[mode]);
        if (!blurOk) ImGui::PopStyleColor();
        ImGui::EndDisabled();
        if (open) {
            for (int i = 0; i < 3; i++) {
                if (selectable(blur[i], i == mode) && i != mode)
                    post_changed([i] {
                        if (i) render::set_shadow_rims(i == 2);
                        render::set_shadow_edges(i != 0);
                    });
                help(blurHelp[i]);
                if (i == mode) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        help(blurHelp[mode]);
    }
    flow::next(flow::check("Anisotropic filtering"), 30);
    if (check("Anisotropic filtering", render::aniso(), &v, render::feature_available(render::kFeatureAniso)))
        post_changed([v] { render::set_aniso(v); });
    help("Sharper ground, sea and walls seen at a low angle. 16x; on by default in VR, kept apart from the flat "
         "screen's choice; 4x on a standalone headset (Quest, Steam Frame), where it costs less of the GPU.");
    flow::next(flow::check("Edge smoothing (FXAA)"), 30);
    if (check("Edge smoothing (FXAA)", render::fxaa(), &v, render::feature_available(render::kFeatureFXAA)))
        post_changed([v] { render::set_fxaa(v); });
    // sharpening and colour saturation (#746, gfx/post_color.h): the 3D picture before the HUD, after FXAA
    float sharpen = render::sharpen() * 100.0f;
    ImGui::SetNextItemWidth(260);
    if (ImGui::SliderFloat("Sharpening (CAS)", &sharpen, 0.0f, 100.0f, sharpen < 0.5f ? "Off" : "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
        post_changed([sharpen] { render::set_sharpen(sharpen / 100.0f); });
    flow::next(flow::button("Off##sharpen"));
    if (ImGui::Button("Off##sharpen")) post_changed([] { render::set_sharpen(0.0f); });
    flow::next(flow::button("50%##sharpen"));
    if (ImGui::Button("50%##sharpen")) post_changed([] { render::set_sharpen(0.5f); });
    help("AMD's contrast-adaptive sharpening (CAS) on the 3D picture: crisper detail at any resolution, without "
         "halos. The HUD and text are not touched. Off by default; 30-60% suits most screens. Applies immediately.");
    float vibrance = render::vibrance() * 100.0f;
    ImGui::SetNextItemWidth(260);
    if (ImGui::SliderFloat("Colour saturation", &vibrance, 0.0f, post_color::kMaxVibrance * 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
        post_changed([vibrance] { render::set_vibrance(vibrance / 100.0f); });
    flow::next(flow::button("Original##vibrance"));
    if (ImGui::Button("Original##vibrance")) post_changed([] { render::set_vibrance(1.0f); });
    flow::next(flow::button("Vivid##vibrance"));
    if (ImGui::Button("Vivid##vibrance")) post_changed([] { render::set_vibrance(post_color::kVivid); });
    help("Stronger or paler colours on the 3D picture. 100% is the original; Vivid (130%) boosts pale colours "
         "more than strong ones and never clips. The HUD and text are not touched. Works in HDR too.");
    flow::next(flow::check("Sharper text"), 30);
    if (check("Sharper text", render::sharp_text(), &v)) post_changed([v] { render::set_sharp_text(v); });
    help("The game's text (dialogue, the HUD's counters and button words, menus) keeps crisp edges at resolutions "
         "above 1x instead of being scaled up soft. No change at 1x. Off matches the original game.");
    // background_shaders.h: what a draw does while its shader compiles (off / fast)
    {
        static const char* const names[] = {"Shader compile: Off (exact)", "Fast (not exact)"};
        static const char* const tips[] = {
            "Default. Frames wait for their shaders, so pictures are complete, but a first visit to a place can "
            "stutter. (Metal waits up to 25 ms per frame, then leaves that object out for a moment.)",
            "Fast: smoother first visits, objects, shadows or effects may be missing for a moment. Anything the "
            "game reads back or keeps (photos, snapshots) still waits."};
        const bool env = bgshaders::env_override() != nullptr;
        const bgshaders::Level shown = env ? bgshaders::level() : bgshaders::requested();
        for (int i = 0; i < bgshaders::kLevels; i++) {
            if (i) flow::next(flow::check(names[i]));
            if (radio(names[i], shown == i, !env)) {
                const auto l = bgshaders::Level(i);
                bgshaders::set_level(l);  // applies to the next draw
                hostui::post([l] { hostui::set(bgshaders::kSettingKey, bgshaders::level_value(l)); });
            }
            help(tips[i]);
        }
        if (env) note("WWHD_BG_SHADERS=%s is set for this start and takes precedence.", bgshaders::env_override());
    }
#if defined(WWHD_HAS_VULKAN) && !defined(__ANDROID__)
    if (render::vulkan()) {
        heading("GPU (Vulkan)");
        const bool env = gfxvk::device_from_env();
        if (radio("Automatic", gfxvk::device_setting().empty(), !env))
            post_changed([] { gfxvk::set_device_setting(""); });
        for (size_t i = 0; i < gfxvk::device_inventory.size(); ++i) {
            const auto& gpu = gfxvk::device_inventory[i];
            ImGui::PushID(int(i));
            const auto label = gpu.name + " (" + gpu.type + ")";
            if (radio(label.c_str(), gfxvk::device_setting() == gpu.identity, !env && gpu.usable())) {
                const auto identity = gpu.identity;
                post_changed([identity] { gfxvk::set_device_setting(identity); });
            }
            if (!gpu.usable()) note("%s", gpu.unavailable.c_str());
            ImGui::PopID();
        }
        note("GPU changes apply after a restart. Currently using %s.", gfxvk::active_device.c_str());
#ifndef _WIN32
        if (ImGui::Button("Restart now##gpu")) hostui::post([] { render::restart(); });
#endif
        if (env) note("WWHD_VK_DEVICE=%s takes precedence for this start.", getenv("WWHD_VK_DEVICE"));
        if (!gfxvk::device_fallback.empty()) note("%s", gfxvk::device_fallback.c_str());
    }
#endif
    heading("Presentation (Vulkan)");
#ifdef WWHD_HAS_VULKAN
    {
        const bool vk = render::vulkan(), env = gfxvk::present_mode_from_env();
        static const char* const names[] = {"Vsync (smooth)", "Low latency", "Off (may tear)"};
        static const char* const tips[] = {"FIFO: every frame waits for the display's refresh; no tearing (default)",
                                           "MAILBOX: the newest finished frame is shown at the next refresh; no tearing, less delay",
                                           "IMMEDIATE: frames are shown at once; lowest delay, may tear"};
        // the mode in use: the setting, or vsync when this driver does not offer it
        const int in_use = gfxvk::present_mode_offered(gfxvk::present_mode()) ? gfxvk::present_mode() : gfxvk::kPresentFifo;
        for (int i = 0; i < gfxvk::kPresentModes; i++) {
            if (i) ImGui::SameLine();
            const bool offered = gfxvk::present_mode_offered(i);
            if (radio(names[i], in_use == i, vk && !env && offered)) post_changed([i] { gfxvk::set_present_mode(i); });
            if (vk && !offered) help("not offered by this driver");
            else help(tips[i]);
        }
        if (!vk) note("Used by the Vulkan renderer only (Metal always presents with vsync).");
        else if (env) note("WWHD_VK_PRESENT_MODE=%s is set for this start and takes precedence.", getenv("WWHD_VK_PRESENT_MODE"));
        else {
            std::string missing;
            for (int i = 1; i < gfxvk::kPresentModes; i++)
                if (!gfxvk::present_mode_offered(i)) missing += std::string(missing.empty() ? "" : ", ") + names[i];
            if (!missing.empty()) note("Not offered by this driver: %s.", missing.c_str());
        }
    }
#else
    ImGui::BeginDisabled();
    radio("Vsync (smooth)", true);
    ImGui::EndDisabled();
    note("This build has no Vulkan renderer.");
#endif
    heading("Overlay");
    {
        int mode = int(perf_mode());
        if (combo("Performance overlay", &mode, "Off\0Minimal (one line: fps, frame time)\0Full\0"))
            set_perf_mode(PerfOverlay(mode));
        help("Minimal: one small line in the top-left corner with the frame rate, the frame time and the render "
             "thread's CPU time per frame (R). Full: frame times, averages, CPU and GPU times and a graph. The "
             "Performance overlay shortcut (Shortcuts tab) cycles through Off, Minimal, Full.");
    }
    if (ImGui::Button("Reset performance averages")) { g_average.reset(); perf::reset(); interp::reset_display_hz_seen(); }
    // the render-thread profiler (render_prof.h): its report is the detailed part of the performance report
    if (check("Detailed performance profiling", rprof::requested(), &v, !rprof::env_override())) {
        rprof::set_requested(v);  // applied at the next frame
        hostui::post([v] { hostui::set(rprof::kSettingKey, v ? "1" : "0"); });
    }
    if (rprof::env_override()) note("WWHD_PROFILE=%s is set for this start and takes precedence.", rprof::env_override());
    else help("Adds timings, uploads and draw classes to Copy performance report. Takes effect at once; the first "
              "report is ready a few seconds later. Costs a little speed, so leave it off unless you send a "
              "performance report. Off by default.");
    // the render-thread profiler's latest report (render_prof.h), for performance bug reports
    if (ext::features().clipboard) {
        static double copiedAt = -10;
        if (ImGui::Button("Copy performance report")) {
            std::string report = performance_report();
            hostui::post([report] { hostui::set_clipboard(report); });
            copiedAt = ImGui::GetTime();
        }
        if (ImGui::GetTime() - copiedAt < 2.0) {
            ImGui::SameLine();
            ImGui::TextDisabled("Copied");
        }
        help("Where the renderer spends its time over the last few seconds, as text for a bug report");
    }
#ifdef WWHD_HAS_VULKAN
    heading("Advanced");
    // Vulkan commands recorded and submitted on a worker thread (gfx/vulkan/record_worker.h)
#if defined(WWHD_VK_SMOOTH) && (defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__)))
    // (VR fork: on by default on Windows and desktop Linux, record_worker.h record_worker_default(); the phone and Steam
    // Deck defaults of smooth_defaults.h are on as well where they apply)
    static const bool recordWorkerDefault = true;
#elif defined(WWHD_VK_SMOOTH)
    // (on for phones and the Steam Deck, gfx/vulkan/smooth_defaults.h)
    static const bool recordWorkerDefault = gfxvk::smooth_defaults::record_worker();
#elif defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
    constexpr bool recordWorkerDefault = true;  // gfx/vulkan/record_worker.h record_worker_default()
#else
    constexpr bool recordWorkerDefault = false;
#endif
    static bool recordWorker = [] { std::string value; return hostui::get("vkRecordWorker", value) ? value == "1" : recordWorkerDefault; }();
    if (check("Record graphics on a second thread", recordWorker, &v, !getenv("WWHD_VK_RECORD_WORKER"))) {
        recordWorker = v;
        hostui::post([v] { hostui::set("vkRecordWorker", v ? "1" : "0"); });
    }
#ifdef WWHD_VK_SMOOTH
    help(recordWorkerDefault
         ? "Applies after restarting the game. Hands the graphics work to a second CPU thread, which raises the "
           "frame rate on this device. Uses a little more CPU and battery. On by default here."
         : "Applies after restarting the game. Hands the graphics work to a second CPU thread. This can raise "
           "the frame rate on devices whose CPU holds it back (phones, handhelds). On other computers it can "
           "make frame times less even (more short hitches). Uses a little more CPU and battery. Off by default.");
    // Smooth frame pacing (gfx/vulkan/smooth_defaults.h, display_timing.h): phones and the Steam Deck
    if (gfxvk::smooth_defaults::device()) {
        static bool smoothPacing = [] { std::string value; return !hostui::get("vkSmoothPacing", value) || value != "0"; }();
        if (check("Smooth frame pacing", smoothPacing, &v, !getenv("WWHD_VK_DISPLAY_PACING"))) {
            smoothPacing = v;
            hostui::post([v] { hostui::set("vkSmoothPacing", v ? "1" : "0"); });
        }
        help("Applies after restarting the game. Each frame asks the screen for its own refresh, so frames reach the "
             "screen evenly (fewer short hitches at 60 fps). Shows frames about one refresh later. Needs a display "
             "driver that can time frames (VK_GOOGLE_display_timing); without it nothing changes. On by default.");
    }
#else
    help("Applies after restarting the game. Hands the graphics work to a second CPU thread. This can raise "
         "the frame rate on devices whose CPU holds it back (phones, handhelds). On other computers it can "
         "make frame times less even (more short hitches). Uses a little more CPU and battery. On by default on Windows and Linux.");
#endif
    static bool forceVertexFallback = [] { std::string value; return hostui::get("vkVertexFallback", value) && value == "1"; }();
    if (check("Force RGB vertex fallback", forceVertexFallback, &v, !getenv("WWHD_VK_VERTEX_FALLBACK"))) {
        forceVertexFallback = v;
        hostui::post([v] { hostui::set("vkVertexFallback", v ? "1" : "0"); });
    }
    help("Applies after restarting the game. Splits RGB vertex inputs for driver troubleshooting.");
    // issue #207 driver troubleshooting (gfx/vulkan/vertex_format_policy.h VertexDiagnostics)
    struct Diagnostic { const char* label; const char* key; const char* env; const char* tip; };
    static const Diagnostic diagnostics[] = {
        {"Convert vertices on the CPU", "vkCpuVertices", "WWHD_VK_CPU_VERTICES",
         "Applies after restarting the game. Byte swap and format conversion of the game's vertices run on the "
         "CPU instead of the vertex shader (slower; for driver troubleshooting)."},
        {"Full precision in shaders", "vkFullPrecision", "WWHD_VK_FULL_PRECISION",
         "Applies after restarting the game. Removes reduced-precision hints from every shader (driver troubleshooting)."},
        {"No vertex reuse", "vkNoVertexReuse", "WWHD_VK_NO_VERTEX_REUSE",
         "Applies after restarting the game. Copies and binds every vertex buffer in full for every draw "
         "(slower; for driver troubleshooting)."},
    };
    static bool diagnosticOn[3] = {};
    static bool diagnosticRead = false;
    if (!diagnosticRead) {
        diagnosticRead = true;
        for (int i = 0; i < 3; ++i) { std::string value; diagnosticOn[i] = hostui::get(diagnostics[i].key, value) && value == "1"; }
    }
    static int cpuMode = [] { std::string value; hostui::get("vkCpuVertices", value);
        return value == "1" ? 1 : value == "0" ? 2 : 0; }();
    ImGui::BeginDisabled(getenv("WWHD_VK_CPU_VERTICES") != nullptr);
    if (ImGui::Combo("Convert vertices on the CPU", &cpuMode, "Automatic\0On (all)\0Off\0")) {
        const std::string value = cpuMode == 1 ? "1" : cpuMode == 2 ? "0" : "auto";
        hostui::post([value] { hostui::set("vkCpuVertices", value); });
    }
    ImGui::EndDisabled();
    help("Applies after restarting. Automatic converts only what PowerVR GPUs decode wrongly (32-bit byte-swapped data). On converts every attribute; Off disables it.");
    if (ImGui::TreeNode("Vertex conversion diagnostics")) {
        static int cpuClass = [] { std::string value; hostui::get("vkCpuVertexClasses", value);
            const char* names[] = {"", "none", "swap16", "swap32", "snorm", "scaled", "3comp", "unaligned", "integer", "unorm", "all"};
            for (int i = 0; i < 11; ++i) if (value == names[i]) return i;
            return 0; }();
        ImGui::BeginDisabled(cpuMode != 0 || getenv("WWHD_VK_CPU_VERTICES") || getenv("WWHD_VK_CPU_VERTEX_CLASSES"));
        if (ImGui::Combo("CPU conversion class", &cpuClass,
            "Driver default\0None\0Swap16\0Swap32\0SNORM\0Scaled integers\0Three components\0Unaligned offset\0Integer\0UNORM\0All\0")) {
            const char* names[] = {"", "none", "swap16", "swap32", "snorm", "scaled", "3comp", "unaligned", "integer", "unorm", "all"};
            const std::string value = names[cpuClass];
            hostui::post([value] { hostui::set("vkCpuVertexClasses", value); });
        }
        ImGui::EndDisabled();
        help("For driver testing. Use Automatic above, select one class, then restart. The log records the active classes.");
        ImGui::TreePop();
    }
    for (int i = 1; i < 3; ++i) {
        if (check(diagnostics[i].label, diagnosticOn[i], &v, !getenv(diagnostics[i].env))) {
            diagnosticOn[i] = v;
            const char* key = diagnostics[i].key;
            hostui::post([key, v] { hostui::set(key, v ? "1" : "0"); });
        }
        help(diagnostics[i].tip);
    }
#endif
#ifndef __ANDROID__
    extra_dlls_section();
#endif
    heading("Bug reports");
#ifdef __ANDROID__
    // off at every start: the save files go along only when the player ticks it for this share
    static bool share_saves = false;
    const bool saves = share_saves;
    if (ImGui::Button("Share log")) hostui::post([saves] {
        auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
        auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
        if (!env || !activity) return;
        auto cls = env->GetObjectClass(activity);
        auto method = env->GetMethodID(cls, "shareLogWithSaves", "(Z)V");
        if (method) env->CallVoidMethod(activity, method, jboolean(saves));
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        env->DeleteLocalRef(activity);
    });
    check("Include my save files", share_saves, &share_saves);
    help("Adds your save file (with every name replaced by \"Link\") and your Picto Box photos to the shared log, so a "
         "problem with a save can be reproduced. Off unless you tick it.");
#endif
    // read once at start-up (main.cpp start_log_file); WWHD_LOG_FILE decides when set
    static bool logFile = [] { std::string v;
        return !hostui::get("logFile", v) || v != "0";  // (on by default everywhere: main.cpp start_log_file)
    }();
    if (check("Write a log file", logFile, &v, !getenv("WWHD_LOG_FILE"))) {
        logFile = v;
        hostui::post([v] { hostui::set("logFile", v ? "1" : "0"); });
    }
#ifdef __ANDROID__
    help("Logging is on by default. Share the current and previous run after reproducing a bug. "
         "User paths are removed; each log stops at 64 MiB. Changes apply on the next start.");
#else
    help("On by default. captures/wwhd.log in the game's data folder (the previous run's is kept as "
         "wwhd-previous.log), with your user paths removed; each log stops at 64 MiB. Attach it to a bug report. "
         "Changes apply on the next start.");
#endif
}

// Both previews use the exact same geometry as the host compositor.
static gfx::Box pip_tv_box() {
    float x = 0, y = 0, w = 1, h = 1;
    gfx::main_picture(&x, &y, &w, &h);
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    return {x * ds.x, y * ds.y, w * ds.x, h * ds.y};
}
// Dragging and the D-pad place the picture freely (#221): passing over a preset never catches it.
static void pip_move(gfx::Box tv, float x, float y) {
    gfx::pip_set_position(gfx::pip_place(tv, gfx::g_drc_aspect, gfx::g_pip_size, x, y));
}
// The nine preset targets in the diagram: large enough to see and to hit with a finger.
static float pip_target_radius() { return std::max(7.0f, ImGui::GetFontSize() * 0.5f); }
static void pip_diagram() {
    const gfx::Box screen = pip_tv_box();
    const float w = std::min(320.0f, ImGui::GetContentRegionAvail().x);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const gfx::Box tv{origin.x, origin.y, w, w * screen.h / screen.w};
    ImGui::InvisibleButton("Placement diagram", ImVec2(tv.w, tv.h), ImGuiButtonFlags_EnableNav);
    const bool active = ImGui::IsItemActive(), focused = ImGui::IsItemFocused();
    auto b = gfx::pip_box(tv, gfx::g_drc_aspect, gfx::g_pip_size, gfx::pip_position());
    const float radius = pip_target_radius();
    // A press only becomes a drag once the pointer moves past ImGui's drag threshold. A press that is
    // released without dragging is a click/tap: on a preset target it snaps there, elsewhere outside the
    // picture it moves the picture's centre to that point.
    static ImVec2 offset;
    static bool pointer = false, dragged = false, grabbed = false;
    if (ImGui::IsItemActivated()) {
        pointer = ImGui::GetCurrentContext()->ActiveIdSource == ImGuiInputSource_Mouse;
        dragged = false;
        const ImVec2 m = ImGui::GetIO().MousePos;
        grabbed = m.x >= b.x && m.x <= b.x + b.w && m.y >= b.y && m.y <= b.y + b.h;
        offset = grabbed ? ImVec2(m.x - b.x - b.w / 2, m.y - b.y - b.h / 2) : ImVec2(0, 0);
    }
    if (active && pointer && ImGui::IsMouseDown(0) && ImGui::IsMouseDragging(0))
        dragged = true;
    if (active && pointer && dragged) {
        const auto m = ImGui::GetIO().MousePos;
        pip_move(tv, (m.x - offset.x - tv.x) / tv.w, (m.y - offset.y - tv.y) / tv.h);
    }
    if (ImGui::IsItemDeactivated()) {
        if (pointer && !dragged) {
            const ImVec2 m = ImGui::GetIO().MouseClickedPos[0];
            const int a = gfx::pip_target_at(tv, m.x, m.y, radius * 1.5f);
            if (a >= 0)
                gfx::pip_set_position({a, gfx::g_pip_x, gfx::g_pip_y});
            else if (!grabbed)
                pip_move(tv, (m.x - tv.x) / tv.w, (m.y - tv.y) / tv.h);
        }
        pointer = dragged = false;
        hostui::post([] { hostui::save_pip_position(); });
    }
    if (focused) {
        for (auto key :
             {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadDpadDown,
              ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_UpArrow, ImGuiKey_DownArrow})
            ImGui::SetKeyOwner(key, ImGui::GetItemID(), ImGuiInputFlags_LockThisFrame);
        auto pressed = [](ImGuiKey key) {
            return ImGui::IsKeyPressed(key, ImGuiInputFlags_Repeat, ImGui::GetItemID());
        };
        float dx = 0, dy = 0;
        if (pressed(ImGuiKey_GamepadDpadLeft) || pressed(ImGuiKey_LeftArrow))
            dx = -0.01f;
        if (pressed(ImGuiKey_GamepadDpadRight) || pressed(ImGuiKey_RightArrow))
            dx = 0.01f;
        if (pressed(ImGuiKey_GamepadDpadUp) || pressed(ImGuiKey_UpArrow))
            dy = -0.01f;
        if (pressed(ImGuiKey_GamepadDpadDown) || pressed(ImGuiKey_DownArrow))
            dy = 0.01f;
        if (dx || dy) {
            pip_move(tv, (b.x - tv.x + b.w / 2) / tv.w + dx, (b.y - tv.y + b.h / 2) / tv.h + dy);
            hostui::post([] { hostui::save_pip_position(); });
        }
    }
    b = gfx::pip_box(tv, gfx::g_drc_aspect, gfx::g_pip_size, gfx::pip_position());
    auto *d = ImGui::GetWindowDrawList();
    d->AddRectFilled(origin, ImVec2(tv.x + tv.w, tv.y + tv.h), IM_COL32(18, 28, 36, 255));
    d->AddRect(origin, ImVec2(tv.x + tv.w, tv.y + tv.h),
               focused ? IM_COL32(255, 210, 80, 255) : IM_COL32(180, 190, 200, 255));
    d->AddRectFilled(ImVec2(b.x, b.y), ImVec2(b.x + b.w, b.y + b.h),
                     IM_COL32(75, 180, 220, int(255 * gfx::g_pip_opacity)));
    d->AddRect(ImVec2(b.x, b.y), ImVec2(b.x + b.w, b.y + b.h), IM_COL32(235, 245, 255, 255));
    // Targets on top of the picture, so they stay visible at large sizes; the chosen preset is filled.
    const int anchor = gfx::g_pip_anchor;
    for (int a = 0; a < gfx::kPipCustom; ++a) {
        ImVec2 c;
        gfx::pip_target_centre(tv, a, &c.x, &c.y);
        d->AddCircleFilled(c, radius, a == anchor ? IM_COL32(255, 210, 80, 235) : IM_COL32(18, 28, 36, 170));
        d->AddCircle(c, radius, a == anchor ? IM_COL32(255, 240, 200, 255) : IM_COL32(220, 230, 240, 230), 0,
                     std::max(1.5f, radius * 0.22f));
    }
    note("Drag to place the picture anywhere. Click or tap a circle to snap it to that spot. "
         "Focus the diagram and use the D-pad to move.");
}
static void pip_live_drag() {
    if (!gfx::g_pip_preview)
        return;
    const auto tv = pip_tv_box();
    const auto b = gfx::pip_box(tv, gfx::g_drc_aspect, gfx::g_pip_size, gfx::pip_position());
    ImGui::SetNextWindowPos(ImVec2(b.x, b.y));
    ImGui::SetNextWindowSize(ImVec2(b.w, b.h));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
                       ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing;
    ImGui::Begin("##pip_live_drag", nullptr, flags);
    ImGui::InvisibleButton("##drag", ImVec2(b.w, b.h));
    static ImVec2 offset;
    if (ImGui::IsItemActivated()) {
        const auto m = ImGui::GetIO().MousePos;
        offset = ImVec2(m.x - b.x - b.w / 2, m.y - b.y - b.h / 2);
    }
    if (ImGui::IsItemActive() && ImGui::IsMouseDown(0)) {
        const auto m = ImGui::GetIO().MousePos;
        pip_move(tv, (m.x - offset.x - tv.x) / tv.w, (m.y - offset.y - tv.y) / tv.h);
    }
    if (ImGui::IsItemDeactivated())
        hostui::post([] { hostui::save_pip_position(); });
    ImGui::GetForegroundDrawList(ImGui::GetMainViewport())->AddRect(ImVec2(b.x, b.y), ImVec2(b.x + b.w, b.y + b.h), IM_COL32(255, 220, 90, 255),
                                            0, 1.5f);
    ImGui::End();
    ImGui::PopStyleVar();
}

// One slider per value; the bounds hold for mouse, touch, controller and ImGui's Ctrl+click typing.
static void pip_percent(const char* label, float value, float minimum, float maximum, void (*save)(float)) {
    const int lo = int(std::lround(minimum * 100)), hi = int(std::lround(maximum * 100));
    int percent = std::clamp(int(std::lround(value * 100)), lo, hi);
    if (ImGui::SliderInt(label, &percent, lo, hi, "%d%%", ImGuiSliderFlags_AlwaysClamp))
        hostui::post([percent, save] { save(percent / 100.0f); });
}

// VR (docs/VR_MENU.md): the headset's settings, a tab of their own (shown with VR built in and the Vulkan renderer:
// vr_tab_shown). They were a section of the Graphics tab.
// the choices shown (DLSS is not one: docs/VR_DLSS.md; a saved "dlss" shows and runs as Auto)
#ifdef WWHD_VR
static const vr::upscale::Mode kUpscaleModes[] = {vr::upscale::Mode::Auto, vr::upscale::Mode::Off,
                                                  vr::upscale::Mode::Sgsr1, vr::upscale::Mode::SuperResolution,
                                                  vr::upscale::Mode::Sgsr2, vr::upscale::Mode::Fsr1,
                                                  vr::upscale::Mode::Cas};
static const char* const kUpscalers[] = {"Auto", "Off", "SGSR1 (Snapdragon Game Super Resolution)",
                                         "Quest Super Resolution", "SGSR2 (temporal, Snapdragon)",
                                         "FSR 1 (AMD FidelityFX)", "CAS (contrast adaptive sharpening)"};
static int upscale_index(vr::upscale::Mode m) {
    for (int i = 0; i < int(std::size(kUpscaleModes)); ++i)
        if (kUpscaleModes[i] == m) return i;
    return 0;  // (a saved "dlss": Auto)
}
#endif
void tab_vr() {
    // (2026-12-09, the owner's consolidated F1 > VR list) controls left out of this page, which is also the headset's VR
    // menu (open_vr_settings): their settings keep their values and still apply (settings.ini; headset resolution,
    // foveation, stick dead zone and the handheld's size and holster also in the launcher). true shows them again
    constexpr bool kShowVrAdvanced = false;
#ifdef WWHD_VR
    if (render::g_backend->api == render::Api::Vulkan) {
        heading("VR headset (OpenXR, experimental)");
        if (g_scroll_to_vr.exchange(false)) {  // (opened from VR: here, the controller on the first option)
            ImGui::SetScrollHereY(0.0f);
            ImGui::SetKeyboardFocusHere();
        }
        const std::string status = vr::status();
        if (vr::active()) note("VR is running.");
        else if (!status.empty()) note("%s", status.c_str());
        vr::Config c = vr::config();
        bool changed = false;
        // the first options (asked for, 2026-10-30): the refresh rate, the frame rate, Link's body, bloom, screen blur
        // the refresh rate (one of five) and, from it, the frame-rate choices (vr_config.h frame_rate_choices: Unlocked,
        // capped at the rate, at half of it, Auto). A new rate keeps the frame rate's meaning, its cap follows
        const int hz = int(c.refreshRate);
        if (ImGui::BeginCombo("Headset refresh rate", vr::refresh_rate_name(hz).c_str())) {
            for (int r : vr::kRefreshRates)
                if (ImGui::Selectable(vr::refresh_rate_name(r).c_str(), r == hz)) {
                    vr::choose_refresh_rate(c, r);
                    changed = true;
                }
            ImGui::EndCombo();
        }
        help("Asked of the headset where the runtime lets the game choose (Quest, Android XR; XR_FB_display_refresh_rate), at "
             "the start and when changed here. SteamVR does not: set the rate in SteamVR's video settings. The frame-rate "
             "caps below are named after this rate.");
        // what the headset runs now and what is drawn, when it is not what was chosen (the runtime's answer)
        if (const int now = interp::vr_display_hz()) {
            const int drawn = interp::output_fps();
            if (now != hz)
                ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1), "The headset runs at %d Hz (%d Hz chosen): %d fps drawn", now, hz, drawn);
            else
                ImGui::TextDisabled("The headset runs at %d Hz: %d fps drawn", now, drawn);
        }
        const auto choices = vr::frame_rate_choices(int(c.refreshRate));
        if (ImGui::BeginCombo("VR frame rate", vr::frame_rate_name(c.frameRate, int(c.refreshRate)).c_str())) {
            for (const auto& r : choices)
                if (ImGui::Selectable(r.name.c_str(), r.rate == c.frameRate)) {
                    c.frameRate = r.rate;
                    changed = true;
                }
            ImGui::EndCombo();
        }
        help("Capped: at the refresh rate (90 fps at 90 Hz) or at half of it (45 fps at 90 Hz), each frame shown for one or "
             "two refreshes, evenly (36 fps on a 72 Hz headset too). 72 and 80 fps: on a streamed headset with Streaming "
             "optimal (below), else drawn at 60, as the line above says. Unlocked: as many frames as the headset shows evenly and this computer "
             "draws. Auto Mode: capped at the refresh rate while its frames fit, else at half, trying the full rate again "
             "now and then. The game itself runs at 30 steps a second in every mode; changes apply at once.");
        changed |= ImGui::Checkbox("Automatic streaming settings", &c.streamingAuto);
        help("On: a headset known to be streamed to this computer (a Quest or Pico, Virtual Desktop, ALVR) gets Streaming "
         "optimal when the game starts, and on Virtual Desktop's own runtime (VDXR) Depth for Virtual Desktop too. "
         "Changing either of the two below turns this off, and your choice is kept. No effect on a wired headset.");
        {
            // (as in effect: with Automatic on, what it turned on; changed by hand, both as shown)
            bool optimal = vr::streaming_optimal(c);
            bool depth = c.vdxrDepth || vr::vdxr_depth(c);
            bool chosen = ImGui::Checkbox("Streaming optimal", &optimal);
            ImGui::BeginDisabled(!optimal);
            chosen |= ImGui::Checkbox("Depth for Virtual Desktop", &depth);
            ImGui::EndDisabled();
            if (chosen) {
                vr::choose_streaming(c, optimal, depth);
                changed = true;
            }
        }
        help("With Streaming optimal, on Virtual Desktop's own runtime (VDXR): each eye's depth is sent, so Virtual "
             "Desktop's frame smoothing and reprojection follow head movement and depth when a frame is late or "
             "the network stalls. Not sent while text, menus, the GamePad screen or the item wheel show. "
             "Applies at the next start.");
        help("For headsets streamed over Wi-Fi or a cable (Virtual Desktop, Air Link, Steam Link, ALVR). At 72 or 80 Hz "
                 "the game draws 72 or 80 fps, a frame on every refresh, instead of 60 (a frame missing every sixth refresh, "
                 "which the stream shows as lag). At 90 and 120 Hz nothing changes (90 and 120 fps already fit). No effect on "
                 "a wired headset. Auto Mode then holds its rate steadier (judged over 6 s, half the rate below 85 %); off, every "
             "frame-rate mode keeps the wired headset's rules. Detect Headset sets it.");
        {
            // VR upscaling (docs/VR_UPSCALING.md): the eye pictures into the headset's images
            int u = upscale_index(c.upscaler);
            if (ImGui::Combo("VR upscaling", &u, kUpscalers, int(std::size(kUpscalers)))) {
                c.upscaler = kUpscaleModes[u];
                changed = true;
            }
            help("How each eye's picture is scaled up to the headset's resolution. Off by default on PC VR (Windows, Linux), Auto on standalone headsets. Auto picks the best this device "
                 "offers: CAS on a standalone headset (Quest, Steam Frame: the game's own sharpening, once a frame), else SGSR1 "
                 "where the picture is upscaled (the Steam Frame, a PC). Never two at once (each sharpens). Choices a "
                 "device does not offer fall back to the plain scaling; the line below says what is in use. SGSR2 (by choice only): Qualcomm's temporal "
                 "upscaler, using the game's motion vectors and the previous frames for more detail and steadier edges; "
                 "it costs more (the game draws its motion vectors) and fast motion can leave trails. It needs the "
                 "motion vectors started with the game: a change to it applies at the next start.");
            ImGui::TextDisabled("In use: %s", vr::upscale::status().c_str());
            if (c.upscaler == vr::upscale::Mode::Sgsr1 || c.upscaler == vr::upscale::Mode::Auto) {
                changed |= ImGui::SliderFloat("SGSR1 sharpness", &c.upscaleSharpness, 1.0f, 2.0f, "%.2f");
                help("SGSR1's edge sharpening: 1 soft, 2 Qualcomm's default.");
            }
            if (c.upscaler == vr::upscale::Mode::Cas || c.upscaler == vr::upscale::Mode::Auto) {
                changed |= ImGui::SliderFloat("CAS sharpness", &c.casSharpness, 0.0f, 1.0f, "%.2f");
                changed |= ImGui::Checkbox("Edge smoothing (FXAA)", &c.casFxaa);
                help("Smooths stair-stepped edges before CAS sharpens (not across the edges it smoothed). About 0.5-1 ms "
                     "of the GPU a frame; on by default on a Quest. Applies at once.");
                help("CAS (contrast adaptive sharpening; Auto on a Quest): 0 soft, 1 strongest, 0.5 the default. "
                     "Drawn once a frame, cheaper than Quest Super Resolution at every refresh.");
            }
            if (c.upscaler == vr::upscale::Mode::Fsr1) {
                changed |= ImGui::SliderFloat("FSR 1 sharpening (stops softer)", &c.fsrSharpness, 0.0f, 2.0f, "%.2f");
                help("FSR 1 (AMD FidelityFX Super Resolution 1, by choice only): EASU upscaling then RCAS sharpening; "
                     "upscaling only, no frame generation. 0 is the sharpest; each stop halves the sharpening (AMD's "
                     "samples use 0.2).");
            }
        }
        {
            // VR dynamic resolution (docs/VR_DYNAMIC_RESOLUTION.md, vr/vr_dynres.h): applies at once
            static const char* const kDynres[] = {"Off", "Quality (0.875x to 1x)", "Balanced (0.75x to 1x)",
                                                  "Performance (0.625x to 1x)", "Custom"};
            int d = int(c.dynamicResolution);
            if (ImGui::Combo("VR dynamic resolution", &d, kDynres, 5)) {
                c.dynamicResolution = vr::dynres_vr::Mode(d);
                changed = true;
            }
            help("While the GPU holds the headset's frame rate back, each eye is drawn at a lower resolution (of the "
                 "internal resolution, in steps of 1/8), and higher again once there is room; measured on the GPU, so a "
                 "frame rate held back by the CPU keeps the resolution. Quality goes down least and waits longest before "
                 "going back up; Performance goes lowest. On a Quest or Steam Frame - Lepton only with multiview off. Applies at "
                 "once.");
            if (c.dynamicResolution == vr::dynres_vr::Mode::Custom) {
                if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
                changed |= ImGui::SliderFloat("Lowest scale", &c.dynresMin, 0.5f, 1.0f, "%.3fx");
                changed |= ImGui::SliderFloat("Highest scale", &c.dynresMax, 0.5f, 1.0f, "%.3fx");
                if (c.dynresMin > c.dynresMax) c.dynresMin = c.dynresMax;
                changed |= ImGui::SliderFloat("GPU target", &c.dynresGpuTarget, 50.0f, 98.0f, "%.0f%% busy");
                }
                changed |= ImGui::SliderFloat("Settle time", &c.dynresSettle, 0.5f, 32.0f, "%.1f s");
                help("The wait after a step down before a step up, doubled (up to 32 s) when the resolution swings.");
            }
            if (const char* why = vr::dynres_vr::status_why().load(std::memory_order_relaxed))
                ImGui::TextDisabled("Now: %s%s%s", why, vr::dynres_vr::status_on().load(std::memory_order_relaxed) ? "; " : "",
                                    vr::dynres_vr::status_on().load(std::memory_order_relaxed) ? dynres::status().c_str() : "");
            else ImGui::TextDisabled("Now: not in VR");
        }
        // (vr.eyeCrop, "Eye field of view fix", is no longer offered: each eye is drawn with its own projection, so
        // there is no wider picture to crop; the key is still read from settings files. docs/VR_MENU.md)
        {
            // VR frame synthesis (docs/VR_FRAME_SYNTHESIS.md)
            static const char* const kSynthesis[] = {"Auto", "Off", "On"};
            int f = int(c.frameSynthesis);
            if (ImGui::Combo("VR frame synthesis", &f, kSynthesis, 3)) {
                c.frameSynthesis = vr::framesynth::Mode(f);
                changed = true;
            }
            help("Off by default on PC VR (Windows, Linux), Auto on standalone headsets. The headset makes every other frame itself from the game's motion vectors and depth, while the game "
                 "draws at half the refresh rate (45 fps at 90 Hz): Meta's Application SpaceWarp on a Quest, SteamVR's "
                 "frame synthesis on the Steam Frame. Auto: on standalone headsets that offer it; elsewhere the game "
                 "sends its depth so the headset reprojects head movement better. Not as sharp in motion as real "
                 "frames (fast turns, transparent effects); the game also renders motion vectors, which costs time. "
                 "Applies at the next start.");
            ImGui::TextDisabled("Now: %s", vr::framesynth::status().c_str());
        }
        {
            // (2026-12-16, the owner) one dropdown: Body off, Toon Link VRIK, Real VRIK (vr::body_mode)
            int mode = int(vr::body_mode(c));
            if (ImGui::Combo("Body", &mode, "Body off\0Toon Link VRIK\0Real VRIK\0")) {
                vr::set_body_mode(c, vr::BodyMode(mode));
                changed = true;
            }
        }
        help("Body off: only Link's hands and what they hold are drawn, free at your controllers, your view at the height's "
             "eyes (below). Toon Link VRIK: Link's own body, "
             "following yours (his legs, chest and head as yours face; his arms on his shoulders, his hands at your "
             "controllers), your view at his eyes (about 1 m up). Real VRIK: a body with a person's proportions, your view "
             "at its eyes, in his world at its normal scale; it works the same at every height. Crawling, swimming and "
             "climbing still put the view at his eyes. Recentre after changing it.");
        if (vr::body_mode(c) != vr::BodyMode::ToonLink) {
            // (2026-12-16, the owner) the height, with Body off as with Real VRIK: True Height (yours, measured) or
            // Manual (from Link's own 1.22 m)
            int h = c.trueHeight ? 0 : 1;
            if (ImGui::Combo("Height", &h, "True Height\0Manual\0")) {
                c.trueHeight = h == 0;
                changed = true;
            }
            help("True Height: your actual height, measured in the game when you hold both arms straight out to your sides "
                 "for a moment (asked for until it is; again any time to measure again), kept, so sitting, standing and "
                 "recentring never change it. Manual: the height set below, from Link's own 1.22 m. Your view is at that "
                 "height's eyes; with Real VRIK its body is that height too.");
            if (c.trueHeight) {
                if (c.bodyStature > 0) ImGui::TextDisabled("Your height: %.2f m, measured", double(c.bodyStature));
                else ImGui::TextDisabled("Your height: not measured yet (an average adult's, %.2f m, until then)",
                                         double(vr::kAverageStatureMetres));
            } else {
                changed |= ImGui::SliderFloat("Manual height", &c.bodyHeight, vr::kBodyHeightMin, vr::kBodyHeightMax, "%.2f m",
                                              ImGuiSliderFlags_AlwaysClamp);
                help("The height without True Height: your eye height, and with Real VRIK its body's size and proportions, "
                     "come from it (1.22 m is Link's own height). Real VRIK's arms are still yours, measured when you hold "
                     "both arms straight out to your sides for a moment.");
                if (vr::body_mode(c) == vr::BodyMode::Real) {
                    if (c.bodyStature > 0)
                        ImGui::TextDisabled("Your arms: %.2f m shoulder to wrist, measured", double(vr::kShoulderToWristShare * c.bodyStature));
                    else ImGui::TextDisabled("Your arms: not measured yet (an average adult's, %.2f m, until then)",
                                             double(vr::kShoulderToWristShare * vr::kAverageStatureMetres));
                }
            }
        }
        if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
        changed |= ImGui::Checkbox("Shadows on Link", &c.shadowsOnLink);
        help("Off (the default for now): no shadows are drawn on Link, his hands and what they hold (his own shadow on the "
             "ground stays). On: shadows fall on him, but distant shadows can wrongly land on him with the hands layer. "
             "Applies at once.");
        changed |= ImGui::Checkbox("Free shield rotation", &c.shieldFreeRotation);
        help("On (the default): the shield turns with your hand, rolling and twisting with the wrist. Off: it stays "
             "upright, flush with the body, and only turns to where the controller points.");
        }
        // (shown again: the owner, 2026-12-12; hidden with the rest on 2026-12-09)
        {
            bool look = c.moveDirection == vr::MoveDirection::Head;
            if (ImGui::Checkbox("Move where you look", &look)) {
                c.moveDirection = look ? vr::MoveDirection::Head : vr::MoveDirection::LeftHand;
                changed = true;
            }
            help("On (the default): pushing the left stick forward walks Link the way your head faces. Off: he walks the "
                 "way the left controller points, so you can look around while you walk.");
        }
        // (below Hide Link's arms since 2026-11-10, asked for: "move the settings turn view with spin attack below hide
        // links arms")
        changed |= ImGui::Checkbox("Turn the view in spin attacks", &c.spinCamera);
        help("First person: the view turns round with Link during the spin attack and the Hurricane Spin. Off keeps the "
             "view still while he spins.");
        changed |= ImGui::SliderFloat("Spin speed", &c.spinSpeed, 0.5f, 1.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        help("The spin attack and the Hurricane Spin slowed together with the view's turn: their animation and Link's "
             "turn stay in step. 1.00x is the game's own speed.");
        {
            bool noBloom = !c.bloom, noBlur = !c.screenBlur;
            if (ImGui::Checkbox("Disable bloom", &noBloom)) {
                c.bloom = !noBloom;
                changed = true;
            }
            help("The glow around bright light, in the headset only (the desktop keeps Graphics > Bloom strength).");
            bool noHaze = !c.heatHaze;
            if (ImGui::Checkbox("Disable heat haze", &noHaze)) {
                c.heatHaze = !noHaze;
                changed = true;
            }
            help("The shimmer over lava and hot ground (Dragon Roost, lava rooms): in the headset it wobbles with your head, "
                 "and drawing it costs frames there.");
            if (ImGui::Checkbox("Disable screen blur", &noBlur)) {
                c.screenBlur = !noBlur;
                changed = true;
            }
            help("The game's motion blur (the Swift Sail, some attacks and bosses): the last frame laid over the new one, "
                 "zoomed. In the headset it follows the world as your head turns; some find its zoom uncomfortable.");
            bool noDof = !c.depthOfField;
            if (ImGui::Checkbox("Disable depth of field", &noDof)) {
                c.depthOfField = !noDof;
                changed = true;
            }
            help("The game's blur of distant (and very near) scenery. The headset's stereo already shows how far things "
                 "are, and the blur stays where the game focuses, not where you look; off, the distance is sharp and it "
                 "costs less GPU time. Only the blur: Hyrule's grey and the telescope's edge are kept.");
            bool noAo = !c.ambientOcclusion;
            if (ImGui::Checkbox("Disable ambient occlusion", &noAo)) {
                c.ambientOcclusion = !noAo;
                changed = true;
            }
            help("The soft dark shading under characters and objects and in corners. Off, its pass is skipped (less GPU "
                 "time for each eye) and the picture looks flatter; the sun's shadows stay. Applies at once.");
            bool noFlare = !c.lensFlare;
            if (ImGui::Checkbox("Disable lens flare", &noFlare)) {
                c.lensFlare = !noFlare;
                changed = true;
            }
            help("The sun's rays, rings and glow laid over the picture when you look near the sun. The sun itself stays. "
                 "Off by default on a Quest. Applies at once.");
            bool noShadows = !c.sunShadows;
            if (ImGui::Checkbox("Disable shadow map", &noShadows)) {
                c.sunShadows = !noShadows;
                changed = true;
            }
            help("The sun's shadows: Link, characters, trees, grass and objects casting shadows on the ground and on each "
                 "other. The game draws them from the sun's view every frame, three times over (near, middle and far), "
                 "which costs a lot of CPU on a Quest. Off, nothing casts a sun shadow and everything is lit. Off by "
                 "default on a Quest 3 and Quest 3S. Applies at once.");
            int distance = int(c.drawDistance * 100.0f + 0.5f);
            if (ImGui::SliderInt("Draw distance", &distance, 40, 100, "%d%%")) {
                c.drawDistance = distance / 100.0f;
                changed = true;
            }
            help("How far away things are drawn, as a share of the game's own distance: characters, scenery, grass and "
                 "trees farther than that are not drawn (less GPU time). 70% by default on a Quest. Applies at once.");
        }
        changed |= ImGui::Checkbox("Start in VR", &c.enabled);
        help("Takes effect at the next start (--vr / --no-vr choose for one start). Needs an OpenXR runtime\n"
             "(SteamVR, Monado, WMR, Quest Link...) with the headset awake. docs/VR_CONTROLS.md lists the controls.");
        if (vr::active()) {
            if (ImGui::Button("Recentre")) post_changed([] { vr::game::request_recenter(); });
            help("Also: hold both thumbstick clicks for a moment.");
        }
        heading("Turning and movement");
        if (radio("Snap turn", c.turn == vr::Turn::Snap)) { c.turn = vr::Turn::Snap; changed = true; }
        ImGui::SameLine();
        if (radio("Smooth turn", c.turn == vr::Turn::Smooth)) { c.turn = vr::Turn::Smooth; changed = true; }
        if (c.turn == vr::Turn::Snap)
            changed |= ImGui::SliderFloat("Snap angle", &c.snapDegrees, 10, 90, "%.0f degrees", ImGuiSliderFlags_AlwaysClamp);
        else
            changed |= ImGui::SliderFloat("Turn speed", &c.smoothDegreesPerSecond, 20, 360, "%.0f degrees/s", ImGuiSliderFlags_AlwaysClamp);
        if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
        changed |= ImGui::Checkbox("Smooth Camera while Turning", &c.turnSmoothing);
        help("On (the default): while the view turns at 30 or 45 fps, the headset's refreshes between the game's frames show "
             "the last one turned on, so stick turns are as smooth as head turns. Off: the view's turn steps at the frame rate. "
             "Virtual Desktop: set its Synchronous Spacewarp off (not automatic), or it can replace these frames with its own, "
             "which don't follow the stick.");
        changed |= ImGui::Checkbox("Steady hands while turning", &c.handsLayer);
        help("On (the default): with Smooth Camera while Turning, Link's hands, sword, shield and what he holds are sent to the "
             "headset as a layer of their own, so they stay steady while the world turns. Only at 30 and 45 fps; nothing "
             "runs at a real 90. Off: his hands turn with the world. Applies at once.");
        changed |= ImGui::SliderFloat("Body turns after", &c.bodyFollowDegrees, 10, 90, "%.0f degrees", ImGuiSliderFlags_AlwaysClamp);
        help("Standing still in first person, Link turns to face where you look once your head turns this far from his body.");
        }
        changed |= ImGui::SliderFloat("Movement speed", &c.moveSpeed, 0.2f, 1, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        help("The left stick scaled before the game reads it: lower walks more slowly.");
        changed |= ImGui::Checkbox("Left-handed (sword in the left hand)", &c.leftHanded);
        heading("View");
        changed |= ImGui::SliderFloat("Height offset", &c.heightOffset, -1, 1, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("View forward / back", &c.eyeForward, -0.3f, 0.3f, "%+.2f m", ImGuiSliderFlags_AlwaysClamp);
        help("First person: the view in front of (+) or behind (-) Link's eyes. 0 is his eyes.");
        changed |= ImGui::SliderFloat("Lean limit", &c.maxHeadOffset, 0.05f, 2, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
        help("How far your head may lean or walk away from Link before the view is held back.");
        changed |= ImGui::Checkbox("Body follows your head", &c.roomScale);
        help("First person: leaning or walking in your play space moves Link with you, so his body stays under the view.\n"
             "Only while he stands or walks on the ground; not while crawling, climbing, swimming or in events.\n"
             "Off (seated play), turning your head still turns his body with it.");
        changed |= ImGui::Checkbox("Start in third person", &c.startThirdPerson);
        changed |= ImGui::SliderFloat("HUD position", &c.hudInset, 0.15f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("HUD size", &c.hudSize, 0.2f, 1.5f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        help("The game's hearts (third person), buttons and rupees this share of the way from the view's centre to its edges\n"
             "(1 = the picture's edges, outside what most lenses show).");
        changed |= ImGui::Checkbox("World sized to Link (your arms as long as his)", &c.matchLinkBody);
        {
            // the scale in use; moving the slider sets it directly (the match goes off)
            float scale = c.matchLinkBody ? vr::world_scale() : c.unitsPerMetre;
            if (ImGui::SliderFloat("World scale", &scale, 40, 250, "%.0f units per metre", ImGuiSliderFlags_AlwaysClamp)) {
                c.unitsPerMetre = scale;
                c.matchLinkBody = false;
                changed = true;
            }
        }
        help("Game units per real metre. Lower: the world looks bigger around you. With the world sized to Link it\n"
             "follows your arm length; moving the slider sets it directly.");
        heading("Sword and items");
        if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
        changed |= ImGui::SliderFloat("Swing speed for Link's yell", &c.swordVoiceSpeed, 0.0f, 20.0f, "%.1f m/s", ImGuiSliderFlags_AlwaysClamp);
        help("How hard a sword swing must be before Link yells (the blade's speed, three quarters of the way to its tip).\n"
             "Swings still cut from the swing speed; only the yell waits for a hard one. 0: he yells on every real swing.");
        changed |= ImGui::SliderFloat("Hand speed to start a swing", &c.swingStartSpeed, 0.5f, 10, "%.1f m/s", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Hand speed that ends it", &c.swingEndSpeed, 0.2f, 8, "%.1f m/s", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Side slice: hand travel", &c.swingAcrossDistance, 0.05f, 0.6f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Down swing: hand travel", &c.swingDownDistance, 0.05f, 0.6f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Thrust: hand travel", &c.swingThrustDistance, 0.05f, 0.6f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
        help("Link attacks once a swing carries your hand this far across or down. Lower is more sensitive.");
        changed |= ImGui::SliderFloat("Swing: fast for at least", &c.swingMinTime, 0, 0.3f, "%.2f s", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Pause between swings", &c.swingCooldown, 0, 1.5f, "%.2f s", ImGuiSliderFlags_AlwaysClamp);
        help("A swing counts after the hand stays fast this long (no flicks); the next may start after the pause.");
        changed |= ImGui::SliderFloat("Sword tilt", &c.gripPitchDegrees, -90, 90, "%.0f degrees", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Sword wrist straight", &c.swordWristStraight, 0, 1, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        help("1: the sword hand's wrist in line with the forearm (the sword turns with the hand); 0: as the controller holds it.");
        changed |= ImGui::SliderFloat("Blade length", &c.bladeLength, 0.3f, 1.5f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
        help("Root to tip of the drawn sword, for the physical sword's hits along the blade.");
        changed |= ImGui::SliderFloat("Skull Hammer roll", &c.hammerRollDegrees, -180, 180, "%.0f degrees", ImGuiSliderFlags_AlwaysClamp);
        help("The hammer turned about its handle. 180 (the default): its flat end faces down; 0: its face points away from the top of the controller.");
        changed |= ImGui::SliderFloat("Hit vibration", &c.hapticStrength, 0, 1, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::Checkbox("Sword follows the controller", &c.trackedSword);
        }
        changed |= ImGui::Checkbox("Physical sword", &c.physicalSword);
        help("While your sword hand swings, the blade hits along its path without Link's attack animation.");
        if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
        changed |= ImGui::SliderFloat("Swing counts from", &c.physicalSwordSpeed, 2, 15, "%.1f m/s", ImGuiSliderFlags_AlwaysClamp);
        help("How fast the blade (near its tip) must move for a swing to count and hit. Lower: gentler swings hit; higher: small wrist flicks don't.");
        }
        changed |= ImGui::Checkbox("Upward swings", &c.swordUpwardSwings);
        help("Swings from down to up cut when fast with the blade's edge leading; slower, or with the flat leading, they don't cut (the blade still pushes). Off: upward swings never cut.");
        if (c.swordUpwardSwings) {
            changed |= ImGui::SliderFloat("Upward swing cuts from", &c.swordUpwardHitSpeed, 2, 15, "%.1f m/s", ImGuiSliderFlags_AlwaysClamp);
            help("How fast an upward swing must be (the blade near its tip) to cut, with the edge leading.");
            if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
            changed |= ImGui::SliderFloat("Edge leads within", &c.swordEdgeDegrees, 10, 80, "%.0f degrees", ImGuiSliderFlags_AlwaysClamp);
            help("How far the blade may be turned from edge-on to the swing and still count as the edge (0: the edge straight into the swing; 90: the flat facing it).");
            }
        }
        changed |= ImGui::Checkbox("Hands push", &c.handPush);
        help("Link's hands are solid like the blade: pressed or swung into an enemy or a pot they push it with the same physics and settings below, and pressed into a push block's face they push it the game's way. The sword's hand while it holds the sword is the blade's.");
        changed |= ImGui::Checkbox("Blade pushes", &c.swordPush);
        help("The blade is solid: held, pressed, dragged or swung into an enemy, it pushes, turns and unbalances it, whether the swing hits or not, and the blade drawn stops at the body. Heavy enemies resist; the immovable don't move. Each enemy kind can be tuned in vr_enemy_physics.ini.");
        if (c.swordPush || c.handPush) {
            changed |= ImGui::SliderFloat("Push strength", &c.swordPushStrength, 0, 100, "%.1f", ImGuiSliderFlags_AlwaysClamp);
            help("How strong you are in the push (0: no push, 100 the most and the default; ctrl+click to type a value): your press's force and your swing's weight. Enemies keep the game's own weights: light ones follow the blade, heavier ones resist and the blade sinks in, the heaviest hold against a press below about 60.");
            if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
            changed |= ImGui::SliderFloat("Push vibration", &c.swordPushHaptic, 0, 1, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            help("A light vibration in the sword hand while the blade pushes an enemy, a little stronger with a harder push (0: off).");
            changed |= ImGui::SliderFloat("Push softness", &c.swordPushSoftness, 0, 0.9f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            help("How far the blade sinks in before the enemy follows it (0: each kind's own, 0.9: very soft).");
            }
            changed |= ImGui::SliderFloat("Push slide (ground friction)", &c.swordPushSlide, 0.5f, 15, "%.1f", ImGuiSliderFlags_AlwaysClamp);
            help("How quickly a pushed enemy stops sliding on the ground. Higher: shorter slides, and a harder press is needed to start it moving.");
            if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
            changed |= ImGui::SliderFloat("Swing impact", &c.swordPushImpact, 0.2f, 5, "%.1f", ImGuiSliderFlags_AlwaysClamp);
            help("How heavy your sword arm is in a swing (times a light enemy): how hard a swing that strikes an enemy shoves it.");
            changed |= ImGui::SliderFloat("Upward swing lift", &c.swordPushLift, 0, 2, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            help("How much an upward swing lifts a grounded enemy (0: never). It always comes back down onto the floor.");
            changed |= ImGui::SliderFloat("Pressed blade cuts from", &c.swordPressCutSpeed, 2, 15, "%.1f m/s", ImGuiSliderFlags_AlwaysClamp);
            help("With the blade pressed into an enemy, a swing cuts only this fast; slower, it keeps pushing.");
            changed |= ImGui::Checkbox("Show blade contacts", &c.swordPushDebug);
            help("Debug: at the blade's deepest contact, the force applied on the blue beam (longer: stronger; bright: the enemy moved) and the blade's velocity against the enemy on the red one; every contact's numbers as [vr push debug] lines in the log.");
            }
        }
        if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
        heading("Held items: positions in the controller (metres: +x right, +y up, +z towards you)");
        changed |= ImGui::SliderFloat3("Sword grip", &c.gripOffsetX, -0.3f, 0.3f, "%+.3f", ImGuiSliderFlags_AlwaysClamp);
        help("Where the blade's root sits in the sword hand.");
        changed |= ImGui::SliderFloat3("Picked-up weapon (stick, ...)", &c.stickOffsetX, -0.3f, 0.3f, "%+.3f", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat3("Sword in the hand", &c.swordOffsetX, -0.3f, 0.3f, "%+.3f", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat3("Shield", &c.shieldOffsetX, -0.4f, 0.4f, "%+.3f", ImGuiSliderFlags_AlwaysClamp);
        help("Moved from where the game puts them. The shield: in its own frame (+z towards you from its face). The sword in the hand, the picked-up weapon and the shield: right-handed play, where they were set.");
        }
        heading("Items, arms and hands");
        changed |= ImGui::Checkbox("Item wheel", &c.itemWheel);
        {
            const char* wheelButtons[] = {"X", "Y", "R"};
            int wb = int(c.itemWheelButton);
            if (ImGui::Combo("Item wheel puts items on", &wb, wheelButtons, 3)) {
                c.itemWheelButton = vr::WheelButton(wb);
                changed = true;
            }
        }
        changed |= ImGui::Checkbox("Choose items by hand", &c.itemWheelHand);
        if (c.itemWheelHand) {
            float d = c.itemWheelDistance;
            if (ImGui::SliderFloat("Item wheel distance", &d, 0.25f, 0.8f, "%.2f m", ImGuiSliderFlags_AlwaysClamp)) {
                c.itemWheelDistance = d;
                changed = true;
            }
        }
        help(c.itemWheelHand
                 ? "Hold the sword hand's trigger (with nothing in Link's hands), or reach over the shield hand's shoulder and hold its grip: the wheel opens in front of you. Move that hand onto an item and let go of the trigger or grip to equip it. Let go in the middle to cancel. Right stick up / down: the bags."
                 : "Hold the sword hand's trigger, or reach over the shield hand's shoulder and hold its grip, choose with the right stick, then let go of the trigger, or pull the arm forward, to take the item out. Letting go of the grip at the shoulder cancels.");
        changed |= ImGui::Checkbox("Look around in cutscenes", &c.cutsceneFollow);
        if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
        changed |= ImGui::Checkbox("Show Link's head in first person", &c.showBody);
        }
        changed |= ImGui::Checkbox("Link's arms follow the controllers", &c.armIK);
        changed |= ImGui::Checkbox("Detached Arms", &c.detachedArms);
        help("Allows VR arms and hands to move more freely by reducing constraints imposed by the player body model: the hands reach where the controllers are, the wrists turn as far as yours.");
        changed |= ImGui::Checkbox("Aiming laser", &c.aimLaser);
        help("A red line from the bow, hookshot, boomerang or grappling hook in the sword hand to where it aims; a bright dot where the game takes the target. They aim where that controller points.");
        if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
        changed |= ImGui::Checkbox("GamePad window on the desktop too", &c.desktopGamePad);
        }
        changed |= ImGui::SliderFloat("Your arm length", &c.realArmLength, 0.3f, 1.0f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
        help("Shoulder to the middle of your fist, arm straight. With the world sized to Link it sets the world scale.");
        if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
        changed |= ImGui::SliderFloat("Stick dead zone", &c.stickDeadZone, 0, 0.6f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        }
        heading("Wind Waker");
        changed |= ImGui::Checkbox("Start the song by itself", &c.batonAutoStart);
        help("First person: 1.5 s after you raise the Wind Waker, change the beat or finish a measure, the song starts as if you had played its first note. Off: it starts with your first note.");
        changed |= ImGui::Checkbox("Conduct with your hands too", &c.batonHands);
        if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
        changed |= ImGui::SliderFloat("Hand reach", &c.batonHandReach, 0.05f, 0.4f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
        }
        changed |= ImGui::SliderFloat("Song screen size", &c.batonUiSize, 0.3f, 1.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        help("While you play a song: the bar of notes and the song's message at this share of their size, as if farther away.");
        help("The wand's hand (the sword hand) plays the notes with 8 cm strokes up, down, left or right (its trigger holds the middle note); the other hand sets the beat by where it is across your body: out, middle or in, three bands each twice the reach wide.");
        heading("Cyclos Hands");
        changed |= ImGui::Checkbox("Cyclos Hands in the Free Roam Camera", &c.godHands);
        help("On the boat's Free Roam Camera: two translucent hands of your own, copied from Link's, follow your controllers as a layer over the world. They aren't Link's and never move with the camera. They're off when you enter the Free Roam Camera: press both grips together to turn them on (Link appears with them), and again to turn them off (Link is hidden).");
        changed |= ImGui::SliderFloat("Cyclos Hands opacity", &c.godHandsOpacity, 0.15f, 0.9f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Cyclos Hands size", &c.godHandsScale, 0.6f, 2.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Cyclos Hands grab distance, left", &c.godHandsReachLeft, 2.0f, 60.0f, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Cyclos Hands grab distance, right", &c.godHandsReachRight, 2.0f, 60.0f, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Link held under the palm", &c.godHandsHoldDrop, 0.0f, 150.0f, "%.0f units", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Link held out from the hand", &c.godHandsHoldOut, 0.0f, 400.0f, "%.0f units", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Cyclos Hands throw strength", &c.godHandsThrowScale, 0.2f, 2.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        help("How far along its palm's glowing ray each Cyclos Hand can grab Link, the boat or a thing. The hands stay at your controllers.");
        changed |= ImGui::SliderFloat("Cyclos Hands pointing angle", &c.godHandsRayPitch, 0.0f, 60.0f, "%.0f deg down", ImGuiSliderFlags_AlwaysClamp);
        help("Where a Cyclos Hand points to select Link, the boat or a thing: tilted down from the line through your fist. "
             "Raise it if you have to tip your hand down to select; lower it if you have to tip it up. 60 is where the "
             "controller itself points on PS VR2.");
        changed |= ImGui::SliderFloat("Selection forgiveness", &c.godHandsTargetTolerance, 0.0f, 10.0f, "%.1f deg", ImGuiSliderFlags_AlwaysClamp);
        help("How far past Link, the boat or a thing the pointing can be and still select it.");
        changed |= ImGui::SliderFloat("Slap speed", &c.godHandsSlapSpeed, 0.5f, 3.0f, "%.2f m/s", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Slap: sideways over forward", &c.godHandsSlapAcross, 0.3f, 3.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        help("An open hand swung through the boat slaps it when it moves this fast sideways, down or up, and more that way "
             "than forward (a hand reaching forward to point never slaps). Lower either to slap more easily.");
        changed |= ImGui::SliderFloat("Thrust speed", &c.godHandsThrustSpeed, 0.8f, 4.0f, "%.2f m/s", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Thrust: forward share", &c.godHandsThrustForward, 0.5f, 0.98f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        help("An open hand thrust forward over the boat (like a sword's thrust) pushes it away when it moves forward this "
             "fast, with at least this share of its movement forward. Raise the speed if reaching out to select the boat "
             "pushes it; lower it to thrust more easily.");
        heading("Menus and HUD");
        const char* screens[] = {"While its menus are open", "Always", "Off", "Handheld at your hip"};
        int screen = int(c.gamepadScreen);
        if (ImGui::Combo("GamePad screen in the headset", &screen, screens, 4)) {
            c.gamepadScreen = vr::GamePadScreen(screen);
            changed = true;
        }
        help("The item, pause, map and bag menus are on the GamePad screen: it appears as a panel in front of you.\n"
             "Handheld at your hip: with empty hands, put a hand anywhere on your body but the back of your shoulders, "
             "hold the grip and pull to take out a handheld GamePad; touch its screen with your other hand's index "
             "finger. Put it back by holding it at a hip, or with its hand's trigger. Menus opened with a button still "
             "show the panel.");
        if (c.gamepadScreen == vr::GamePadScreen::Handheld) {
            if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
            changed |= ImGui::Checkbox("Take it from your hips", &c.gamepadHolster);
            changed |= ImGui::Checkbox("Touch its screen", &c.gamepadTouch);
            changed |= ImGui::Checkbox("Handheld vibration", &c.gamepadHaptics);
            changed |= ImGui::SliderFloat("Handheld size", &c.gamepadScale, 0.6f, 1.6f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
            help("The tablet's size: 1.25x by default (1x is the original size). Its screen, buttons and where your hand holds it all grow or shrink with it.");
            changed |= ImGui::SliderFloat("Hip height", &c.gamepadHolsterHeight, -0.5f, 0.5f, "%+.2f m", ImGuiSliderFlags_AlwaysClamp);
            changed |= ImGui::SliderFloat("Grab zone size", &c.gamepadZoneScale, 0.5f, 1.5f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
            help("Put a hand anywhere on your body but the back of your shoulders (your chest, neck, stomach, side, hip or thigh, standing or sitting back), hold the grip and pull to take it out. This grows or shrinks that zone.");
            changed |= ImGui::SliderFloat("Pull to take it out", &c.gamepadPullDistance, 0.04f, 0.4f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
            }
            changed |= ImGui::SliderFloat("Screen tilt", &c.gamepadGripRotation, -90, 90, "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
            changed |= ImGui::SliderFloat("Touch sensitivity", &c.gamepadTouchSensitivity, 0.5f, 2, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        }
        changed |= ImGui::SliderFloat("Menu distance", &c.menuDistance, 0.4f, 4, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Menu height", &c.menuHeight, -0.8f, 0.8f, "%+.2f m", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Menu size", &c.menuScale, 0.25f, 3, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Menu curvature", &c.menuCurvature, 0, 1, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        help("0 flat; above 0 bent around you. Only where the runtime offers curved panels\n(XR_KHR_composition_layer_cylinder; SteamVR on Linux does not): flat elsewhere.");
        const char* placements[] = {"Where you look", "Follows your head", "Straight ahead"};
        int placement = int(c.menuPlacement);
        if (ImGui::Combo("Menu placement", &placement, placements, 3)) {
            c.menuPlacement = vr::MenuPlacement(placement);
            changed = true;
        }
        help("The GamePad panel (pause, item, map and bag menus). Applies the next time the panel opens.");
        changed |= ImGui::SliderFloat("Title and file select distance", &c.menuZoomOut, 1, 4, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Cutscene distance", &c.cutsceneZoomOut, 1, 3, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Cutscene and dialogue text distance", &c.textZoomOut, 1, 3, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
        changed |= ImGui::SliderFloat("Telescope eyepiece size", &c.telescopeSize, 0.3f, 1.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Picto Box viewfinder size", &c.pictoBoxSize, 0.5f, 1.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        help("The Picto Box's frame and zoom gauge, smaller around the centre of the view. A photo is what is inside the frame.");
        }
        changed |= ImGui::SliderFloat("Cutscene and dialogue text height", &c.textHeight, -0.5f, 0.5f, "%+.2f", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::Checkbox("Conversations in first person", &c.firstPersonTalk);
        help("Talking in first person keeps the view at Link's eyes.");
        if (c.firstPersonTalk) {
            changed |= ImGui::Checkbox("First person conversations: the text follows your head", &c.talkTextFollow);
            help("Off: the text box stays where you looked when the conversation began.");
        }
        help("How much farther the game's camera is from what it shows (1.5 = 50 % farther). Gameplay is not affected.");
        changed |= ImGui::Checkbox("Wrist: hearts (top of the left wrist)", &c.armHearts);
        changed |= ImGui::Checkbox("Wrist: item buttons (under the left wrist)", &c.wristItems);
        changed |= ImGui::Checkbox("Wrist: magic (top of the right wrist)", &c.wristMagic);
        changed |= ImGui::Checkbox("Wrist: rupees (under the right wrist)", &c.wristRupees);
        changed |= ImGui::SliderFloat("Wrist HUD: along the forearm", &c.wristHudAlong, -0.05f, 0.2f, "%.3f m", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Wrist HUD: off the wrist", &c.wristHudLift, 0, 0.1f, "%.3f m", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::SliderFloat("Wrist HUD: size", &c.wristHudScale, 0.5f, 2, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        help("Your hearts, the items on X, Y and R and your rupees on your wrists, each shown while it faces your eyes.");
        if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
        heading("Graphics and frame rate");
        help("The headset's refresh rate and frame rate, Link's body, bloom and screen blur are at the top of this tab.");
        changed |= ImGui::Checkbox("Frame interpolation for VR", &c.autoFrameRate);
        help("Switches frame interpolation on for the VR session if it is off (the game logic stays at 30 steps per second).");
        if (ImGui::SliderFloat("Headset resolution", &c.renderScale, 0.5f, 2, "%.2fx of the headset's size", ImGuiSliderFlags_AlwaysClamp)) {
            c.renderScale = vr::snap_headset_resolution(c.renderScale);
            changed = true;
        }
        for (size_t i = 0; i < std::size(vr::kHeadsetResolutionPresets); ++i) {
            const float p = vr::kHeadsetResolutionPresets[i];
            char label[24];
            std::snprintf(label, sizeof label, "%.2fx##headsetres", double(p));
            if (i) ImGui::SameLine();
            if (ImGui::RadioButton(label, std::fabs(c.renderScale - p) < 0.001f)) { c.renderScale = p; changed = true; }
        }
        if (uint32_t w = 0, h = 0; vr::picture_size(w, h)) note("Eye pictures now %ux%u.", w, h);
        {
            static const char* const kFoveation[] = {"Off", "Low", "Medium", "High"};
            int f = std::clamp(c.foveation, 0, 3);
            if (ImGui::Combo("Foveated rendering", &f, kFoveation, 4)) {
                c.foveation = f;
                changed = true;
            }
            help("The edges of each eye drawn at less detail (where the lenses blur them anyway), for less GPU work: Low, Medium, High. Only on GPUs that support it (Quest); applies at once.");
        }
        help(vr::kPcVrBuild
                 ? "The size each eye is drawn at, of the size the headset asks for: 1x copies it as drawn (sharpest for "
                   "its cost), above 1x smooths edges and costs more. In VR this replaces the internal resolution. "
                   "Applies at the next VR start."
                 : "The size each eye is drawn at, of the headset's own size; the headset's upscaler (Quest Super "
                   "Resolution, SGSR1) takes it the rest of the way. Higher is sharper and costs more GPU. In VR this "
                   "replaces the internal resolution. Applies at the next VR start.");
        }
        prepare_shaders_option();  // (the same setting as Graphics > Shader cache)
        if (changed) post_changed([c] { vr::set_config(c); });
        // the controller buttons (vr_bindings.h; the launcher's Controllers tab shows the same), applied at once and saved
        heading("Buttons: which GamePad button each controller input presses");
        help("Sword hand = the right controller (left when left-handed). The game decides what a button does where.");
        {
            vr::Bindings b = vr::bindings();
            bool bindingsChanged = false;
            std::vector<const char*> names;
            for (const auto& n : vr::kButtonNames) names.push_back(n.name[0] ? n.name : "(nothing)");
            for (int i = 0; i < vr::kActionCount; ++i) {
                int sel = 0;
                for (int k = 0; k < int(names.size()); ++k)
                    if (vr::kButtonNames[k].bit == b.button[i]) sel = k;
                ImGui::PushID(i);
                if (ImGui::Combo(vr::kActions[i].label, &sel, names.data(), int(names.size()))) {
                    b.button[i] = vr::kButtonNames[sel].bit;
                    bindingsChanged = true;
                }
                ImGui::PopID();
            }
            if (ImGui::Button("Default buttons")) {
                b = vr::Bindings{};
                bindingsChanged = true;
            }
            if (bindingsChanged) post_changed([b] { vr::set_bindings(b); });
        }
        if (kShowVrAdvanced) {  // (left out of the menu: the owner's list, 2026-12-09)
        // the Forsaken Fortress VR test environment (docs/VR_TEST_ENVIRONMENT.md, the tests: docs/VR_TEST_REGISTRY.md)
        heading("VR test environment (Forsaken Fortress)");
        namespace te = vr::test_env;
        note("%s", te::active() ? ("Test mode: " + std::string(te::phase_name(te::phase())) + ". In-game saves go to a test copy.").c_str()
                                : "Off. Your saves and progress are not touched.");
        if (!te::status().empty() && te::status() != "off") note("Last: %s", te::status().c_str());
        if (!te::active()) {
            if (ImGui::Button("Enter the test environment")) te::request_enter();
            help("Every item, full resources and the Master Sword at Forsaken Fortress. Your world is saved first and\n"
                 "comes back exactly as it was when you leave; in-game saves meanwhile go to a test copy.\n"
                 "Also: start the game with --vr-test (the launcher's \"VR test\" button).");
        } else if (te::phase() == te::Phase::Ready) {
            if (ImGui::Button("Reset")) te::request_reset();
            ImGui::SameLine();
            if (ImGui::Button("Refill items")) te::request_refill();
            ImGui::SameLine();
            if (ImGui::Button("Leave")) te::request_exit();
            help("Reset: back to the arrival (place, enemies, items). Refill: the items and resources again, here.\n"
                 "Leave: your own world, saves and settings of infinite health / magic / ammo as they were.");
        }
        bool deluxe = te::deluxe_picto();
        if (ImGui::Checkbox("Deluxe Picto Box (off: the Picto Box)", &deluxe)) te::set_deluxe_picto(deluxe);
        help("Given at the next reset or refill.");
        bool unlimited = te::unlimited();
        if (ImGui::Checkbox("Unlimited health, magic and ammo while testing", &unlimited)) te::set_unlimited(unlimited);
        help("Off: arrows, bombs, magic and hearts run out, to test running out.");
        }
    }
#endif
}
void tab_display() {
    bool v;
    heading("GamePad screen");
    if (check("Fill GamePad bars with background", gfx::gamepad_backdrop::enabled.load(std::memory_order_relaxed), &v))
        hostui::post([v] { gfx::gamepad_backdrop::set_option(v); });
    help("Fills the space around the GamePad picture with its menu background or edge colours. Menus and touch positions keep their normal size.");
    // One screen (handheld) mode (mods/one_screen.cpp): applies at the next start
    if (check("One screen (handheld)", mods::one_screen_next(), &v)) hostui::post([v] { mods::set_one_screen_next(v); });
    help("The game plays on one screen as on the Wii U GamePad alone (Off-TV Play) from the start: no GamePad "
         "or Pro Controller question, Plus or Minus pauses, touches on the picture work the game's menus. "
         "Off: the TV and GamePad pictures as on the Wii U. With the Pro Controller chosen in Controls it does "
         "nothing. Off by default on a device with a second screen for the GamePad picture. Applies at the next start.");
    if (mods::one_screen_next() != mods::one_screen_enabled()) note("Restart the game to apply.");
#ifdef __ANDROID__
    if (check("Swap TV and GamePad displays", hostui::displays_swapped(), &v))
        hostui::post([v] { hostui::set_displays_swapped(v); });
#endif
    // Offer separate-window mode while Android has a usable display, including
    // when its surface has been released.
    const int mode = hostui::drc_mode();
    if (hostui::drc_modes() >= 4) {
        static const char* const modes[] = {"Separate window", "Picture-in-picture", "Automatic picture-in-picture", "Off", "GamePad only"};
        if (ImGui::BeginCombo("View", modes[mode])) {
            for (int i=0; i<5; ++i) {
                if (hostui::drc_mode_offered(i) && ImGui::Selectable(modes[i],mode==i))
                    hostui::post([i] { hostui::set_drc_mode(i); });
            }
            ImGui::EndCombo();
        }
        if (mode == 0)
            note("Gaming Mode shows one window at a time. A separate GamePad window may make the game picture blurry.");
        if (mode == 2)
            note("%s", gfx::g_auto_song_list ? "Shows GamePad menus and the Wind Waker song list while open and follows Off-TV Play."
                                       : "Shows GamePad menus while open and follows Off-TV Play.");
        // #694: Automatic only (the other views show the GamePad picture, song list included, as they always do)
        if (hostui::drc_modes() >= 4) {
            int songs = gfx::g_auto_song_list ? 0 : 1;
            ImGui::BeginDisabled(mode != 2);
            if (combo("Song list while conducting", &songs, "Show\0Hide\0"))
                hostui::post([songs] { gfx::auto_pip_options::set_option(songs == 0); });
            ImGui::EndDisabled();
            help(mode == 2 ? "The Wind Waker's song list in picture-in-picture while Link conducts. Hide: only menus open it; "
                             "the picture-in-picture shortcut shows or hides it while you conduct."
                           : "Used with Automatic picture-in-picture.");
        }
        if (mode == 4)
            note("Only the GamePad picture. In the game, Minus switches to Off-TV "
                 "Play (the game on the GamePad).");
    }
    if (check(mode == 2 ? "Pin GamePad picture-in-picture" : "Show GamePad screen", hostui::drc_shown(), &v,
              hostui::drc_available() && (gfx::g_second_display_available ||
                  !(hostui::drc_modes() >= 4 && (mode == 3 || mode == 4)))))
        hostui::post([v] { hostui::show_drc(v); });
    if (hostui::drc_modes() >= 4 && (mode == 1 || mode == 2 || mode == 3)) {
        bool eligible = true;
#ifdef __ANDROID__
        eligible = !gfx::g_has_drc_window;
#endif
        if (eligible && ImGui::CollapsingHeader("Picture-in-picture placement", ImGuiTreeNodeFlags_DefaultOpen)) {
            gfx::g_pip_preview = true;
            static const char *const names[] = {"Top left",     "Top centre",   "Top right",   "Centre left",
                                                "Centre",       "Centre right", "Bottom left", "Bottom centre",
                                                "Bottom right", "Custom"};
            if (ImGui::BeginCombo("Position", names[hostui::pip_anchor()])) {
                for (int i = 0; i < 10; ++i)
                    if (ImGui::Selectable(names[i], hostui::pip_anchor() == i))
                        hostui::post([i] { hostui::set_pip_anchor(i); });
                ImGui::EndCombo();
            }
            pip_diagram();
            pip_percent("Size (%)", hostui::pip_size(), gfx::kPipSizeMin, gfx::kPipSizeMax, hostui::set_pip_size);
            pip_percent("Opacity (%)", hostui::pip_opacity(), gfx::kPipOpacityMin, gfx::kPipOpacityMax,
                        hostui::set_pip_opacity);
            note("The game picture previews changes while this section is open.");
        }
    }
    heading("Window");
    if (check("Full screen", hostui::fullscreen(), &v))
        hostui::post([v] { hostui::set_fullscreen(v); });
#ifndef __ANDROID__ // always full screen there
    help(!strcmp(hostui::name(), "AppKit") ? "The TV window (Cmd+F); remembered for the next start"
                                           : "The TV window (F11 or Alt+Enter); remembered for the next start");
#endif
#ifdef __ANDROID__
    heading("Interface");
    int uiSize = g_ui_size;
    if (combo("UI size", &uiSize, "Automatic\0Small\0Medium\0Large\0"))
        hostui::post([uiSize] {
            g_ui_size = uiSize;
            hostui::set("uiSize", std::to_string(uiSize));
        });
    help("Automatic sizes Settings for your screen: more compact on a phone, larger on a tablet or handheld, "
         "with every button at least 7 mm tall. Small, Medium and Large set the size yourself.");
    if (!gfx::touch_hidden_for_vr()) {  // (none in a VR session: phone mode only)
    heading("Touch controls");
    int touchMode = gfx::g_touch_buttons;
    if (combo("Touch buttons", &touchMode, "Automatic\0Always show\0Hide\0"))
        hostui::post([touchMode] {
            gfx::g_touch_buttons = touchMode;
            hostui::set("touchButtons", std::to_string(touchMode));
        });
    help("Automatic hides the floating buttons while a controller is connected. "
         "Tap near the top-left corner to reveal them for five seconds.");
    if (check("On-screen controls", gfx::g_touch_controls, &v))
        hostui::post([v] {
            gfx::g_touch_controls = v;
            hostui::set("touchControls", v ? "1" : "0");
        });
    {
        // touch_style.h; the same options as the item menu's settings page (game_settings.cpp)
        const touch_style::Options to = touch_options::get();
        auto apply = [](touch_style::Options o) { hostui::post([o] { touch_options::set(o); }); };
        int style = to.style;
        if (combo("Touch style", &style, "Classic\0Flexible\0")) { auto o = to; o.style = style; apply(o); }
        help("Flexible (the default): a stick appears where your thumb lands, the left half moves Link and "
             "the right half turns the camera. Classic: sticks and buttons stay where the layout puts them. "
             "Hold the controller button (top left) to edit the layout of either style.");
        const bool flexible = to.style == touch_style::Flexible;
        if (!flexible) ImGui::BeginDisabled();
        int right = to.right;
        if (combo("Right half", &right, "Swipe camera\0Camera stick\0")) { auto o = to; o.right = right; apply(o); }
        if (check("Show sticks", to.show_sticks, &v)) { auto o = to; o.show_sticks = v; apply(o); }
        help("Off: the floating sticks work without being drawn.");
        if (!flexible) ImGui::EndDisabled();
        if (check("Left stick follows the thumb", to.follow, &v)) { auto o = to; o.follow = v; apply(o); }
        help("When your thumb slides past the stick's edge, the stick comes along, so a short slide back is enough.");
        if (!flexible || to.right != touch_style::RightSwipe) ImGui::BeginDisabled();
        float speed = to.swipe_speed * 100.0f, boat = to.swipe_boat;
        if (ImGui::SliderFloat("Swipe speed", &speed, mods::camera_swipe::kSpeedMin * 100, mods::camera_swipe::kSpeedMax * 100,
                               "%.0f%%", ImGuiSliderFlags_AlwaysClamp)) {
            auto o = to; o.swipe_speed = std::round(speed / 5.0f) * 0.05f; apply(o);
        }
        if (ImGui::SliderFloat("Swipe speed on the boat", &boat, mods::camera_swipe::kBoatMin, mods::camera_swipe::kBoatMax,
                               "%.2fx", ImGuiSliderFlags_AlwaysClamp)) {
            auto o = to; o.swipe_boat = std::round(boat * 20.0f) / 20.0f; apply(o);
        }
        help("Swiping turns the camera this much faster while Link sails. The telescope and other "
             "first-person views keep the normal speed.");
        if (!flexible || to.right != touch_style::RightSwipe) ImGui::EndDisabled();
    }
    // the context buttons (mods/context_touch.cpp, touch_play.h): each applies at once
    if (check("Context buttons", mods::context_buttons_on(), &v)) hostui::post([v] { mods::set_context_buttons_on(v); });
    help("Only the buttons that do something now show, with the game's own word or item on them (Open, Lift, "
         "Speak, the bow...); the game's button display is hidden then. A golden ring shows when A offers "
         "something new. Off: every button always shows. The Classic style always shows every button.");
    if (!mods::context_buttons_on()) ImGui::BeginDisabled();
    if (check("Link in the button pictures", link_poses::enabled(), &v)) hostui::post([v] { link_poses::set_enabled(v); });
    help("A small picture of Link in the pose of the action shows on the button: jumping on Jump, a sword swing on the "
         "sword, crouching on Crouch. It is drawn from your own game files when the game starts. Off: the game's words only.");
    if (!mods::context_buttons_on()) ImGui::EndDisabled();
    if (check("Items by tap", mods::item_tap_on(), &v)) hostui::post([v] { mods::set_item_tap_on(v); });
    help("A tap on the bow, boomerang, hookshot or grappling hook takes it out and keeps it aimed; each tap "
         "then shoots, B puts it away. Off: hold the button as on the Wii U.");
    if (!mods::item_tap_on()) ImGui::BeginDisabled();
    if (check("Only aiming buttons while aiming", mods::aim_only_on(), &v)) hostui::post([v] { mods::set_aim_only_on(v); });
    help("While an item is aimed only its button (shoot), B, ZL and ZR show, so a stray tap can't lose the aim.");
    if (!mods::item_tap_on()) ImGui::EndDisabled();
    if (check("Put away the sword and the Deku Leaf", mods::auto_put_away_on(), &v)) hostui::post([v] { mods::set_auto_put_away_on(v); });
    help("The sword goes back 5 seconds after the last swing or step, the Deku Leaf once Link stands still. "
         "Only while you play by touch: with a controller they stay out until you put them away.");
    {
        int zl = mods::zl_latch_mode();
        if (combo("ZL tapped", &zl, "Holds nothing\0Locks on until tapped; lets go after a defeat\0Locks on until tapped; next target after a defeat\0"))
            hostui::post([zl] { mods::set_zl_latch_mode(zl); });
        help("A tap on ZL with a target in reach keeps the lock until the next tap. When the enemy is defeated "
             "it lets go (default), or locks the next enemy in reach. A tap with no target turns the camera "
             "behind Link, as in the game.");
    }
    }  // (touch controls: phone mode only)
#endif
    // HUD fades (mods/hud_fade.h): every platform
    heading("Screen (HUD)");
    if (check("Minimal HUD", mods::hud_minimal_on(), &v)) hostui::post([v] { mods::set_hud_minimal_on(v); });
    help("Turns on all the fades below at once (hearts, rupees, magic and buttons), for a clean picture and "
         "against burn-in on OLED screens. The Show HUD shortcut (Settings > Shortcuts) brings everything back "
         "for a few seconds.");
    if (check("Hearts only in combat", mods::hud_fade_on(0), &v)) hostui::post([v] { mods::set_hud_fade_on(0, v); });
    help("The hearts fade out unless the sword is drawn, an enemy is locked on, Link was hit or healed in the "
         "last 5 seconds, or his life is low.");
    if (check("Rupees only when they change", mods::hud_fade_on(1), &v)) hostui::post([v] { mods::set_hud_fade_on(1, v); });
    help("The rupee counter shows for a few seconds after the count changed, and in shops.");
    if (check("Magic only while used", mods::hud_fade_on(2), &v)) hostui::post([v] { mods::set_hud_fade_on(2, v); });
    help("The magic bar shows for a moment whenever magic is used or refilled.");
    if (check("Buttons only when needed", mods::hud_fade_on(3), &v)) hostui::post([v] { mods::set_hud_fade_on(3, v); });
    help("The button icons (A, B, X, Y, R, ZR and the d-pad's) fade out unless an enemy is locked on, an item is "
         "in hand, an item was set on X, Y or R, or a button shows a new action such as Open, Speak or Climb: "
         "then for a few seconds, or until the action goes away. In menus, talks and scenes they show as usual.");
    if (check("Large Picto Box view", mods::large_picto_on(), &v)) hostui::post([v] { mods::set_large_picto_on(v); });
    help("The Picto Box's finder fills the screen instead of its small window. The photo is still what the "
         "corner marks frame.");
    heading("Picture scaling");
    static const char *const f[] = {"Smooth", "Sharp", "Integer scale (pixel exact)"};
    const bool fok = hostui::scale_filter_available();
    for (int i = 0; i < 3; i++) {
        if (i)
            flow::next(flow::check(f[i]));
        if (radio(f[i], hostui::scale_filter() == i, fok))
            hostui::post([i] { hostui::set_scale_filter(i); });
    }
    help("Smooth blends the game's pixels. Sharp is pixel perfect: each rendered pixel shows as a crisp block of the "
         "same size at any window size, with no bars. Integer scale uses whole-number sizes only and leaves a border. "
         "While dynamic resolution has lowered the resolution, the picture is scaled smoothly.");

}

mods::catalogue::Version catalogue_port_version() {
    // a build ahead of its release counts as the next one (mods::catalogue::port_version_from_build)
    return mods::catalogue::port_version_from_build(build::version());
}
using setupflow::setup_run;
using setupflow::setup_run_tick;

void code_mod_dialog() {
    auto status=mods::code::status();
    if(!status.requested)return;
    // Explicit test acceptance drives the same offer/rebuild path in an isolated,
    // input-free run. The normal native-code trust check still runs first.
    static bool test_accepted=false;
    if(g_no_host&&getenv("WWHD_TEST_CODE_MOD_REBUILD")&&!test_accepted&&!status.building&&!status.ready) {
        test_accepted=true;mods::code::begin();
    }
#ifdef __ANDROID__
    const bool closable=true;  // building: Hide
#else
    const bool closable=!status.building;  // building: Cancel rebuild, or wait for it
#endif
    if(popup::begin("Rebuild code-mod support",true,0,closable)) {
        // the X, a tap outside, Esc or B: Later, Hide or Cancel (never cancels a rebuild on desktop)
        const bool back=navigation_pressed(input_map::menu_input(input_map::kB));
        const bool dismissed=popup::dismissed(back);
        if(dismissed&&back)g_pad_b_used=true;
        ImGui::PushTextWrapPos(popup::wrap_pos(30));
        if(status.ready) {
            ImGui::TextWrapped("Game code is ready. Restart the game to apply the change.");
            if(!status.error.empty())ImGui::TextWrapped("%s",status.error.c_str());
            if(ImGui::Button("Restart now"))hostui::post([] {std::string error;if(!mods::code::restart(error))fprintf(stderr,"[code mods] %s\n",error.c_str());});
            ImGui::SameLine();
            if(ImGui::Button("Later")||dismissed){mods::code::dismiss();ImGui::CloseCurrentPopup();}
        } else if(status.building) {
            ImGui::TextUnformatted(status.stage.c_str());
            if(status.total)ImGui::ProgressBar(float(status.done)/status.total,ImVec2(360,0));
#ifdef __ANDROID__
            ImGui::TextWrapped("The setup builds it in the background; you can keep playing. Its notification and screen can pause it.");
            if(ImGui::Button("Hide")||dismissed){mods::code::cancel();mods::code::dismiss();ImGui::CloseCurrentPopup();}
#else
            if(ImGui::Button("Cancel rebuild"))mods::code::cancel();
#endif
        } else {
            // opened by the Use code mods switch (no mod) or for a mod that needs code mods (status.mod)
            if(!status.mod.empty())ImGui::TextWrapped("This mod needs code mods turned on.");
            if(status.target)ImGui::TextWrapped("To use code mods, the game code is rebuilt with mod support. This takes %s. Rebuild now?",mods::code::rebuild_duration());
            else ImGui::TextWrapped("To turn code mods off, the game code is rebuilt without mod support. This takes %s. Rebuild now?",mods::code::rebuild_duration());
            if(!status.error.empty())ImGui::TextWrapped("%s",status.error.c_str());
            if(ImGui::Button("Rebuild now"))mods::code::begin();
            ImGui::SameLine();
            if(ImGui::Button("Cancel")||dismissed){mods::code::dismiss();ImGui::CloseCurrentPopup();}
        }
        ImGui::PopTextWrapPos();
        popup::end();
    }
}

// ---- "Restart required": derived each frame from the mod manager's state (restart_notice.h)
restart::Notice g_restart_notice;
std::vector<restart::Item> g_restart_items;
bool restart_possible(const mods::code::Status& code) {
#ifdef __ANDROID__
    return false;
#else
    // a finished code-mod rebuild relaunches through its own path, which also works on Windows
    return render::can_restart() || code.ready;
#endif
}
void restart_now(bool code_build) {
    hostui::post([code_build] {
        std::string error;
        if (code_build) { if (!mods::code::restart(error)) LOG("[code mods] %s", error.c_str()); }
        else if (!render::restart()) LOG("[mods] cannot relaunch the game; restart it to apply mod changes");
    });
}
// Every frame the settings window is shown (any tab), and once at the first overlay frame so that
// changes made before the menu is opened (a resumed one-click setup) still count as new.
void restart_notice_frame(bool draw) {
    auto code = mods::code::status();
    g_restart_items = restart::pending(mods::packages::list(), code, experimental::staged_restore());
    // the rebuild dialog has told the player already ("Restart now" / "Later")
    if (code.requested) for (const auto& item : g_restart_items) if (item.key.starts_with("code:")) g_restart_notice.acknowledge(item.key);
    // ... and so has the end of a mod install (Restart now / Later on the mod's page)
    const auto& flow = modsui::state().job.flow;
    if (flow.active())
        for (const auto& item : g_restart_items)
            if (item.key == "code:on:" + flow.id) g_restart_notice.acknowledge(item.key);
    // a mod switched on or off says "Restart to apply" in its row, and the Mods tab has the Restart now line:
    // no popup on top of that
    for (const auto& item : g_restart_items)
        if (item.key.starts_with("pkg:")) g_restart_notice.acknowledge(item.key);
    const bool blocked = !draw || code.requested || code.building || (!setup_run.id.empty() && setup_run.error.empty()) || flow.active() ||
                         ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) || ImGui::IsAnyItemActive();
    const bool open = g_restart_notice.update(g_restart_items, ImGui::GetTime(), blocked);
    if (!draw) return;
    const bool back = navigation_pressed(input_map::menu_input(input_map::kB));
    auto answer = restart::dialog(g_restart_notice, open, restart_possible(code), back);
    if (answer == restart::Answer::Later && back) g_pad_b_used = true;
    if (answer == restart::Answer::RestartNow) restart_now(code.ready);
}

// A built-in mod's options on its page (Mods > the mod).
void builtin_options(const std::string& id) {
    if (id == "achievements") {  // (achievements.cpp): its options, what pauses them, the goals
        achievements::Settings a = achievements::settings();
        auto save = [](const achievements::Settings& s) {
            hostui::post([s] {
                achievements::set_settings(s);
                hostui::set("mod.achievements.popup", s.popup ? "1" : "0");
                hostui::set("mod.achievements.link", s.link ? "1" : "0");
                hostui::set("mod.achievements.jingle", s.jingle ? "1" : "0");
                hostui::set("mod.achievements.each-file", s.each_file ? "1" : "0");
                hostui::set("mod.achievements.with-cheats", s.with_cheats ? "1" : "0");
                hostui::set("mod.achievements.volume", std::to_string(s.volume));
            });
        };
        bool changed = false;
        changed |= ImGui::Checkbox("Pop-up on screen", &a.popup);
        changed |= ImGui::Checkbox("Link holds it up", &a.link);
        changed |= ImGui::Checkbox("Jingle (the game's item fanfare)", &a.jingle);
        changed |= ImGui::SliderFloat("Jingle volume", &a.volume, 0.f, 1.f, "%.2f");
        changed |= ImGui::Checkbox("Pop-ups in every save game", &a.each_file);
        help("On: each save game earns its own and shows them again. Off: only achievements no save game had before.");
        changed |= ImGui::Checkbox("Earn with cheats", &a.with_cheats);
        help("On: cheats no longer pause achievements.");
        if (changed) save(a);
        const achievements::View v = achievements::view();
        if (!v.pausing.empty()) {
            std::string p;
            for (const auto& s : v.pausing) p += (p.empty() ? "" : ", ") + s;
            note("Paused now: %s.", p.c_str());
        }
        unsigned all = 0, here = 0;
        for (const auto& r : v.rows) all += r.all != 0, here += r.file != 0;
        ImGui::Text("All save games: %u of %zu earned", all, v.rows.size());
        if (!v.file.empty()) ImGui::Text("This save game: %u of %zu earned", here, v.rows.size());
        static const char* const groups[achievements::kGroups] = {"Story", "Items and upgrades", "Songs", "Side quests", "Collections", "Nintendo Gallery"};
        for (int g = 0; g < achievements::kGroups; g++) {
            if (!ImGui::TreeNode(groups[g])) continue;
            for (const auto& r : v.rows)
                if (r.group == g) ImGui::Text("%s %s (%u): %s", r.all ? "[x]" : "[ ]", r.title.c_str(), r.points, r.desc.c_str());
            ImGui::TreePop();
        }
        static bool ask = false;
        if (!ask && ImGui::Button("Reset achievements")) ask = true;
        if (ask) {
            ImGui::TextUnformatted("All of them become open again, for every save game.");
            if (ImGui::Button("Reset")) hostui::post([] { achievements::reset(); }), ask = false;
            ImGui::SameLine();
            if (ImGui::Button("Keep them")) ask = false;
        }
    } else if (id == "game-progress") {  // (game_progress.cpp): its option, and the count of the save in play
        bool shown = game_progress::on_screen();
        if (ImGui::Checkbox("Percent on screen", &shown))
            hostui::post([shown] { game_progress::set_on_screen(shown); hostui::set("mod.game-progress.on-screen", shown ? "1" : "0"); });
        help("The percent in the bottom left corner of the TV picture, hidden while a menu, a cutscene or a dialogue is up.");
        gp_result r;
        std::vector<std::string> names;
        if (!game_progress::result(r, &names)) {
            note("The checklist and the map are on the item menu's settings page (Game tab) while a save file is played.");
            return;
        }
        ImGui::Text("This save file: %d %%", gp_percent(&r));
        static const char* const parts[GP_PARTS] = {"Dungeons", "Hearts", "Items", "Equipment", "Upgrades", "Songs",
                                                    "Pearls and Triforce", "Treasure charts", "Sea chart", "Nintendo Gallery"};
        for (int p = 0; p < GP_PARTS; p++) {
            char label[96];
            std::snprintf(label, sizeof label, "%s: %u / %u###gp%d", parts[p], r.done[p], r.total[p], p);
            if (!ImGui::TreeNode(label)) continue;
            for (unsigned i = r.first[p]; i < r.first[p + 1]; i++) {
                const gp_entry& e = r.e[i];
                const std::string n = i < names.size() ? names[i] : std::string();
                if (e.total > 1) ImGui::Text("%s %s: %u / %u", e.done >= e.total ? "[x]" : "[ ]", n.c_str(), e.done, e.total);
                else ImGui::Text("%s %s", e.done ? "[x]" : "[ ]", n.c_str());
            }
            ImGui::TreePop();
        }
        note("The map of where each thing is found is on the item menu's settings page (Game tab).");
    } else if (id == "target-letterbox") {
        int mode = mods::targeting_letterbox_mode();
        if (ImGui::Combo("Letterbox while targeting", &mode, "On\0Off with enemies\0Always off\0"))
            hostui::post([mode] { game_settings::set_targeting_letterbox_mode(mode); });
        help("Always off also removes bars while holding target without an enemy. Cutscenes and scripted cameras keep their bars.");
        if (const char* value = std::getenv("WWHD_TARGET_LETTERBOX_MODE"))
            note("WWHD_TARGET_LETTERBOX_MODE=%s overrides the saved choice at startup.", value);
    } else if (id == "direct-camera") {
        float speed = mods::camera_speed();
        if (ImGui::SliderFloat("Camera speed", &speed, .5f, 2.f, "%.2fx"))
            hostui::post([speed] { game_settings::set_camera_speed(speed); });  // as the item menu's settings page (game_settings.h)
    } else if (id == "lock-on") {
        float range = mods::lock_on_range();
        if (ImGui::SliderFloat("Enemy lock-on range", &range, 1.f, 3.f, "%.2fx"))
            hostui::post([range] { mods::set_lock_on_range(range); hostui::set("mod.lock-on.range", std::to_string(range)); mods::packages::remember_option("lock-on.range", range); });
        bool cycling = mods::lock_on_cycling();
        if (ImGui::Checkbox("Cycle enemy targets with R3", &cycling))
            hostui::post([cycling] { mods::set_lock_on_cycling(cycling); hostui::set("mod.lock-on.cycling", cycling ? "1" : "0"); mods::packages::remember_option("lock-on.cycling", cycling); });
        help("Range 1 keeps the original enemy targeting distance. Press R3 while locked on "
             "to cycle enemy targets. Disabling this mod restores original targeting behavior.");
        for (const char* env : {"WWHD_MOD_LOCK_ON_RANGE", "WWHD_MOD_LOCK_ON_CYCLING"})
            if (const char* override = std::getenv(env))
                note("%s=%s overrides the saved option at startup.", env, override);
    } else if (id == "jump-anywhere") {
        // its own input (input_map kJump): it never presses the game's L; set in Controls or by the setup
        const input_map::Mapping m = input_map::current();
        const std::string pad = m.pad[input_map::kJump] == input_map::kPadNone ? "none" : input_map::pad_label(m.pad[input_map::kJump]);
        const std::string key = m.keys[input_map::kJump][0] == input_map::kNoKey ? "none" : input_map::key_label(m.keys[input_map::kJump][0]);
        note("Jump: controller %s, key %s. Change them in Controls (the Jump anywhere row), or with Controls > "
             "Set up controller. On a touch screen it has a button of its own.", pad.c_str(), key.c_str());
        bool dj = mods::double_jump();
        if (ImGui::Checkbox("Double jump (once more in the air)", &dj))
            hostui::post([dj] { mods::set_double_jump(dj); hostui::set("mod.jump-anywhere.double", dj ? "1" : "0"); mods::packages::remember_option("jump-anywhere.double", dj); });
        bool no_auto = mods::no_auto_jump();
        if (ImGui::Checkbox("No automatic jumps off ledges", &no_auto))
            hostui::post([no_auto] { mods::set_no_auto_jump(no_auto); hostui::set("mod.jump-anywhere.no-auto", no_auto ? "1" : "0"); mods::packages::remember_option("jump-anywhere.no-auto", no_auto); });
        help("Link drops off ledges instead of jumping when automatic ledge jumps are off; press the button just after leaving the edge to jump. On one input with the moon jump cheat, the moon jump wins while it is on.");
    } else if (id == "quick-doors") {
        for (int m : {0, 1}) {
            const char* label = m == 0 ? "Faster" : "Walk through";
            if (m) flow::next(flow::check(label));
            if (radio(label, int(mods::door_mode()) == m))
                hostui::post([m] { mods::set_door_mode(mods::DoorMode(m)); hostui::set("mod.quick-doors.mode", m ? "walk" : "faster"); mods::packages::remember_option("quick-doors.mode", float(m)); });
        }
        help("Faster: every door scene runs four times as fast. Walk through: dungeon shutters and house doors open as "
             "Link walks up, he walks through without the door scene and the door shuts behind him; leaving a house is "
             "quicker too. Locked doors, boss doors and doors with bars keep their scene, sped up. "
             "From the GreenNaugahyde Android fork.");
        bool by_a = mods::walk_doors_by_a();
        if (ImGui::Checkbox("Walk-through doors open with A", &by_a))
            hostui::post([by_a] { mods::set_walk_doors_by_a(by_a); hostui::set("mod.quick-doors.by-a", by_a ? "1" : "0"); mods::packages::remember_option("quick-doors.by-a", by_a); });
        help("The doors wait for A on their Open prompt, then open the walk-through way.");
        for (const char* env : {"WWHD_MOD_DOOR_MODE", "WWHD_MOD_WALK_DOORS_A"})
            if (const char* override = std::getenv(env))
                note("%s=%s overrides the saved option at startup.", env, override);
    } else if (id == "leaf-rise") {
        ImGui::TextUnformatted("Height of one wave");
        for (int pct : {50, 100, 150, 200}) {
            char label[16];
            std::snprintf(label, sizeof label, "%d%%", pct);
            if (pct != 50) flow::next(flow::check(label));
            if (radio(label, int(mods::leaf_rise_height()) == pct))
                hostui::post([pct] { mods::set_leaf_rise_height(float(pct)); hostui::set("mod.leaf-rise.height", std::to_string(pct)); mods::packages::remember_option("leaf-rise.height", float(pct)); });
        }
        help("100% lifts Link about his own height per wave. Holding the leaf's button waves on every 0.3 s. "
             "The glide uses magic as usual, so the magic meter is still the limit. Idea from the GreenNaugahyde Android fork.");
        if (const char* override = std::getenv("WWHD_MOD_LEAF_HEIGHT"))
            note("WWHD_MOD_LEAF_HEIGHT=%s overrides the saved height at startup.", override);
    } else if (id == "quick-use") {
        ImGui::TextUnformatted("Quick-use animation speed");
        for (float speed : {1.f, 1.25f, 1.5f}) {
            const char* label = speed == 1.f ? "1x (vanilla)" : speed == 1.25f ? "1.25x" : "1.5x";
            if (speed != 1.f) flow::next(flow::check(label));
            if (radio(label, mods::quick_use_speed() == speed))
                hostui::post([speed] { mods::set_quick_use_speed(speed); hostui::set("mod.quick-use.speed", std::to_string(speed)); mods::packages::remember_option("quick-use.speed", speed); });
        }
        help("Only accelerates supported upper-body equip and boomerang wind-up for enemy-locked quick use. "
             "Does not bypass native readiness or ammo, or change projectile speed or flight/return. "
             "Default: vanilla 1x, with quick use off.");
        if (const char* override = std::getenv("WWHD_MOD_QUICK_USE_SPEED"))
            note("WWHD_MOD_QUICK_USE_SPEED=%s overrides the saved speed at startup.", override);
    } else if (id == "fast-forward") {
        for (unsigned rate : {2u, 3u, 4u}) {
            if (rate != 2) flow::next(flow::check(rate == 2 ? "2x" : rate == 3 ? "3x" : "4x"));
            if (radio(rate == 2 ? "2x" : rate == 3 ? "3x" : "4x", mods::fast_forward_rate() == rate))
                hostui::post([rate] { mods::set_fast_forward_rate(rate); hostui::set("mod.fast-forward.rate", std::to_string(rate)); mods::packages::remember_option("fast-forward.rate", rate); });
        }
        const char* names[] = {"L3", "R3", "L", "R", "ZL", "ZR"};
        const uint32_t buttons[] = {input::kStickL, input::kStickR, input::kL, input::kR, input::kZL, input::kZR};
        for (int i = 0; i < 6; ++i) {
            if (i) flow::next(flow::check(names[i]));
            if (radio(names[i], mods::fast_forward_button() == buttons[i])) {
                auto button = buttons[i];
                hostui::post([button] { mods::set_fast_forward_button(button); hostui::set("mod.fast-forward.button", std::to_string(button)); mods::packages::remember_option("fast-forward.button", button); });
            }
        }
        bool mute = mods::fast_forward_mute();
        if (ImGui::Checkbox("Mute audio while fast forwarding", &mute))
            hostui::post([mute] { mods::set_fast_forward_mute(mute); hostui::set("mod.fast-forward.mute", mute ? "1" : "0"); mods::packages::remember_option("fast-forward.mute", mute); });
        help("Hold during a cutscene or conversation. Prompts still wait for input. Rebind the selected game button in Controls. Unmuted audio plays at a higher pitch.");
    } else if (id == "move-speed") {
        if (radio("Hold the button", mods::move_speed_mode() == mods::MoveMode::kHold))
            hostui::post([] { mods::set_move_speed_mode(mods::MoveMode::kHold); hostui::set("mod.move-speed.mode", "0"); mods::packages::remember_option("move-speed.mode", 0); });
        flow::next(flow::check("Press to toggle"));
        if (radio("Press to toggle", mods::move_speed_mode() == mods::MoveMode::kToggle))
            hostui::post([] { mods::set_move_speed_mode(mods::MoveMode::kToggle); hostui::set("mod.move-speed.mode", "1"); mods::packages::remember_option("move-speed.mode", 1); });
        if (radio("Native animation, played faster", mods::move_speed_anim() == mods::MoveAnim::kNative))
            hostui::post([] { mods::set_move_speed_anim(mods::MoveAnim::kNative); hostui::set("mod.move-speed.anim", "native"); mods::packages::remember_option("move-speed.anim", std::string("native")); });
        modsui::same_line_if_fits("Dash instead of walk while boosting");
        if (radio("Dash instead of walk while boosting", mods::move_speed_anim() == mods::MoveAnim::kDash))
            hostui::post([] { mods::set_move_speed_anim(mods::MoveAnim::kDash); hostui::set("mod.move-speed.anim", "dash"); mods::packages::remember_option("move-speed.anim", std::string("dash")); });
        if (radio("Sprint pose (lean and arm drive)", mods::move_speed_anim() == mods::MoveAnim::kSprint))
            hostui::post([] { mods::set_move_speed_anim(mods::MoveAnim::kSprint); hostui::set("mod.move-speed.anim", "sprint"); mods::packages::remember_option("move-speed.anim", std::string("sprint")); });
        float running = mods::move_speed_land_factor();
        if (ImGui::SliderFloat("Running", &running, 1.f, 4.f, "%.2fx"))
            hostui::post([running] { mods::set_move_speed_land_factor(running); hostui::set("mod.move-speed.land", std::to_string(running)); mods::packages::remember_option("move-speed.land", running); });
        float swimming = mods::move_speed_swim_factor();
        if (ImGui::SliderFloat("Swimming", &swimming, 1.f, 4.f, "%.2fx"))
            hostui::post([swimming] { mods::set_move_speed_swim_factor(swimming); hostui::set("mod.move-speed.swim", std::to_string(swimming)); mods::packages::remember_option("move-speed.swim", swimming); });
        float seconds = mods::move_speed_stamina_seconds();
        if (ImGui::SliderFloat("Boost time", &seconds, 0.f, 20.f, seconds <= 0.f ? "no limit" : "%.1f s"))
            hostui::post([seconds] { mods::set_move_speed_stamina_seconds(seconds); hostui::set("mod.move-speed.stamina", std::to_string(seconds)); mods::packages::remember_option("move-speed.stamina", seconds); });
        float cooldown = mods::move_speed_cooldown_seconds();
        if (ImGui::SliderFloat("Cooldown", &cooldown, 0.f, 20.f, cooldown <= 0.f ? "none" : "%.1f s"))
            hostui::post([cooldown] { mods::set_move_speed_cooldown_seconds(cooldown); hostui::set("mod.move-speed.cooldown", std::to_string(cooldown)); mods::packages::remember_option("move-speed.cooldown", cooldown); });
        bool bar = mods::move_speed_bar();
        if (ImGui::Checkbox("Show boost bar", &bar))
            hostui::post([bar] { game_settings::set_move_speed_bar(bar); });
        const char* names[] = {"L3", "R3", "L", "R", "ZL", "ZR"};
        const uint32_t buttons[] = {input::kStickL, input::kStickR, input::kL, input::kR, input::kZL, input::kZR};
        for (int i = 0; i < 6; ++i) {
            if (i) flow::next(flow::check(names[i]));
            if (radio(names[i], mods::move_speed_button() == buttons[i])) {
                auto button = buttons[i];
                hostui::post([button] { mods::set_move_speed_button(button); hostui::set("mod.move-speed.button", std::to_string(button)); mods::packages::remember_option("move-speed.button", button); });
            }
        }
        modsui::same_line_if_fits("Roll, then hold A");
        if (radio("Roll, then hold A", mods::move_speed_button() == mods::kMoveButtonRollA))
            hostui::post([] { mods::set_move_speed_button(mods::kMoveButtonRollA); hostui::set("mod.move-speed.button", std::to_string(mods::kMoveButtonRollA)); mods::packages::remember_option("move-speed.button", mods::kMoveButtonRollA); });
        if (const char* override = std::getenv("WWHD_MOD_MOVE_BUTTON"))
            note("WWHD_MOD_MOVE_BUTTON=%s overrides the saved button at startup.", override);
        help("A multiplier of 1 leaves that state alone. Boost time is how long a full bar lasts; "
             "0 has no limit, and the bar refills whenever you are not boosting. Cooldown is the "
             "bar's refill time (0 for immediate refill). With no limit, or with Show boost bar off, "
             "no bar is shown; the boost works the same. The bar also hides while a menu, "
             "a cutscene or a conversation is on screen. The dash option replaces the walk clip "
             "while boosting; full-speed running already uses dash. Sprint pose adds a forward "
             "lean and arm drive while running freely, blended with the boost. Rebind the "
             "chosen game button in Controls. Roll, then hold A: roll while running and keep A "
             "held as you come out of the roll to boost until you let go. It is always held "
             "(Press to toggle does not apply) and works on land only.");
    } else if (id == "ladder-speed" || id == "sidle-speed" || id == "ivy-speed" || id == "hang-speed") {
        const char* key = id == "ladder-speed" ? "ladder-speed.factor" : id == "sidle-speed" ? "sidle-speed.factor"
                        : id == "ivy-speed" ? "ivy-speed.factor" : "hang-speed.factor";
        float factor = id == "ladder-speed" ? mods::ladder_speed_factor() : id == "sidle-speed" ? mods::sidle_speed_factor()
                     : id == "ivy-speed" ? mods::ivy_speed_factor() : mods::hang_speed_factor();
        if (ImGui::SliderFloat("Speed", &factor, 1.f, 3.f, "%.2fx"))
            hostui::post([key, factor] { mods::manager::set_traversal_option(key, factor); });
    } else if (id == "sail-speed") {
        float normal = mods::sail_speed_normal_factor();
        if (ImGui::SliderFloat("Normal sail", &normal, 1.f, 3.f, "%.2fx"))
            hostui::post([normal] { mods::manager::set_traversal_option("sail-speed.normal", normal); });
        float swift = mods::sail_speed_swift_factor();
        if (ImGui::SliderFloat("Swift Sail", &swift, 1.f, 3.f, "%.2fx"))
            hostui::post([swift] { mods::manager::set_traversal_option("sail-speed.swift", swift); });
        help("Multiplies the speed the wind gives the boat. The jump (R) keeps its normal height.");
    } else if (id == "mouse-camera") {
        float sensitivity = mods::mouse_sensitivity();
        if (ImGui::SliderFloat("Sensitivity", &sensitivity, mods::camera_mouse::kSensitivityMin,
                               mods::camera_mouse::kSensitivityMax, "%.3f"))
            hostui::post([sensitivity] { game_settings::set_mouse_sensitivity(sensitivity); });
        float first = mods::mouse_first_person_scale();
        if (ImGui::SliderFloat("First-person sensitivity", &first, mods::camera_mouse::kFirstPersonMin,
                               mods::camera_mouse::kFirstPersonMax, "%.2fx"))
            hostui::post([first] { game_settings::set_mouse_first_person_scale(first); });
        help("Sensitivity: degrees the camera turns per mouse point, on foot, sailing, in first person and when aiming. "
             "First-person sensitivity multiplies it in first person and when aiming only (1.00x: the same as on foot).");
    }
}

void cheats() {
    bool v;
    note("Save in the game to keep them.");
    auto cheat = [first = true](const char* label, int which) mutable {
        if (!first) modsui::same_line_if_fits(label);
        first = false;
        if (ImGui::Button(label)) mods::request_cheat(which);
    };
    cheat("Give all items", mods::kCheatItems);
    cheat("Equip Master Sword + Mirror Shield (until reload)", mods::kCheatSword);
    cheat("20 hearts, double magic, 5000 rupees", mods::kCheatStats);
    cheat("Fill the bags (spoils and bait)", mods::kCheatBags);
    cheat("All Nintendo Gallery figurines", mods::kCheatFigurines);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Once you are a member (Carlov took a picto). Carlov then leaves his workshop, as in the game's ending; this can't be undone.");
    static const std::pair<const char*, int> inf[] = {{"Infinite health", mods::kInfHealth}, {"Infinite magic", mods::kInfMagic},
                                                      {"Infinite arrows and bombs", mods::kInfAmmo},
                                                      {"Infinite rupees", mods::kInfRupees},
                                                      {"Infinite bait and spoils", mods::kInfBags},
                                                      {"Infinite swimming", mods::kInfBreath},
                                                      {"Moon jump (hold its input, L1 / Q by default: Controls; left stick steers)", mods::kMoonJump},
                                                      {"No fall damage after moon jump", mods::kMoonNoFall}};
    for (const auto& [label, which] : inf) {
        int bit = which;
        if (check(label, mods::infinite(bit), &v)) hostui::post([bit, v] { mods::set_infinite(bit, v); });
    }
    static int story_item = 0;
    if (ImGui::CollapsingHeader("Story items")) {
        note("Inventory only. Place the pearls at the statues yourself.");
        note("A backup of your last in-game save is made before the first grant this session.");
        const std::pair<const char*,int> items[] = {{"Nayru's Pearl",mods::kStoryNayru},
            {"Din's Pearl",mods::kStoryDin}, {"Farore's Pearl",mods::kStoryFarore},
            {"Own the fully upgraded Master Sword",mods::kStorySword}};
        bool first = true;
        for (const auto& [label,item] : items) {
            if (!first) modsui::same_line_if_fits(label);
            first = false;
            if (ImGui::Button(label)) {
                if (mods::story_item_confirmation_needed()) {
                    story_item = item;
                    ImGui::OpenPopup("Story item warning");
                } else mods::request_story_item(item);
            }
        }
        help("Story checks can react to ownership alone. Sword upgrades can remove characters from earlier locations. "
             "Restore a backup from Mods > More > Save backups if needed; loading an older save state can also restore old item flags.");
    }
    ImGui::SetNextWindowSize(ImVec2(std::min(460.f,ImGui::GetIO().DisplaySize.x-24.f),0.f),ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("Story item warning",nullptr,ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextWrapped("This can change or break the story's order. A save backup is made first.");
        ImGui::TextWrapped("The backup contains your last in-game save. No item is granted if the backup fails. "
                            "Pearls still need placing at the statues. Upgraded sword ownership can change which characters appear.");
        if (ImGui::Button("Back up and give item")) {
            mods::request_story_item(story_item,true);
            story_item = 0;
            ImGui::CloseCurrentPopup();
        }
        modsui::same_line_if_fits("Cancel");
        if (ImGui::Button("Cancel")) { story_item = 0; ImGui::CloseCurrentPopup(); }
        ImGui::EndPopup();
    }
    heading("Story cheats (can break story events; use a spare save file)");
    auto story = [first = true](const char* label, int which) mutable {
        if (!first) modsui::same_line_if_fits(label);
        first = false;
        if (ImGui::Button(label)) mods::request_cheat(which);
    };
    story("All songs", mods::kCheatSongs);
    story("All Triforce shards", mods::kCheatTriforce);
    story("Map, compass, boss key", mods::kCheatDungeon);
    story("Small key", mods::kCheatKey);
}

modsui::Host& mods_host() {
    static modsui::Host h = [] {
        modsui::Host h;
        h.choose_game_source = [](bool folder, std::function<void(std::string)> chosen) { hostui::choose_game_source(folder, std::move(chosen)); };
        h.choose_mod_source = [](bool folder, std::function<void(std::string)> chosen) { hostui::choose_mod_source(folder, std::move(chosen)); };
        h.fetch = host::download_https;
        h.can_restart = [] { return restart_possible(mods::code::status()); };
        h.restart = [](bool code_build) { restart_now(code_build); };
        h.builtin_options = [](const char* id) { builtin_options(id); };
        h.cheats = [] { cheats(); };
        h.port_version = catalogue_port_version();
        h.build_name = g_guest_build_name;
#ifdef __ANDROID__
        h.android = true;
        h.copy_document = [](const std::string& uri) { return host::android::copy_picked_document(uri, mods::archive::kArchiveLimit); };
#endif
        h.test = g_no_host && getenv("WWHD_MOD_MANAGER_DIR");
        h.file_picker = ext::features().file_picker;
        h.code_mods = ext::features().code_mods;
        h.mod_downloads = ext::features().mod_downloads;
        return h;
    }();
    h.back = false;
    h.b_used = false;
    return h;
}

void tab_mods() {
    auto& h = mods_host();
    h.back = navigation_pressed(input_map::menu_input(input_map::kB));
    modsui::draw(h, restart::summary(g_restart_items));
    if (h.b_used) g_pad_b_used = true;
}

void tab_shortcuts() {
    using namespace input_map;
    static int capture_hold = 0;
    auto m = current();
    note("Tap a controller button, or hold one and press another. Right-click to clear; Delete, Backspace or X clears the focused binding. Home is listed under Settings. Select used as a hold button is reserved for combinations.");
    if (ImGui::Button("Reset to defaults")) {
        m.shortcuts = shortcut_defaults();
        m.pad[kScreenshot] = kPadNone;
        set_current(m);
        U.cap_action = -1; g_capturing_keys = false; capture_hold = 0;
    }
    if (U.cap_action >= kActionCount) {
        int a = U.cap_action - kActionCount;
        int code = g_capture_key.exchange(-2);
        bool done = false;
        if (U.cap_col < 2 && code >= 0 && code < kInputCount && code != kVK_Shift && code != kVK_RightShift &&
            code != kVK_Control && code != kVK_RightControl && code != kVK_Option && code != kVK_RightOption &&
            code != kVK_Command && code != kVK_RightCommand) {
            m.shortcuts[a].keys[U.cap_col] = {code, g_capture_mods.load() & 15};
            done = true; set_current(m);
        }
        if (U.cap_col == 2 && !done) {
            // Wait for the button that activated the UI to be released before capturing a hold.
            // (BindingCapture: each input against its resting value; one held at the start counts
            // once let go and pressed again)
            int& hold = capture_hold;
            const int pressed = U.binding_capture.poll(U.values);
            if (pressed > 0 && !hold) hold = pressed;
            if (hold && !U.binding_capture.down(U.values, hold)) {
                m.shortcuts[a].hold = kPadNone; m.shortcuts[a].button = hold;
                if (a == kPhoto) m.pad[kScreenshot] = kPadNone;
                set_current(m); done = true; hold = 0;
            }
            if (hold) for (int p = 1; p < kPadCount; ++p) if (p != hold && U.binding_capture.down(U.values, p)) {
                m.shortcuts[a].hold = hold; m.shortcuts[a].button = p;
                if (a == kPhoto) m.pad[kScreenshot] = kPadNone;
                set_current(m); done = true; hold = 0; break;
            }
            if (done) hold = 0;
        }
        if (done || now_s() - U.cap_started > 15) { U.capture_completed = true; U.cap_action = -1; g_capturing_keys = false; capture_hold = 0; g_pad_b_used = true; }
        else note(U.cap_col == 2 ? "Tap a controller button, or hold one and press another." : "Press a key or mouse button with optional modifiers.");
    }
    if (ImGui::BeginTable("shortcut bindings", 4, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("Key"); ImGui::TableSetupColumn("Alternate"); ImGui::TableSetupColumn("Controller");
        ImGui::TableHeadersRow();
        std::string group;
        for (int a = 0; a < kShortcutCount; ++a) {
            if (group != shortcut_info(a).group) {
                group = shortcut_info(a).group;
                ImGui::TableNextRow(); ImGui::TableNextColumn(); ImGui::TextUnformatted(group.c_str());
            }
            ImGui::PushID(a); ImGui::TableNextRow(); ImGui::TableNextColumn();
            const bool conflict = shortcut_conflict(m, a);
            if (conflict) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.45f, 0.3f, 1));
            ImGui::TextWrapped("%s%s", shortcut_info(a).name, conflict ? " (conflict)" : "");
            if (conflict) ImGui::PopStyleColor();
            for (int col = 0; col < 3; ++col) {
                ImGui::TableNextColumn(); ImGui::PushID(col);
                const auto& b = m.shortcuts[a];
                std::string label = col < 2 ? shortcut_key_label(b.keys[col]) :
                    b.hold ? "Hold " + std::string(pad_short_label(b.hold)) + " + " + pad_short_label(b.button) :
                    b.button ? std::string(pad_short_label(b.button)) :
                    a == kPhoto && m.pad[kScreenshot] ? std::string(pad_short_label(m.pad[kScreenshot])) + " (legacy)" : "Unbound";
                if (U.cap_action == kActionCount + a && U.cap_col == col) label = "Press...";
                if (ImGui::Button((label + "###shortcut_binding").c_str(), ImVec2(-FLT_MIN, 0)) && U.cap_action < 0) {
                    U.cap_action = kActionCount + a; U.cap_col = col; U.cap_started = now_s();
                    U.binding_capture.reset(); capture_hold = 0; g_capture_key = -2; g_shortcut_capture = true; g_capturing_keys = true;
                }
                if (binding_clear_requested(U.cap_action >= 0 || U.capture_completed)) {
                    if (col < 2) m.shortcuts[a].keys[col] = {};
                    else { m.shortcuts[a].hold = m.shortcuts[a].button = 0; if (a == kPhoto) m.pad[kScreenshot] = 0; }
                    if (settings_reachable(m)) set_current(m);
                    U.cap_action = -1; g_capturing_keys = false; capture_hold = 0;
                }
                ImGui::PopID();
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

// P6: per-controller bindings, the setup and its offer (see controller_setup_frame below)
std::mutex g_offer_mu;
std::vector<std::pair<std::string, std::string>> g_offers;  // guid, name: offers waiting for the menu
// (made on first use: a State holds a Mapping, which tests that include this file without input_map
// must not construct at start-up)
controller_setup::State& setup_state() {
    static controller_setup::State s;
    return s;
}
std::atomic<bool> g_setup_opened_menu{false};  // the offer opened Settings: closing the setup closes it
bool g_setup_capture = false;
controller_setup::Displacing g_displace;
bool g_details_open = false;
bool g_edit_controller = false;  // the Controls tab edits g_edit_guid / g_edit_name's bindings
std::string g_edit_guid, g_edit_name;
// "Bindings for" opens on the controller in use (its own bindings when it has them, input_map::
// BindingChoice); a set the user picks wins while that controller stays in use. Due again each time
// the menu opens.
input_map::BindingChoice g_binding_choice;
std::atomic<bool> g_binding_choice_due{true};  // (set where the menu opens: any thread)

int edit_index(const input_map::Mapping& m) {
    return g_edit_controller ? input_map::profile_index(m, g_edit_guid, g_edit_name) : -1;
}
input_map::Mapping edit_current() {
    const input_map::Mapping m = input_map::current();
    return input_map::view_for(m, edit_index(m));
}
void edit_set(const input_map::Mapping& view) {
    input_map::Mapping m = input_map::current();
    input_map::store_view(m, view, edit_index(m));
    input_map::set_current(m);
}

void start_capture(int a, int col) {
    g_shortcut_capture = false;
    U.cap_action = a;
    U.cap_col = col;
    U.binding_capture.reset();
    U.cap_started = now_s();
    U.cap_note.clear();
    g_capture_key = -2;
    g_capturing_keys = true;
}

void clear_binding(int a, int col) {
    input_map::Mapping m = edit_current();
    if (col == kColPad) input_map::set_pad_binding(m, a, input_map::kPadNone);
    else m.keys[a][col] = input_map::kNoKey;
    edit_set(m);
}

void apply_capture() {
    // Shortcuts owns its encoded action IDs and must receive the pending input itself.
    if (U.cap_action < 0 || U.cap_action >= input_map::kActionCount) return;
    using namespace input_map;
    input_map::Mapping m = edit_current();
    const int a = U.cap_action, colm = U.cap_col;
    int code = g_capture_key.exchange(-2);
    bool done = false;
    if (code >= 0 && colm != kColPad) {
        if (const char* r = input_map::reserved_key(code)) {
            U.cap_note = std::string("That key is used for ") + r;
            LOG("[controls] %s: %s refused (%s)", input_map::action_label(a), input_map::key_label(code).c_str(), U.cap_note.c_str());
        } else {
            m.keys[a][colm == kColAny ? 0 : colm] = code;
            edit_set(m);
            done = true;
            LOG("[controls] %s: key %d = %s", input_map::action_label(a), (colm == kColAny ? 0 : colm) + 1, input_map::key_label(code).c_str());  // #844
        }
    }
    if (!done) {
        // controller: the first input pressed clearly above its resting value (BindingCapture; one held
        // at the start counts once let go and pressed again) (controller slots); for a key slot, any
        // controller input (B too) cancels
        const int pressed = U.binding_capture.poll(U.values);
        if (pressed > 0) {
            if ((colm == kColPad || colm == kColAny) && is_virtual(a)) {
                // Jump or the moon jump on a game button: Move / Move to L1 or d-pad down / Take off
                if (controller_setup::bind_or_ask(g_displace, m, a, pressed)) edit_set(m);
            } else if (colm == kColPad || colm == kColAny) {
                set_pad_binding(m, a, pressed);
                edit_set(m);
                LOG("[controls] %s: controller = %s", input_map::action_label(a), input_map::pad_label(pressed));
            }
            done = true;  // (key slots: any controller input cancels)
            g_pad_b_used = true;  // issue #111: the input just assigned (B too) does not also close the menu this frame
        }
    }
    if (!done && now_s() - U.cap_started > 8) done = true;  // nothing pressed: give up
    if (done) {
        U.capture_completed = true;
        U.cap_action = -1;
        g_capturing_keys = false;
    }
}

std::string summary(const input_map::Mapping& m, int a) {
    std::string out;
    for (int k : m.keys[a])
        if (k != input_map::kNoKey) out += (out.empty() ? "" : "  -  ") + input_map::key_label(k);
    if (m.pad[a] != input_map::kPadNone) out += (out.empty() ? "controller " : "  -  controller ") + std::string(input_map::pad_label(m.pad[a]));
    return out.empty() ? "not bound" : out;
}

// the table (List view)
void controls_list(input_map::Mapping& m, float h) {
    if (ImGui::BeginTable("map", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchSame,
                          ImVec2(0, h))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Wii U input", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableSetupColumn("Key");
        ImGui::TableSetupColumn("Key 2");
        ImGui::TableSetupColumn("Controller");
        ImGui::TableHeadersRow();
        for (int a = 0; a < input_map::kScreenshot; a++) {
            ImGui::PushID(a);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            const bool conflict = input_map::has_conflict(m, a);
            if (conflict) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.62f, 0.20f, 1.0f));
            ImGui::TextUnformatted(input_map::action_label(a));
            if (conflict) ImGui::PopStyleColor();
            for (int col = 0; col < 3; col++) {
                ImGui::TableNextColumn();
                std::string label;
                if (U.cap_action == a && (U.cap_col == col || (U.cap_col == kColAny && col != kColKey1))) label = "...";
                else if (col < 2) label = m.keys[a][col] == input_map::kNoKey ? "-" : input_map::key_label(m.keys[a][col]);
                else label = m.pad[a] == input_map::kPadNone ? "-" : input_map::pad_label(m.pad[a]);
                label += "##c" + std::to_string(col);
                if (ImGui::Button(label.c_str(), ImVec2(-FLT_MIN, 0)) && U.cap_action < 0) start_capture(a, col);
                if (binding_clear_requested(U.cap_action >= 0 || U.capture_completed))
                    clear_binding(a, col);
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

// ---------------------------------------------------------------- gyro (motion/motion.h)
void save_gyro(const motion::Settings& g) {
    hostui::post([g] {
        motion::set_settings(g);
        for (const char* k : motion::kKeys) hostui::set(k, motion::value_of(g, k));
    });
}
void load_gyro() {
    std::vector<std::pair<std::string, std::string>> saved;
    std::string v;
    for (const char* k : motion::kKeys)
        if (hostui::get(k, v)) saved.emplace_back(k, v);
    motion::set_settings(motion::from_saved(saved));
}
// the Gyro dialog (Controls > Controller > Gyro..., gyro_popup.h): what it changes is saved at once
void gyro_window(bool& open) {
    motion::Settings g = motion::settings(), before = g;
    const bool back = navigation_pressed(input_map::menu_input(input_map::kB));
    if (gyro::dialog(open, g, back)) g_pad_b_used = true;  // B closed the dialog: the menu stays open
    open = false;
    if (!(g == before)) save_gyro(g);
}

// ---------------------------------------------------------------- controllers (P6 of the controls plan)
// The controller setup (controller_setup.h) and its offer on a new controller's first press, Controller
// details (controller_details.h), Jump anywhere and the moon jump on inputs of their own, and which
// bindings the Controls tab edits: the shared ones, or one controller's own (input_map profiles).
// Idea from the GreenNaugahyde Android fork, reimplemented.
// the connected controller a setup is for: the one being edited, else the one in use, else the first
bool setup_target(std::string& guid, std::string& name) {
    const auto list = controller_details::ordered(input::controllers());
    if (g_edit_controller) {
        guid = g_edit_guid;
        name = g_edit_name;
        return true;
    }
    for (const auto& c : list)
        if (!c.is_virtual) {
            guid = c.guid;
            name = c.name;
            return true;
        }
    return false;
}

const input::ControllerInfo* find_controller(const std::vector<input::ControllerInfo>& list, const std::string& guid,
                                             const std::string& name) {
    for (const auto& c : list)
        if (!c.is_virtual && c.guid == guid && c.name == name) return &c;
    for (const auto& c : list)
        if (!c.is_virtual && ((!guid.empty() && c.guid == guid) || c.name == name)) return &c;
    return nullptr;
}

// Settings' frame: the setup and its offer, over any tab
void controller_setup_frame() {
    using namespace controller_setup;
    if (!setup_state().active() && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
        std::lock_guard<std::mutex> lk(g_offer_mu);
        if (!g_offers.empty()) {
            const auto [guid, name] = g_offers.front();
            g_offers.erase(g_offers.begin());
            if (input_map::setup_offer_due(input_map::current(), guid, name, false)) setup_state().begin(guid, name, true);
        }
    }
    if (!setup_state().active()) return;
    static std::vector<input::ControllerInfo> list;
    list = input::controllers();
    const input::ControllerInfo* pad = find_controller(list, setup_state().guid, setup_state().name);
    input_map::FaceLabel labels[4];
    for (int i = 0; i < 4; i++) labels[i] = pad ? input_map::FaceLabel(pad->labels[i]) : input_map::FaceLabel::kUnknown;
    Io io;
    io.values = pad && int(pad->values.size()) >= input_map::kPadCount ? pad->values.data() : nullptr;
    io.labels = labels;
    io.now = now_s();
    io.back = !setup_state().takes_controller() && navigation_pressed(input_map::menu_input(input_map::kB));
    const Answer a = frame(setup_state(), input_map::current(), io);
    if (io.back) g_pad_b_used = true;  // B answered the setup: the menu stays open
    // its own steps take the controller: no shortcut (hold Select closes the menu) while they run
    if (setup_state().takes_controller() != g_setup_capture) {
        g_setup_capture = setup_state().takes_controller();
        external_binding_capture(g_setup_capture);
    }
    if (a == Answer::kDone) {
        input_map::set_current(setup_state().result.mapping);
        LOG("[input] controller setup: %s has its own bindings%s", setup_state().name.c_str(),
            setup_state().result.jump_on ? "; Jump anywhere on" : "");
        if (setup_state().result.jump_on && !mods::jump_anywhere()) hostui::post([] { mods::manager::set_enabled("jump-anywhere", true); });
        g_edit_controller = true;  // the Controls tab shows what was made
        g_edit_guid = setup_state().guid;
        g_edit_name = setup_state().name;
        g_binding_choice_due = false;
    } else if (a == Answer::kNeverAsk) {
        input_map::Mapping m = input_map::current();
        m.setup_declined.push_back(input_map::controller_key(setup_state().guid, setup_state().name));
        input_map::set_current(m);
    }
    if (a != Answer::kNone && !setup_state().active() && g_setup_opened_menu.exchange(false)) {
        if (a != Answer::kDone) set_open(false, OpenReason::API);  // back to the game (after Done: Controls stays)
    }
    if (!setup_state().active() && g_setup_capture) {
        g_setup_capture = false;
        external_binding_capture(false);
    }
}

// The first-start question (controls plan P8; touch_style.h ask_first_start): "Use the new touch controls?",
// once, over the game's first pictures on a touch device. Test aid on the Mac: WWHD_TEST_TOUCH_QUESTION=1 asks it
// there (never answered by the test: an answer is saved) and takes a screenshot of it.
std::atomic<bool> g_touch_question{false}, g_question_opened_menu{false};
void touch_question_check(bool open) {
    static bool decided = false;
    if (decided || render::frame_count() < 120) return;  // (the game's first pictures are up)
#if defined(__ANDROID__) && defined(WWHD_VR)
    // not in a VR session (no touch screen is seen there), nor while one is still starting: asked later, in phone mode
    if (gfx::touch_hidden_for_vr() || (vr::wanted() && vr::status().empty())) return;
#endif
    decided = true;
#ifdef __ANDROID__
    // test runs (WWHD_NO_HOST_INPUT, e.g. tools/android/bench_phone.py) read no settings.ini, so the question
    // would open Settings over every run; they skip it unless the test asks for it
    const bool touch = !getenv("WWHD_NO_HOST_INPUT") || getenv("WWHD_TEST_TOUCH_QUESTION");
#else
    const bool touch = getenv("WWHD_TEST_TOUCH_QUESTION") != nullptr;
#endif
    if (!touch_style::ask_first_start(touch, gfx::g_touch_controls.load(), touch_options::style_saved(), touch_options::first_start_asked()))
        return;
    LOG("[touch] first start: asking which touch controls to use");
    g_touch_question = true;
    if (!open) {
        g_question_opened_menu = true;
        set_open(true, OpenReason::API);
    }
}
void touch_question_frame() {
    if (!g_touch_question.load()) return;
    const bool back = navigation_pressed(input_map::menu_input(input_map::kB));
    const touch_question::Answer answer = touch_question::frame(back);
    if (back) g_pad_b_used = true;
    static int test_frames = 0;
    if (getenv("WWHD_TEST_TOUCH_QUESTION") && ++test_frames == 30) screenshot::request();
    if (answer == touch_question::kNone) return;
    const bool flexible = answer == touch_question::kNew;
    hostui::post([flexible] { touch_options::answer_first_start(flexible); });
    LOG("[touch] first start: %s touch controls", flexible ? "the new (Flexible)" : "the classic");
    g_touch_question = false;
    if (g_question_opened_menu.exchange(false)) set_open(false, OpenReason::API);
}

// ---- the iPhone GamePad (remote_pad.h): its section in Controls and the pairing dialog
std::atomic<bool> g_pairing_opened_menu{false};  // the dialog opened the menu: it closes it again

// Settings' frame, over any tab: a phone waits for its code. Closes by itself once the phone paired
// (or the code expired); "Don't pair" (or the X, a tap outside, Esc, B) refuses it.
void remote_pad_pairing_frame() {
    constexpr const char* kTitle = "Pair an iPhone##remotepad";
    const auto code = remote_pad::pairing_code();
    const bool open_now = ImGui::IsPopupOpen(kTitle);
    if (!code && !open_now) {
        if (g_pairing_opened_menu.exchange(false)) set_open(false, OpenReason::API);  // paired: back to the game
        return;
    }
    if (!popup::begin(kTitle, code && !open_now)) return;
    const bool back = navigation_pressed(input_map::menu_input(input_map::kB));
    const bool dismissed = popup::dismissed(back);
    if (dismissed && back) g_pad_b_used = true;
    if (!code) {
        ImGui::CloseCurrentPopup();
        popup::end();
        return;
    }
    ImGui::PushTextWrapPos(popup::wrap_pos(28));
    ImGui::TextWrapped("%s wants to be the GamePad. Type this code in the GamePad app on the phone:",
                       code->device.empty() ? "An iPhone" : code->device.c_str());
    ImGui::Spacing();
    ImGui::PushFont(nullptr, ImGui::GetFontSize() * 2.4f);  // the code, large enough to read from the couch
    ImGui::Text("%03u %03u", code->code / 1000, code->code % 1000);
    ImGui::PopFont();
    ImGui::Spacing();
    note("Pair only a phone you know: it will play the game. The code works for 2 minutes and 3 tries.");
    ImGui::PopTextWrapPos();
    if (ImGui::Button("Don't pair") || dismissed) {
        LOG("[remote pad] pairing refused");
        remote_pad::refuse_pairing();
        ImGui::CloseCurrentPopup();
    }
    popup::end();
}

// Controls > iPhone GamePad
void remote_pad_section() {
    heading("iPhone GamePad");
    bool v;
    if (check("Use an iPhone as the GamePad", remote_pad::enabled(), &v, !remote_pad::env_forced())) {
        remote_pad::set_enabled(v);
        hostui::post([v] { hostui::set("remotePad", v ? "1" : "0"); });
    }
    help("The GamePad app on an iPhone on this Wi-Fi network shows the GamePad screen and plays its sound; "
         "the controller attached to the phone, its touch screen and its gyro (Gyro: Device gyro) play the "
         "game. The first time, the phone pairs with a code shown here.");
    if (remote_pad::env_forced()) note("WWHD_REMOTE_PAD keeps it on.");
    const remote_pad::Status st = remote_pad::status();
    if (st.connected) {
        std::string what = st.video ? "the GamePad screen" : "no picture";
        what += st.audio ? " and sound" : "";
        note("Connected: %s%s%s (%s).", st.device.c_str(), st.controller.empty() ? "" : " with ",
             st.controller.c_str(), what.c_str());
    } else if (st.listening) {
        note("Waiting for the phone: open GamePad on the iPhone (UDP port %u).", (unsigned)st.port);
    }
    if (const size_t n = remote_pad::paired_phones()) {
        note("%zu paired phone%s.", n, n == 1 ? "" : "s");
        flow::next(flow::button("Forget paired phones"));
        if (ImGui::Button("Forget paired phones")) remote_pad::forget_paired_phones();
        help("Every phone pairs again with a code. A connected phone stays connected until it leaves.");
    }
}

void start_controller_setup(const std::string& guid, const std::string& name) {
    setup_state().begin(guid, name, false);
}

// Controls profile chooser, with optional setup and controller-details actions.
void controller_row(bool tools = true) {
    const input_map::Mapping cur = input_map::current();
    const auto connected = controller_details::ordered(input::controllers());
    const auto entries = input_map::binding_targets(cur, connected);
    std::string active_guid, active_name;
    input_map::active_controller(active_guid, active_name);
    if (U.cap_action < 0 && g_binding_choice_due.exchange(false)) {  // the page opens on the controller in use
        bool own = false;
        std::string guid, name;
        if (g_binding_choice.open(cur, active_guid, active_name, own, guid, name)) {
            g_edit_controller = own;
            g_edit_guid = guid;
            g_edit_name = name;
        }
    }
    if (g_edit_controller) { // still listed (connected or with bindings of its own)?
        bool listed = false;
        for (const auto& e : entries)
            listed |= e.guid == g_edit_guid && e.name == g_edit_name;
        if (!listed)
            g_edit_controller = false;
    }
    const bool own = g_edit_controller && edit_index(cur) >= 0;
    const std::string preview =
        !g_edit_controller ? std::string("All controllers") : g_edit_name + (own ? " (its own)" : " (shared)");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Bindings for");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(
        std::min(ImGui::GetFontSize() * 16, std::max(ImGui::GetFontSize() * 8, ImGui::GetContentRegionAvail().x)));
    if (ImGui::BeginCombo("##bindings_for", preview.c_str())) {
        if (selectable("All controllers (shared)", !g_edit_controller)) {
            g_edit_controller = false;
            g_binding_choice.choose(active_guid, active_name);
        }
        for (size_t i = 0; i < entries.size(); i++) {
            const auto& e = entries[i];
            const bool has = input_map::profile_index(cur, e.guid, e.name) >= 0;
            const std::string label = e.name + (has ? " - its own buttons" : " - the shared buttons") +
                                      (e.connected ? "" : " (not connected)") + "##pad" + std::to_string(i);
            if (selectable(label.c_str(), g_edit_controller && e.guid == g_edit_guid && e.name == g_edit_name)) {
                g_edit_controller = true;
                g_edit_guid = e.guid;
                g_edit_name = e.name;
                g_binding_choice.choose(active_guid, active_name);
            }
        }
        ImGui::EndCombo();
    }
    help("Each controller can keep its own buttons (Set up controller makes them). The others use the shared "
         "ones. The options here edit the bindings chosen here; the keyboard is always shared.");
    if (tools) {
        if (g_edit_controller) {
            const char* label = own ? "Use the shared buttons" : "Give it its own buttons";
            flow::next(flow::button(label));
            if (ImGui::Button(label)) {
                input_map::Mapping m = cur;
                if (own)
                    input_map::remove_profile(m, input_map::profile_index(m, g_edit_guid, g_edit_name));
                else
                    input_map::ensure_profile(m, g_edit_guid, g_edit_name);
                input_map::set_current(m);
            }
        }
        std::string guid, name;
        const bool target = setup_target(guid, name);
        flow::next(flow::button("Set up controller..."));
        ImGui::BeginDisabled(!target);
        if (ImGui::Button("Set up controller..."))
            start_controller_setup(guid, name);
        ImGui::EndDisabled();
        help(target ? "Face buttons by position or by letters, where Jump anywhere goes, and a Try it screen."
                    : "Connect a controller to set it up.");
        flow::next(flow::button("Controller details..."));
        if (ImGui::Button("Controller details..."))
            g_details_open = true;
        help("What the system reports about each connected controller: IDs, battery, motors, sensors, buttons, axes.");
    }
    // the shared bindings while the controller in use plays with its own: edits here don't reach it
    if (!own) {
        const std::string notice = input_map::shared_view_notice(cur, active_guid, active_name);
        if (!notice.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.62f, 0.20f, 1.0f));
            ImGui::TextWrapped("%s", notice.c_str());
            ImGui::PopStyleColor();
        }
    }
}

// Slow walk (issue #626): hold its input and the left stick (keys or a controller) walks at a share of
// its tilt. Its own line under the jumps: a controller input and a key, and the share.
void slow_walk_row(const input_map::Mapping& m) {
    using namespace input_map;
    ImGui::PushID("slowwalk");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Slow walk (hold)");
    for (int col : {(int)kColPad, (int)kColKey0}) {
        std::string label = U.cap_action == kSlowWalk && (U.cap_col == col || U.cap_col == kColAny) ? std::string("Press...")
                          : col == kColPad ? (m.pad[kSlowWalk] == kPadNone ? std::string("-") : std::string(pad_short_label(m.pad[kSlowWalk])))
                                           : (m.keys[kSlowWalk][0] == kNoKey ? std::string("-") : key_short_label(m.keys[kSlowWalk][0]));
        label += "##s" + std::to_string(col);
        flow::next(flow::button(label.c_str()));
        if (ImGui::Button(label.c_str()) && U.cap_action < 0) start_capture(kSlowWalk, col);
        if (binding_clear_requested(U.cap_action >= 0 || U.capture_completed)) clear_binding(kSlowWalk, col);
        help(col == kColPad ? "Controller input: press to change. A button the game uses asks what happens to its use."
                            : "Key: press to change.");
    }
    float share = std::round(m.slow_walk_share * 100.0f);
    const float width = flow::item_width(ImGui::GetFontSize() * 9, "Speed", ImGui::GetFontSize() * 6);
    flow::next(flow::labeled(width, "Speed"));
    ImGui::SetNextItemWidth(width);
    if (ImGui::SliderFloat("Speed", &share, kMinSlowWalk * 100.0f, kMaxSlowWalk * 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp)) {
        input_map::Mapping e = edit_current();
        e.slow_walk_share = std::clamp(std::round(share) / 100.0f, kMinSlowWalk, kMaxSlowWalk);
        edit_set(e);
    }
    help("While the slow walk's input is held, the left stick (keys or a controller) moves Link at this share "
         "of its tilt: a full tilt walks instead of running. Unbound by default.");
    ImGui::PopID();
}

// Menu confirm / Menu back (issue #858): the menus' A and B on inputs of their own, outside play only (the
// title, file select, menus, talks, choices and this overlay). Unbound ("as A" / "as B"): A and B's inputs.
void menu_rows(const input_map::Mapping& m) {
    using namespace input_map;
    for (int a : {(int)kMenuConfirm, (int)kMenuBack}) {
        ImGui::PushID(a);
        if (a == kMenuBack) flow::next(flow::text(action_label(a)), 24);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(action_label(a));
        const char* same = a == kMenuConfirm ? "as A" : "as B";
        // unbound, it may have the other one's swapped input (input_map::menu_pads): shown as "(swap)"
        const int i = a == kMenuConfirm ? 0 : 1;
        const int pad = menu_pads(m.pad)[i], key = menu_keys(m)[i][0];
        for (int col : {(int)kColPad, (int)kColKey0}) {
            std::string label = U.cap_action == a && (U.cap_col == col || U.cap_col == kColAny) ? std::string("Press...")
                              : col == kColPad ? (m.pad[a] != kPadNone ? std::string(pad_short_label(m.pad[a]))
                                                  : pad != kPadNone  ? std::string(pad_short_label(pad)) + " (swap)"
                                                                     : std::string(same))
                                               : (m.keys[a][0] != kNoKey ? key_short_label(m.keys[a][0])
                                                  : key != kNoKey        ? key_short_label(key) + " (swap)"
                                                                         : std::string(same));
            label += "##m" + std::to_string(col);
            flow::next(flow::button(label.c_str()));
            if (ImGui::Button(label.c_str()) && U.cap_action < 0) start_capture(a, col);
            if (binding_clear_requested(U.cap_action >= 0 || U.capture_completed)) clear_binding(a, col);
            help(a == kMenuConfirm
                     ? "Confirms in menus, talks, choices, the title and file select and in Settings, instead of A. "
                       "Link's A in play stays as bound. Unbound (\"as A\"): A's inputs confirm, as before. "
                       "Right-click or X clears it."
                     : "Goes back in menus, talks, choices, the title and file select and in Settings, instead of B. "
                       "Link's B (the sword) in play stays as bound. Unbound (\"as B\"): B's inputs go back, as before. "
                       "Right-click or X clears it.");
        }
        ImGui::PopID();
    }
}

// Jump anywhere, the moon jump and the slow walk: their own inputs (they never press the game's L)
void jump_row(const input_map::Mapping& m) {
    using namespace input_map;
    for (int a : {(int)kJump, (int)kMoonJump}) {
        ImGui::PushID(a);
        if (a == kMoonJump) flow::next(flow::text("Moon jump"), 24);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(a == kJump ? "Jump anywhere" : "Moon jump");
        for (int col : {(int)kColPad, (int)kColKey0}) {
            std::string label = U.cap_action == a && (U.cap_col == col || U.cap_col == kColAny) ? std::string("Press...")
                              : col == kColPad ? (m.pad[a] == kPadNone ? std::string("-") : std::string(pad_short_label(m.pad[a])))
                                               : (m.keys[a][0] == kNoKey ? std::string("-") : key_short_label(m.keys[a][0]));
            label += "##j" + std::to_string(col);
            flow::next(flow::button(label.c_str()));
            if (ImGui::Button(label.c_str()) && U.cap_action < 0) start_capture(a, col);
            if (binding_clear_requested(U.cap_action >= 0 || U.capture_completed)) clear_binding(a, col);
            help(col == kColPad ? "Controller input: press to change. A button the game uses asks what happens to its use."
                                : "Key: press to change.");
        }
        ImGui::PopID();
    }
    if (!mods::jump_anywhere() || !mods::infinite(mods::kMoonJump)) {
        flow::next(flow::text(mods::jump_anywhere() ? "(moon jump: Mods > Cheats)" : "(off: Mods > Jump anywhere)"));
        ImGui::TextDisabled("%s", mods::jump_anywhere() ? "(moon jump: Mods > Cheats)" : "(off: Mods > Jump anywhere)");
    }
    slow_walk_row(m);
    menu_rows(m);
}

// The item ring (mods/item_ring.h): hold X, Y or R to pick an item. One switch (on for touch by default,
// off for controllers: it holds a tap back for a moment), the game's pace while it is open, and the item
// buttons' names. Each applies at once.
void item_ring_rows() {
    ImGui::PushID("itemring");
    auto row = [](const char* title, int cur, std::initializer_list<const char*> labels, void (*set)(int)) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(title);
        int i = 0;
        for (const char* l : labels) {
            flow::next(flow::check(l));
            if (radio(l, cur == i)) hostui::post([set, i] { set(i); });
            i++;
        }
    };
    row("Item ring", mods::item_ring_mode(), {"Off", "Touch only", "Touch and controllers"}, mods::set_item_ring_mode);
    help("Hold X, Y or R in play: a ring of your items opens. Tilt the left stick (or slide the finger) to an "
         "item and let go: it goes on that button. Bags open as rings of their contents, the Wind Waker "
         "conducts at once, on the boat the ring has the cannon and the salvage arm, and the empty entry "
         "leaves the button empty. A short press still uses the item, a moment (0.2 s) later. Touch only "
         "(default): with a controller the buttons stay as in the game.");
    ImGui::BeginDisabled(mods::item_ring_mode() == 0);
    row("While the ring is open", mods::item_ring_pace(), {"Normal", "Slow motion", "Paused"}, mods::set_item_ring_pace);
    help("What the game does while you pick: runs on, runs at a third of its speed (default), or stands still "
         "(the game's own pause, as when a strong hit lands).");
    ImGui::EndDisabled();
    row("Item button names", mods::item_button_names(), {"X Y R", "A1 A2 A3", "Automatic"}, mods::set_item_button_names);
    help("The item buttons' names in the item ring, on the game's HUD and the GamePad's item slots. Automatic "
         "(default): A1, A2, A3 while you play by touch, else X, Y, R as in the game.");
    ImGui::PopID();
}

// camera extras (mods/steer.cpp): each applies at once
void camera_extra_rows() {
    bool v;
    int mode = mods::steer_mode();
    if (combo("Walking direction", &mode, "Follows the camera (as the game)\0Kept while you turn the camera\0Kept while the stick is held\0"))
        hostui::post([mode] { mods::set_steer_mode(mode); });
    help("Turning the camera while Link walks turns him with it in the game. Kept: he walks on the way you pushed "
         "the stick until you move the stick. \"While you turn the camera\" keeps only your own turns; the camera "
         "following by itself still turns him.");
    if (mods::steer_mode() == 0) ImGui::BeginDisabled();
    if (check("Camera swings behind Link", mods::camera_swing(), &v)) hostui::post([v] { mods::set_camera_swing(v); });
    help("While Link runs and you leave the camera alone for a second, it turns slowly to look over his shoulder.");
    if (mods::steer_mode() == 0) ImGui::EndDisabled();
    if (check("Direct camera as fast on the boat", mods::direct_boat_speed(), &v)) hostui::post([v] { mods::set_direct_boat_speed(v); });
    help("With Direct camera enabled, the right stick turns the camera as fast while sailing as on foot.");
#ifdef __ANDROID__
    if (check("Pinch changes the field of view", mods::pinch_fov_on(), &v)) hostui::post([v] { mods::set_pinch_fov_on(v); });
    help("Two fingers on the picture: apart for a closer view, together for a wider one (Graphics' field of view).");
#endif
}
// talks, answers and shops by touch or mouse, hold to go on (mods/touch_talk.cpp): each applies at once
void talk_rows() {
    bool v;
#ifdef __ANDROID__
    const char* by = "Talks, answers and shops by touch";
    const char* how = "Tap the picture to go on in a talk, or hold a finger on it to go on by itself. Tap an "
                      "answer to choose it, a shop's item to look at it and again to ask its price; buying "
                      "always needs a tap on the question's answer. Drag for the auction's bid and the wind's "
                      "direction.";
#else
    const char* by = "Talks, answers and shops by mouse";
    const char* how = "Click the picture to go on in a talk, or hold the button down to go on by itself. Click an "
                      "answer to choose it, a shop's item to look at it and again to ask its price; buying "
                      "always needs a click on the question's answer. Drag for the auction's bid and the wind's "
                      "direction.";
#endif
    if (check(by, mods::touch_talk_on(), &v)) hostui::post([v] { mods::set_touch_talk_on(v); });
    help(how);
    if (check("Hold A to go on in talks", mods::pad_hold_a_on(), &v)) hostui::post([v] { mods::set_pad_hold_a_on(v); });
    help("With a controller: keep A held in a talk and the text goes on by itself each time it waits. "
         "It stops at every question, which waits for a new press.");
    if (check("Fast forward while a talk is held", mods::talk_hold_ff_on(), &v)) hostui::post([v] { mods::set_talk_hold_ff_on(v); });
    help("A talk held to go on (finger, mouse or A) also runs faster, as the fast forward button does.");
}
// Keep automatic-resolution hints beside their choices when there is room.
void controls_resolved_note(const std::string& text) {
    flow::next(flow::text(text.c_str()));
    ImGui::TextDisabled("%s", text.c_str());
}

void controls_bindings_page(input_map::Mapping& m, bool pro) {
    controller_row();
    m = edit_current();
    const bool compact = ImGui::GetContentRegionAvail().x < 900;
    bool list_view = U.list_view || compact;
    ImGui::BeginDisabled(compact);
    if (ImGui::Checkbox("List view", &list_view))
        U.list_view = list_view;
    ImGui::EndDisabled();
    help(compact ? "The list keeps every binding readable in this window. Widen it to use the controller drawing."
                 : "A plain table of all inputs instead of the controller drawing.");
    jump_row(m);
    // status line: capture prompt > note > hovered input > duplicates > help
    std::string status;
    ImVec4 sc(0.70f, 0.78f, 0.84f, 1.0f);
    if (U.cap_action >= 0) {
        sc = ImVec4(1.0f, 0.85f, 0.35f, 1.0f);
        status = std::string(input_map::action_label(U.cap_action)) + ": " +
                 (U.cap_col == kColPad   ? "press a controller button or stick direction (the next input is recorded)"
                  : U.cap_col == kColAny ? "press a key, mouse button or controller button (the next input is recorded)"
                                         : "press a key or mouse button (the next input is recorded)");
    } else if (!U.cap_note.empty()) {
        status = U.cap_note;
    } else if (U.hover_action >= 0) {
        status = std::string(input_map::action_label(U.hover_action)) + "  -  " + summary(m, U.hover_action) +
                 ".  A / Enter / click: rebind; X / Delete / right-click: clear.";
    } else if (int n = input_map::conflict_count(m)) {
        sc = ImVec4(1.0f, 0.62f, 0.20f, 1.0f);
        status = std::to_string(n) + " input(s) are bound to more than one action (orange).";
    } else {
        status = "Select a controller button or a binding to change it. Changes are saved automatically.";
    }
    // The drawing owns a full page. Reserve the actual wrapped status height.
    const float bottom = ImGui::CalcTextSize(status.c_str(), nullptr, false, ImGui::GetContentRegionAvail().x).y +
                         ImGui::GetStyle().ItemSpacing.y;
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const bool use_list = U.list_view || compact;
    const float h = std::max(use_list ? ImGui::GetFrameHeightWithSpacing() * 3 : 360.0f, avail.y - bottom);
    U.hover_action = -1;
    if (use_list) {
        controls_list(m, h);
    } else {
        ControlsView cv;
        cv.m = m;
        cv.pro = pro;
        cv.cap_action = U.cap_action;
        cv.cap_col = U.cap_col;
        static float live[input_map::kPadCount];
        std::copy(std::begin(U.values), std::end(U.values), live);
        test_pad(live);
        cv.pad = live;
        cv.t = now_s();
        // live display: pressed inputs and stick deflection through the current mapping, from the raw
        // host state (as the Controls window's poll; camera inversion left out)
        static bool keys[256];
        for (int i = 0; i < 256; i++)
            keys[i] = g_held_keys[i].load(std::memory_order_relaxed);
        cv.keys = keys;
        for (int a = 0; a < input_map::kScreenshot; a++) {
            float x = 0;
            for (int key : m.keys[a])
                if (key != input_map::kNoKey && keys[key])
                    x = 1;
            if (int p = m.pad[a]; p != input_map::kPadNone)
                x = std::max(x, live[p]);
            cv.act[a] = x;
        }
        input::PadState ks = input_map::keyboard_state(m, keys), cs = input_map::controller_state(m, live);
        const bool kl = ks.lx || ks.ly, kr = ks.rx || ks.ry;
        cv.stick[0][0] = kl ? ks.lx : cs.lx;
        cv.stick[0][1] = kl ? ks.ly : cs.ly;
        cv.stick[1][0] = kr ? ks.rx : cs.rx;
        cv.stick[1][1] = kr ? ks.ry : cs.ry;
        draw_controls(cv, avail.x, h);
        U.hover_action = cv.hover_action;
        if (cv.start_action >= 0)
            start_capture(cv.start_action, cv.start_col);
        if (cv.clear_action >= 0)
            clear_binding(cv.clear_action, cv.clear_col);
    }
    ImGui::PushStyleColor(ImGuiCol_Text, sc);
    ImGui::TextWrapped("%s", status.c_str());
    ImGui::PopStyleColor();
}

void controls_controller_page(input_map::Mapping& m, bool pro) {
    bool v;
    auto disabled_after = controls_resolved_note;
    controller_row(false);
    m = edit_current();
    heading("Wii U controller");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Keyboard and controllers act as");
    flow::next(flow::check("Wii U GamePad"));
    // the choice is saved (issue #26: every start went back to the GamePad and showed its screen)
    if (radio("Wii U GamePad", !pro))
        hostui::post([] {
            hostui::set_pro_controller(false);
            hostui::set("proController", "0");
        });
    flow::next(flow::check("Wii U Pro Controller"));
    if (radio("Wii U Pro Controller", pro))
        hostui::post([] {
            hostui::set_pro_controller(true);
            hostui::set("proController", "1");
        });
    heading("Face-button layout");
    // face-button preset (issue #78): which host face buttons drive A/B/X/Y
    const input_map::FaceLayout fl = input_map::face_layout(m);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Face buttons");
    flow::next(flow::check(input_map::face_layout_label(input_map::FaceLayout::kPosition)));
    if (radio(input_map::face_layout_label(input_map::FaceLayout::kPosition),
              !m.face_auto && !m.preset.gamecube && fl == input_map::FaceLayout::kPosition)) {
        input_map::apply_face_layout(m, input_map::FaceLayout::kPosition);
        edit_set(m);
    }
    flow::next(flow::check(input_map::face_layout_label(input_map::FaceLayout::kLabels)));
    if (radio(input_map::face_layout_label(input_map::FaceLayout::kLabels),
              !m.face_auto && !m.preset.gamecube && fl == input_map::FaceLayout::kLabels)) {
        input_map::apply_face_layout(m, input_map::FaceLayout::kLabels);
        edit_set(m);
    }
    if (input_map::automatic_face_available(g_edit_controller)) {
        flow::next(flow::check("automatic"));
        if (radio("automatic", m.face_auto)) {
            input_map::set_face_auto(m, true);
            edit_set(m);
        }
    }
    help("Which physical button does each Wii U action. By position: right is A, bottom B, "
         "top X and left Y. By label: A does A, B does B, X does X and Y does Y. Automatic "
         "reads the connected pad's labels. The Prompts page chooses how those buttons "
         "look in the game. Only the four face bindings change.");
    if (m.face_auto) {
        disabled_after(std::string("Using ") + input_map::face_layout_label(fl));
    } else if (!m.preset.gamecube && fl == input_map::FaceLayout::kCustom) {
        disabled_after("Custom bindings");
    }
    bool legacy_gc_faces = false;
    std::string gc_guid = g_edit_guid, gc_name = g_edit_name;
    if (!g_edit_controller)
        input_map::active_controller(gc_guid, gc_name);
    for (const auto& c : input::controllers())
        if (c.guid == gc_guid && c.name == gc_name)
            legacy_gc_faces = input_map::legacy_gamecube_faces(c);
    flow::next(flow::check("GameCube"));
    if (radio("GameCube", m.preset.gamecube)) {
        // A selected controller gets its own profile before applying the preset.
        if (g_edit_controller) {
            auto all = input_map::current();
            const int index = input_map::ensure_profile(all, g_edit_guid, g_edit_name);
            auto view = input_map::view_for(all, index);
            input_map::apply_gamecube(view, legacy_gc_faces);
            input_map::store_view(all, view, index);
            input_map::set_current(all);
        } else {
            input_map::apply_gamecube(m, legacy_gc_faces);
            edit_set(m);
        }
    }
    help("GameCube: A action, B sword, X/Y/Z items, L target, R shield (25% travel). Start opens "
         "items/map; Start + up looks in first person, + down is Minus, + left is L, + right opens "
         "Settings. D-pad up conducts; left/right keep HD's ship controls. Previous bindings are retained.");
    flow::next(flow::button("Restore previous controller bindings"));
    ImGui::BeginDisabled(!m.preset.saved);
    if (ImGui::Button("Restore previous controller bindings")) {
        input_map::restore_pad_preset(m);
        edit_set(m);
    }
    ImGui::EndDisabled();
    heading("Sticks, vibration and gyro");
    // Device tuning (controls_options.h) wraps in a narrow window.
    controls_options::Values o;
    o.deadzone = m.deadzone;
    o.invert_camera_y = m.invert_camera_y;
    o.invert_camera_x = m.invert_camera_x;
    o.invert_x_available = mods::invert_camera_x_available();
    o.rumble = rumble::enabled();
    o.rumble_available = input::has_rumble();
#ifdef __ANDROID__
    o.phone_vibration = phone_rumble::choice.load();
#endif
    static bool gyro_open = false;
    const motion::Settings gs = motion::settings();
    const std::string gyro_label =
        std::string("Gyro: ") + (gs.source == motion::kOff ? "off" : motion::source_label(gs.source)) + "...";
    o.gyro_label = gyro_label.c_str();
    o.range[0] = m.left_range;
    o.range[1] = m.right_range;
    o.range_min = input_map::kMinStickRange;
    o.range_max = input_map::kMaxStickRange;
    const unsigned changed = controls_options::draw(o);
    if (changed & (controls_options::kDeadzone | controls_options::kInvert | controls_options::kRangeLeft |
                   controls_options::kRangeRight)) {
        m.deadzone = o.deadzone;
        m.invert_camera_y = o.invert_camera_y;
        m.invert_camera_x = o.invert_camera_x;
        m.left_range = o.range[0];
        m.right_range = o.range[1];
        edit_set(m);
    }
    if (changed & controls_options::kRumble) {
        const bool on = o.rumble;
        rumble::set_enabled(on);
        hostui::post([on] { game_settings::set_rumble(on); });
    }
#ifdef __ANDROID__
    if (changed & controls_options::kPhone) {
        const int phone = o.phone_vibration;
        phone_rumble::choice = static_cast<phone_rumble::Mode>(phone);
        hostui::post([phone] { hostui::set("phoneRumble", std::to_string(phone)); });
    }
#endif
    if (changed & controls_options::kGyro)
        gyro_open = true;
    gyro_window(gyro_open);
    if (changed & controls_options::kReset) {
        // the bindings shown: the shared ones (controllers keep their own) or this controller's
        input_map::Mapping d = input_map::Mapping::defaults();
        if (edit_index(input_map::current()) >= 0) {
            d = edit_current();
            d.pad = input_map::Mapping::defaults().pad;
        }
        edit_set(d);
    }
#ifdef __ANDROID__
    // a controller whose motion sensors or rumble Android doesn't hand to apps (no kernel driver)
    for (const auto& c : input::controllers()) {
        const std::string why = controller_details::missing_note(c, true);
        if (!why.empty())
            note("%s", why.c_str());
    }
#endif
    if (remote_pad::host_supported()) remote_pad_section();
    heading("Menus and background input");
    {
        const auto cur = input_map::current();
        bool v;
        if (check("Settings page in the pause menu", cur.settings_pause_page, &v)) {
            input_map::Mapping m = cur;
            m.settings_pause_page = v;
            input_map::set_current(m);
        }
        help("Show the settings page arrow in the pause menu. Esc / hold Select still opens Settings.");
        if (check("L turns the GamePad page", cur.l_turns_page, &v)) {
            input_map::Mapping m = cur;
            m.l_turns_page = v;
            input_map::set_current(m);
        }
        help("L turns the GamePad screen between Items and Map. With Jump anywhere or the moon jump on, the input "
             "they share with L (L1 by default) only jumps in play. On: it jumps and turns the page.");
    }
    if (check("File select Quit button", m.file_select_quit, &v)) {
        m.file_select_quit = v;
        edit_set(m);
    }
    help("Show a Quit button on the file selection screen. Down from Quest Log 3 (or Up from Quest Log 1) selects it\n"
         "like a Quest Log; X or a click works too.");
    if (check("Skip controller selection", m.skip_controller_selection, &v)) {
        m.skip_controller_selection = v;
        edit_set(m);
    }
    help("At the title screen, automatically choose the configured Wii U controller.");
#ifndef __ANDROID__
    // issue #267 (not on Android: the app is in front or paused there). Saved with the controls; the host
    // applies it at once (input_sdl.cpp, gfx/input.mm); beside Skip, or below it in a narrow window
    flow::next(flow::check("Controller input in the background"), 24);
    if (check("Controller input in the background", m.background_controllers, &v)) {
        m.background_controllers = v;
        edit_set(m);
    }
    help("Controllers always work while the TV or the GamePad window is in front. Turn this on to keep them\n"
         "working while another app is in front (streaming, remote play). Keyboard and mouse still need a game window in front.");
    // issue #757: Automatic leaves the button to Steam in Steam's Gaming Mode (input_map.h, input_sdl.cpp)
    int home = (int)m.home_button;
    if (combo("Home / Guide button", &home, "Automatic\0On\0Off\0")) {
        m.home_button = (input_map::Mapping::HomeButton)home;
        edit_set(m);
    }
    help("Whether the controller's Home / Guide button opens Settings (and reaches the game). Automatic: off in\n"
         "Steam's Gaming Mode (Steam Deck), where it is Steam's button; on elsewhere. Without it, hold Select\n"
         "(View) or press Esc to open Settings, or bind Settings to another button in Shortcuts.");
#endif
}

void controls_prompts_page(input_map::Mapping& m) {
    auto disabled_after = controls_resolved_note;
    m = edit_current();
    heading("In-game button prompts");
    using P = input_map::Mapping::Prompts;
    using N = input_map::Mapping::ShoulderNames;
    const input_map::PromptStyle look = input_map::prompt_style(m, input_map::pad_family(), input_map::input_device());
    ImGui::TextUnformatted("Button prompts");
    ImGui::PushID("prompts"); // "automatic" is also a face-buttons choice
    for (P p : {P::kAuto, P::kOriginal, P::kNintendo, P::kXbox, P::kPlayStation, P::kGameCube, P::kKeyboard}) {
        flow::next(flow::check(input_map::prompts_label(p)));
        if (radio(input_map::prompts_label(p), m.prompts == p)) {
            m.prompts = p;
            edit_set(m);
        }
    }
    ImGui::PopID();
    help("Keyboard / mouse shows the first bound keyboard or mouse input; M1-M5 are mouse buttons, Wh+/Wh- are wheel "
         "directions, None means unbound. Xbox and PlayStation show the button bound to each Wii U action. GameCube "
         "uses the classic coloured face buttons. Nintendo is for pads and handhelds with A printed on the right and "
         "B at the bottom; if the button printed A does what the game shows on B, switch Face buttons between by "
         "position and by label. By position on Xbox, "
         "roll shows B and sword shows A. Automatic follows what you play with: Keyboard / mouse after a bound key "
         "or mouse button, else the connected pad; a Nintendo pad keeps the game's look. By label keeps its existing automatic Xbox fallback. "
         "Original keeps the game's look. Custom bindings need four distinct face buttons; "
         "otherwise the original icons are used. A face button taken by Jump anywhere, the moon jump or "
         "Slow walk keeps the look; the moved action's prompt names the button that now carries it, and two "
         "game actions off the faces use the original icons.");
    if (m.prompts == P::kAuto) disabled_after(std::string("Using ") +
                   (look.face == input_map::FaceStyle::kPlayStation ? "PlayStation"
                    : look.face == input_map::FaceStyle::kXbox      ? "Xbox"
                    : look.face == input_map::FaceStyle::kKeyboard  ? "Keyboard / mouse"
                    : look.face == input_map::FaceStyle::kGameCube  ? "GameCube"
                                                                    : "original"));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Shoulder names");
    ImGui::PushID("shoulders");
    for (N n : {N::kAuto, N::kNintendo, N::kNumbered, N::kXbox}) {
        flow::next(flow::check(input_map::shoulder_names_label(n)));
        if (radio(input_map::shoulder_names_label(n), m.shoulder_names == n)) {
            m.shoulder_names = n;
            edit_set(m);
        }
    }
    ImGui::PopID();
    help("How prompts name the shoulder buttons and triggers. Automatic follows the button "
         "prompts: LB / RB / LT / RT with the Xbox look, L1 / R1 / L2 / R2 with the PlayStation "
         "shapes, L / R / Z with GameCube prompts, and the game's L / R / ZL / ZR otherwise. A fixed choice applies "
         "with any face "
         "buttons setting.");
    if (m.shoulder_names == N::kAuto) disabled_after(std::string("Using ") +
                   (look.shoulders == input_map::ShoulderStyle::kXbox       ? "LB / RB / LT / RT"
                    : look.shoulders == input_map::ShoulderStyle::kNumbered ? "L1 / R1 / L2 / R2"
                    : look.shoulders == input_map::ShoulderStyle::kGameCube ? "L / R / Z"
                                                                            : "L / R / ZL / ZR"));
    // dimmed where the resolved look ignores them (#584); the saved choice stays as it is
    const bool colours_apply = input_map::face_colours_apply(look), text_apply = input_map::text_colours_apply(look);
    using F = input_map::Mapping::FaceColours;
    ImGui::BeginDisabled(!colours_apply);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Face button colours");
    ImGui::PushID("face-colours");  // "Xbox" and "GameCube" are also button prompts choices
    for (F f : {F::kOff, F::kXbox, F::kGameCube}) {
        flow::next(flow::check(input_map::face_colours_label(f)));
        if (radio(input_map::face_colours_label(f), m.face_colours == f)) {
            m.face_colours = f;
            edit_set(m);
        }
    }
    ImGui::PopID();
    ImGui::EndDisabled();
    help("For the Xbox and Nintendo looks. Xbox: green A, red B, blue X and yellow Y. GameCube: the same letters and "
         "layout in the GameCube colours (green A, red B, grey X and Y). The PlayStation shapes keep their own colours (blue cross, "
         "red circle, pink square, green triangle) with either. Off: the game's white buttons, still placed where "
         "the bound buttons sit on the pad.");
    if (!colours_apply) disabled_after(input_map::face_colours_note());
    else if (input_map::face_colours_shapes(m, look)) disabled_after(input_map::face_colours_shapes_note());
    bool text_colours = m.prompt_text_colours;  // its own line, after the colour choice
    ImGui::BeginDisabled(!text_apply);
    if (ImGui::Checkbox("Coloured face button text", &text_colours)) {
        m.prompt_text_colours = text_colours;
        edit_set(m);
    }
    ImGui::EndDisabled();
    help("Action text follows the mapped button's prompt colour (with Face button colours: GameCube, the GameCube "
         "colours), also with Face button colours off. Off: the game's own text colours (white).");
    if (!text_apply) disabled_after(input_map::text_colours_note());
}

void controls_camera_page() {
    heading("Camera controls");
    for (const char* id : {"mouse-camera", "direct-camera"}) {
        const auto* entry = mods::manager::find(id);
        bool enabled = entry->enabled();
        if (ImGui::Checkbox(entry->name, &enabled)) {
            const std::string key = id;
            hostui::post([key, enabled] { mods::manager::set_enabled(key, enabled); });
        }
        help(entry->description);
        if (enabled)
            builtin_options(id);
    }
    // issue #696: what the mouse wheel does (mods/mouse_wheel.h; the old First-person shortcut switch is First person)
    int wheel = mods::mouse_wheel_mode();
    if (combo("Mouse wheel", &wheel, "First person\0Zoom\0Bindings\0"))
        hostui::post([wheel] { mods::manager::set_mouse_wheel(wheel); });
    help("In the game window. First person: forward enters first person, back leaves it. Zoom: forward brings the "
         "camera closer, back further, as the right stick's zoom does in the game, with its limits; not in first "
         "person. Bindings: the wheel is the Wheel up / Wheel down bindings (Controls > Bindings).");
    if (wheel == 1) {  // Zoom: what it zooms (mouse_wheel.h Style) and how the camera catches up (kSmoothSeconds)
        ImGui::Indent();
        int zstyle = mods::wheel_zoom_style();
        if (combo("Wheel zoom", &zstyle, "Original\0Distance only\0"))
            hostui::post([zstyle] { mods::set_wheel_zoom_style(zstyle); });
        help("Distance only: the camera only moves closer to Link or further away and keeps its height, angle and "
             "field of view. Original: the game's own zoom, which also lowers the camera as it comes closer and "
             "raises it as it goes further. Both stay within the game's limits.");
        int smooth = mods::wheel_zoom_smoothing();
        if (combo("Wheel zoom smoothing", &smooth, "Off\0" "0.15 s\0" "0.3 s\0" "0.5 s\0" "1 s\0"))
            hostui::post([smooth] { mods::set_wheel_zoom_smoothing(smooth); });
        help("How long the camera takes to catch up with the wheel: it moves quickly at first and slows down as it "
             "arrives. Off: each "
             "notch's zoom is given at once (the game still moves the camera there over a few frames, as with the "
             "stick). The game's limits and wall checks stay either way.");
        ImGui::Unindent();
    }
    // issue #661: the right stick's up/down in the follow camera (mods/camera.cpp look_pitch; saved, applies at once)
    int pitch = mods::camera_stick_pitch() ? 1 : 0;
    if (combo("Right stick up/down", &pitch, "Zoom (original)\0Look up and down\0"))
        hostui::post([pitch] { mods::set_camera_stick_pitch(pitch == 1); });
    help("Zoom (original): up brings the camera closer and lower, down further and higher, as in the game. Look up "
         "and down: the camera tilts up and down around Link and keeps its distance. Invert camera up/down still "
         "applies; the mouse camera's up/down follows this too. First person, aiming and targeting are unchanged.");
    // issue #688: with Look up and down, the original zoom while a Wii U button is held (mods/camera_zoom_hold.h)
    if (pitch == 1) {
        ImGui::Indent();
        int hold = mods::camera_zoom_hold();
        if (combo("Zoom while holding", &hold, "Off\0L\0ZL (targeting)\0"))
            hostui::post([hold] { mods::set_camera_zoom_hold(hold); });
        help("While this button is held, the right stick's up/down (and the mouse's) zooms as in the original game; "
             "let go and it looks up and down again. L: L1 / LB and Q by default (as bound to the Wii U's L in "
             "Bindings); the game uses it only to turn the GamePad screen, which a tap of L still does, when you let "
             "go. ZL (targeting): the stick zooms while Link targets, as in the original; targeting is unchanged.");
        ImGui::Unindent();
    }
    // issue #666: which controller stick aims in first person (mods/camera.cpp aim_stick_filter; saved, applies at once)
    int aim = mods::aim_left_stick() ? 1 : 0;
    if (combo("First-person aiming", &aim, "Right stick (HD)\0Left stick (classic)\0"))
        hostui::post([aim] { mods::set_aim_left_stick(aim == 1); });
    help("Right stick (HD): the right stick aims and the left stick walks and zooms, as on the Wii U. Left stick "
         "(classic): the left stick aims, as on the GameCube, and the right stick walks and zooms the telescope and "
         "the Picto Box. In first person (R3) and when aiming the bow, hookshot, boomerang, grappling hook, "
         "telescope or Picto Box; elsewhere nothing changes. Invert camera up/down still applies; the keyboard, "
         "mouse and gyro aim as before.");
    heading("Movement and sailing");
    camera_extra_rows();
}

void controls_gameplay_page() {
    heading("Item selection");
    item_ring_rows();
    heading("Talks, answers and shops");
    talk_rows();
}

// Pages hold presentation state only; no controls.json migration is needed.
void tab_controls() {
    input_map::Mapping m = edit_current();
    const bool pro = input::pro_controller();
    if (ImGui::BeginTabBar("controls_sections", ImGuiTabBarFlags_FittingPolicyScroll)) {
        if (ImGui::BeginTabItem("Bindings", nullptr, U.select_controls_page == 0 ? ImGuiTabItemFlags_SetSelected : 0)) {
            if (U.controls_page != 0) {
                U.cap_action = -1;
                g_capturing_keys = false;
                U.cap_note.clear();
            }
            U.controls_page = 0;
            ImGui::BeginChild("BindingsPage", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
            controls_bindings_page(m, pro);
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Controller", nullptr,
                                U.select_controls_page == 1 ? ImGuiTabItemFlags_SetSelected : 0)) {
            if (U.controls_page != 1) {
                U.cap_action = -1;
                g_capturing_keys = false;
                U.cap_note.clear();
            }
            U.controls_page = 1;
            ImGui::BeginChild("ControllerPage", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
            controls_controller_page(m, pro);
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Prompts", nullptr, U.select_controls_page == 2 ? ImGuiTabItemFlags_SetSelected : 0)) {
            if (U.controls_page != 2) {
                U.cap_action = -1;
                g_capturing_keys = false;
                U.cap_note.clear();
            }
            U.controls_page = 2;
            ImGui::BeginChild("PromptsPage", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
            controls_prompts_page(m);
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Camera", nullptr, U.select_controls_page == 3 ? ImGuiTabItemFlags_SetSelected : 0)) {
            if (U.controls_page != 3) {
                U.cap_action = -1;
                g_capturing_keys = false;
                U.cap_note.clear();
            }
            U.controls_page = 3;
            ImGui::BeginChild("CameraPage", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
            controls_camera_page();
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Gameplay", nullptr, U.select_controls_page == 4 ? ImGuiTabItemFlags_SetSelected : 0)) {
            if (U.controls_page != 4) {
                U.cap_action = -1;
                g_capturing_keys = false;
                U.cap_note.clear();
            }
            U.controls_page = 4;
            ImGui::BeginChild("GameplayPage", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
            controls_gameplay_page();
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        U.select_controls_page = -1;
        ImGui::EndTabBar();
    }
    // the question when Jump or the moon jump takes a game button, and Controller details
    const bool back = navigation_pressed(input_map::menu_input(input_map::kB));
    if (g_displace.active()) {
        input_map::Mapping view = edit_current();
        if (controller_setup::displace_dialog(g_displace, view, back))
            edit_set(view);
        if (back)
            g_pad_b_used = true;
    }
    if (controller_details::dialog(g_details_open, input::controllers(), input_map::current(),
#ifdef __ANDROID__
                                   true,
#else
                                   false,
#endif
                                   back))
        g_pad_b_used = true;
    g_details_open = false;
}

int saved_language() {
    std::string v;
    if (hostui::get("language", v) && !v.empty()) {
        int l = atoi(v.c_str());
        if (l >= 0 && l < game_lang::kLanguages) return l;
    }
    return 1;
}

// the region of the saved language when it comes from a language source (game_lang::kNoRegion: the game's own)
int saved_language_region() {
    std::string v;
    if (hostui::get("language_region", v)) {
        const int r = game_lang::region_from_code(v);
        if (r != game_lang::kUsa) return r;
    }
    return game_lang::kNoRegion;
}

// "English, French and Spanish"
std::string language_list(const std::vector<int>& langs) {
    std::string s;
    for (size_t k = 0; k < langs.size(); k++)
        s += std::string(k == 0 ? "" : k + 1 == langs.size() ? " and " : ", ") + game_lang::name(langs[k]);
    return s;
}

void choose_language(int language, int region) {
    U.language = language;
    U.language_region = region;
    hostui::post([language, region] {
        hostui::set("language", std::to_string(language));
        hostui::set("language_region", game_lang::region_code(region));
    });
}

void tab_about() {
    const char* env = getenv("WWHD_LANGUAGE");
    const bool env_set = env && *env;
    char* end = nullptr;
    const long env_value = env_set ? strtol(env, &end, 10) : 1;
    const int env_language = env_set && !*end && env_value >= 0 && env_value < game_lang::kLanguages ? (int)env_value : 1;
    if (U.language < 0) {
        U.language = saved_language();
        U.language_region = saved_language_region();
        const game_lang::Start now = game_lang::current();
        U.language_at_start = now.language;  // the game reads it early in the boot
        U.language_region_at_start = now.pack ? now.region : game_lang::kNoRegion;
        if (U.language_at_start < 0) {
            const game_lang::Start s = game_lang::choose(env_set ? env_language : U.language,
                                                         env_set ? game_lang::kNoRegion : U.language_region);
            U.language_at_start = s.language;
            U.language_region_at_start = s.pack ? s.region : game_lang::kNoRegion;
        }
    }
    const std::vector<int>& avail = game_lang::available();
    heading("Console language (applies on the next start)");
    if (avail.empty())
        note("The game picks its text language from the console language. Its language packs (content/Common/Pack) "
             "were not found, so every language is offered; the game shows only those its disc carries.");
    else
        note("The game picks its text language from the console language. This game (%s) contains %s; the other "
             "languages need a disc that carries them.", game_lang::region().c_str(), language_list(avail).c_str());
    ImGui::BeginDisabled(env_set);
    for (int i : {1, 2, 5, 3, 4, 8, 9, 10, 7, 0, 6, 11}) {
        if (i != 1 && i != 3 && i != 9 && i != 0) flow::next(flow::check(game_lang::name(i)));  // rows of three
        if (radio(game_lang::name(i), U.language == i && U.language_region == game_lang::kNoRegion,
                  game_lang::is_available(i)))
            choose_language(i, game_lang::kNoRegion);
    }
    // the languages of the language sources (a European or Japanese disc of the player's, set up with
    // the setup's --language-source): docs/language-packs.md
    for (int region : {(int)game_lang::kEurope, (int)game_lang::kJapan}) {
        const std::vector<int> langs = game_lang::source_languages(region);
        if (langs.empty()) continue;
        heading(region == game_lang::kEurope ? "From your European game (language source, experimental)"
                                             : "From your Japanese game (language source, experimental)");
        for (size_t k = 0; k < langs.size(); k++) {
            if (k % 3) ImGui::SameLine();
            const std::string label = std::string(game_lang::name(langs[k])) + " (" + game_lang::region_name(region) + ")";
            if (radio(label.c_str(), U.language == langs[k] && U.language_region == region))
                choose_language(langs[k], region);
        }
    }
    if (!game_lang::source_languages(game_lang::kJapan).empty())
        note("Japanese language sources are untested so far: report what looks wrong.");
    ImGui::EndDisabled();
    const bool from_source = U.language_region != game_lang::kNoRegion &&
                             game_lang::source_pack(U.language, U.language_region) != nullptr;
    if (env_set) {
        note("WWHD_LANGUAGE=%s is set for this start and takes precedence.", env);
        if (!game_lang::is_available(env_language))
            warn("%s is not on this disc: the game runs in %s.", game_lang::name(env_language),
                 game_lang::name(game_lang::usable(env_language)));
    } else if (U.language_region != game_lang::kNoRegion && !from_source) {
        warn("%s (%s) is saved but its language source is missing (%s): the game runs in %s.",
             game_lang::name(U.language), game_lang::region_name(U.language_region),
             game_lang::sources_dir().c_str(), game_lang::name(game_lang::usable(U.language)));
    } else if (!from_source && !game_lang::is_available(U.language)) {
        warn("%s is saved but is not on this disc: the game runs in %s. Choose one of the languages above.",
             game_lang::name(U.language), game_lang::name(game_lang::usable(U.language)));
    } else if (U.language != U.language_at_start || (from_source ? U.language_region : 0) != U.language_region_at_start) {
        warn("%s is saved. Restart the game to apply it: the game reads the console language only when it starts.",
             game_lang::name(U.language));
    }
    heading("About");
    ImGui::Text("The Legend of Zelda: The Wind Waker HD - native port (%s host, %s renderer)", hostui::name(),
                render::api_name(render::active()));
    // the VR mode's credit (LICENSE-VR.md: GPL-3.0 section 7(b), shown where players see it)
    ImGui::Text("VR mode by VR-WakerHD (https://github.com/VR-WakerHD/), %s. Licenses: the VR mode GPL-3.0 "
                "(LICENSE-VR.md), the original port MPL-2.0.", build::version());
    if (*build::variant())  // the decomp build (docs/decomp-build.md)
        ImGui::Text("%s (%s), %s build: the game code runs from the decompiled source", build::version(),
                    build::commit(), build::variant());
    if (!ext::features().keyboard) {  // a controller only
        note("Settings overlay: hold Select / press Home on a controller. B closes. L / R switch tabs. The game keeps "
             "running and sees no input while this menu is open.");
        note("When the game asks for text (your name), a text window appears over the game: D-pad / left stick choose a "
             "key, A types it, B deletes, X adds a space, Y is Shift, L / R switch between letters, accents and symbols, "
             "Start confirms.");
    } else {
#ifdef __APPLE__
        note("Settings overlay: Esc or F1 (Fn+F1 on most Mac keyboards), Cmd+, or Settings... in the app menu, or hold Select / "
             "press Home on a controller. With a captured mouse, the first Esc frees the mouse. Esc, F1 or B closes. "
#else
        note("Settings overlay: Esc or F1, or hold Select / press Home on a controller. With a captured mouse, the first "
             "Esc frees the mouse. Esc, F1 or B closes. "
#endif
             "L / R switch tabs on a controller. The game keeps running and sees no input while this menu is open.");
        note("When the game asks for text (your name), a text window appears over the game: type on the keyboard "
             "(Enter = OK, Esc = Cancel), click the on-screen keys, or use a controller: D-pad / left stick choose a key, "
             "A types it, B deletes, X adds a space, Y is Shift, L / R switch between letters, accents and symbols, "
             "Start confirms.");
    }
    note("Built with Dear ImGui %s (MIT License, Omar Cornut and contributors).", IMGUI_VERSION);
    note("The world editor's handles use ImGuizmo (MIT License, Cedric Guillemet).");
}

// the presented frame rate, over half a second; true when it was just updated
bool update_fps(double t) {
    if (U.fps_t0 == 0) { U.fps_t0 = t; U.fps_n0 = gx2::flips_presented(); }
    if (t - U.fps_t0 < 0.5) return false;
    uint64_t n = gx2::flips_presented();
    U.fps = (double)(n - U.fps_n0) / (t - U.fps_t0);
    U.fps_t0 = t;
    U.fps_n0 = n;
    return true;
}
// The minimal performance overlay: one small line in the top-left corner, updated twice a second (frame rate, the
// average frame time over the last 120 frames, and the render thread's CPU time per frame once it has samples).
void perf_line() {
    static char text[96] = "";
    if (update_fps(now_s()) || !text[0]) {
        float sum = 0;
        for (float f : U.frame_ms) sum += f;
        const perf::Metric render = perf::snapshot().render;
        if (render.count)
            snprintf(text, sizeof text, "%.0f fps  %.1f ms  R %.1f ms", U.fps, sum / 120.0f, render.average());
        else
            snprintf(text, sizeof text, "%.0f fps  %.1f ms", U.fps, sum / 120.0f);
    }
    ImGui::SetNextWindowPos(ImVec2(6, 6), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.4f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(5, 2));
    const ImGuiWindowFlags fl = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
    if (ImGui::Begin("##perf_line", nullptr, fl)) ImGui::TextUnformatted(text);
    ImGui::End();
    ImGui::PopStyleVar();
}
void perf_window(bool menu_open) {
    const double t = now_s();
    update_fps(t);
    float worst = 0, sum = 0;
    for (float f : U.frame_ms) { worst = std::max(worst, f); sum += f; }
    ImGui::SetNextWindowPos(ImVec2(10, 10), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.55f);
    ImGuiWindowFlags fl = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                          ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
    if (ImGui::Begin("##perf", nullptr, fl)) {
        ImGui::Text("%.0f fps   Render interval %.1f ms (worst %.1f)", U.fps, sum / 120.0f, worst);
        ImGui::Text("Average %.1f fps   %.1f logic steps/s", g_average.fps, g_average.logic);
#if WWHD_DECOMP
        if (const std::string t60line = g_t60_rate.line(); !t60line.empty()) ImGui::TextUnformatted(t60line.c_str());
#endif
        {
            // slow motion: frame interpolation without Keep game speed below its frame target
            // Shown from the second 2-second window in a row below 29 logic steps/s (the game's rate is
            // 29.97; a single hitch or load does not show it), hidden again from a window at 29.5: a game
            // a few percent slow is noticeable over time, and the gap keeps it from flickering.
            static double t0 = 0; static uint64_t s0 = 0; static double rate = 30;
            static int slowWindows = 0;
            static bool slow = false;
            if (t0 == 0 || t - t0 < 0) { t0 = t; s0 = interp::executed_steps(); }
            else if (t - t0 >= 2.0) {
                rate = (double)(interp::executed_steps() - s0) / (t - t0); t0 = t; s0 = interp::executed_steps();
                slowWindows = rate > 1 && rate < 29.0 ? slowWindows + 1 : 0;
                slow = slow ? rate > 1 && rate < 29.5 : slowWindows >= 2;
            }
            if (slow && interp::mode() == 1 && !interp::paced_interpolation())
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Slow motion: %.1f of 30 logic steps/s. Turn on Keep game speed", rate);
        }
#ifdef __ANDROID__
        ImGui::TextUnformatted(android_telemetry().c_str());
#endif
        ImGui::Separator();
        ImGui::TextUnformatted(performance_device().c_str());
        ImGui::TextUnformatted(perf::summary().c_str());
        ImGui::PlotLines("##ft", U.frame_ms, 120, U.frame_i, nullptr, 0.0f, 50.0f, ImVec2(220, 36));
        ImGui::TextDisabled("%s  %gx  %s", render::api_name(render::active()), hostui::res_scale(), interp::mode_name());
        if (dynres::on()) ImGui::TextDisabled("%s", dynres::status().c_str());
#ifdef WWHD_HAS_VULKAN
        if (render::vulkan()) {  // replacement texture packs' VRAM used / budget (texture_pack_vk.h; nothing without a pack)
            const std::string packs = gfxvk::texture_pack_status();
            if (!packs.empty()) ImGui::TextDisabled("%s", packs.c_str());
        }
#endif
        if (float share = interp::paced_drawn_share(); share >= 0)
            ImGui::TextDisabled("in-between frames drawn: %.0f%%", share * 100.0f);
    }
    ImGui::End();
    (void)menu_open;
}

void tab_audio() {
    float volume = audio::master_volume() * 100.0f;
    ImGui::SetNextItemWidth(260);
    if (ImGui::SliderFloat("Master volume", &volume, 0.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
        hostui::post([volume] { audio::set_master_volume(volume / 100.0f, false); });  // live while dragging
    if (ImGui::IsItemDeactivatedAfterEdit())
        hostui::post([volume] { audio::set_master_volume(volume / 100.0f); });  // saved once on release
    ImGui::SameLine();
    if (ImGui::Button("Mute##volume")) hostui::post([] { audio::set_master_volume(0.0f); });
    ImGui::SameLine();
    if (ImGui::Button("Default##volume")) hostui::post([] { audio::set_master_volume(1.0f); });
    help("Master volume for the game's sound and mod audio. Applies immediately and is remembered for the next start.");
    if (audio::master_volume_from_env())
        note("WWHD_AUDIO_VOLUME=%s is set for this start and takes precedence; changes here are not saved.",
             getenv("WWHD_AUDIO_VOLUME"));
    bool pad_sounds = audio::gamepad_sounds();
    if (ImGui::Checkbox("GamePad sounds through main speakers", &pad_sounds))
        hostui::post([pad_sounds] { audio::set_gamepad_sounds(pad_sounds); });
    float pad_volume = audio::gamepad_sounds_volume() * 100.0f;
    ImGui::SetNextItemWidth(260);
    if (ImGui::SliderFloat("GamePad sounds volume", &pad_volume, 0.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
        hostui::post([pad_volume] { audio::set_gamepad_sounds_volume(pad_volume / 100.0f, false); });
    if (ImGui::IsItemDeactivatedAfterEdit())
        hostui::post([pad_volume] { audio::set_gamepad_sounds_volume(pad_volume / 100.0f); });
    help("Play sounds from the GamePad speaker through your main speakers during TV play. Applies immediately and is remembered. Master volume also applies.");
    bool menu_sounds_on = menu_sounds::option();
    if (ImGui::Checkbox("Menu sounds", &menu_sounds_on))
        hostui::post([menu_sounds_on] { menu_sounds::set_option(menu_sounds_on); });
    help("Settings plays the game's own menu sounds when you move, choose, change an option or go back. They play "
         "like the game's other sounds: Master volume applies, and in TV play the game sends them to the GamePad, "
         "so they need GamePad sounds through main speakers (and its volume) there. Never while the game is in the "
         "background or muted.");
    if (audio::gamepad_sounds_from_env() || audio::gamepad_sounds_volume_from_env())
        note("GamePad audio test overrides are set for this start; overridden preferences are not saved.");
    if (ext::features().speaker_choice) {
        int speakers = audio::requested_surround() ? 1 : 0;
        if (combo("Speakers", &speakers, "Stereo\0Surround 5.1\0"))
            hostui::post([speakers] { audio::set_requested_surround(speakers == 1); });
        note("Restart the game after changing Speakers.");
    }
    if (audio::surround_fallback())
        note("Surround 5.1 unavailable on this output. Using stereo; restart after connecting a 5.1 device.");
    if (audio::output_device_changed())
        note("Output device changed. Audio is muted; restart the game to use the current device.");
    note("Current output: %s", audio::channels() == 6 ? "Surround 5.1" : "Stereo");
    if (const char *ch = audio::speaker_test_channel()) {
        note("Speaker test: %s", ch);
        if (ImGui::Button("Stop speaker test"))
            audio::stop_speaker_test();
    } else if (ImGui::Button("Test speakers"))
        audio::start_speaker_test();
    note("Plays each active channel in turn at a low level. Subwoofer uses an 80 Hz tone.");
}

// The bottom row of the Settings window (every tab): Quit Game, and on Android Close Settings before it.
// Quit Game asks first (quit_dialog.h); Quit then ends the game through the host (hostui::quit).
bool g_test_quit = false;  // WWHD_TEST_OVERLAY=quit: choose Quit Game once the menu is up
void quit_row(bool& open) {
#ifdef __ANDROID__
    bool close = false;
    bool ask = quit::bottom_row(true, &close);
    if (close) open = false;
#else
    (void)open;
    bool ask = quit::bottom_row(false, nullptr);
#endif
    if (ask) LOG("[quit] Settings > Quit Game: asking");
    auto request = g_quit_shortcut.load();
    if (request == QuitShortcut::PendingGame || request == QuitShortcut::PendingSettings) {
        const auto showing = request == QuitShortcut::PendingGame ? QuitShortcut::Game : QuitShortcut::Settings;
        if (g_quit_shortcut.compare_exchange_strong(request, showing)) {
            ask = true;
            LOG("[quit] shortcut: asking");
        }
    }
    if (g_test_quit && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
        g_test_quit = false;
        ask = true;
        LOG("[quit] test: Settings > Quit Game chosen");
    }
    // test runs: WWHD_TEST_QUIT_ANSWER=quit|cancel answers 1.5 s after the question shows (as on macOS)
    static const quitprompt::Answer test = quitprompt::test_answer([](const char* n) -> const char* { return getenv(n); });
    static double asked = -1;
    if (ask) asked = ImGui::GetTime();
    quit::Answer forced = quit::Answer::None;
    if (asked >= 0 && ImGui::GetTime() - asked >= 1.5) {
        if (test == quitprompt::Answer::Quit) forced = quit::Answer::Quit;
        if (test == quitprompt::Answer::Cancel) forced = quit::Answer::Cancel;
    }
    const bool back = navigation_pressed(input_map::menu_input(input_map::kB));
    const auto answer = quit::dialog(ask, ss::in_gameplay(), back, forced);
    if (answer == quit::Answer::None) return;
    asked = -1;
    const bool return_to_game = g_quit_shortcut.exchange(QuitShortcut::None) == QuitShortcut::Game;
    if (answer == quit::Answer::Cancel) {
        if (back) g_pad_b_used = true;  // B answered: the menu stays open
        if (return_to_game) open = false;
        LOG("[quit] answer: Cancel; back to %s", return_to_game ? "game" : "Settings");
        return;
    }
    LOG("[quit] answer: Quit");
    // posted: the settings changes posted before (each one saved as it is made) are done first
    hostui::post([] { hostui::quit(); });
}

void settings_window() {
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 ds = io.DisplaySize;
    // the Controls drawing wants room: that tab gets (almost) the whole picture
#ifdef __ANDROID__
    const ImVec2 size(ds.x * 0.98f, ds.y * 0.97f);
#else
    const ImVec2 size = shown_builtin() == kControls ? ImVec2(std::min(1240.0f, ds.x * 0.98f), std::min(720.0f, ds.y * 0.97f))
                                           : ImVec2(std::min(860.0f, ds.x * 0.94f), std::min(620.0f, ds.y * 0.92f));
#endif
    ImVec2 panelSize = size, panelPos(ds.x * 0.5f, ds.y * 0.5f);
    bool placement = shown_builtin() == kDisplay &&
                     (gfx::g_mode == gfx::kDrcPip || gfx::g_mode == gfx::kDrcAuto || gfx::g_mode == gfx::kDrcOff);
#ifdef __ANDROID__
    placement = placement && !gfx::g_has_drc_window;
#endif
    // Moving the panel out of the preview's way: never while dragging (the panel would jump under the
    // pointer), and only to a space that keeps it usable; otherwise it stays centred over the preview.
    static ImVec2 lastPanelSize, lastPanelPos;
    static bool lastPlaced = false;
    if (placement && lastPlaced && ImGui::IsAnyItemActive()) {
        panelSize = lastPanelSize, panelPos = lastPanelPos;
    } else if (placement) {
        const auto b = gfx::pip_box(pip_tv_box(), gfx::g_drc_aspect, gfx::g_pip_size, gfx::pip_position());
        const float gap = 8;
        const gfx::Box spaces[] = {
            {0, 0, std::max(0.0f, b.x - gap), ds.y},
            {b.x + b.w + gap, 0, std::max(0.0f, ds.x - b.x - b.w - gap), ds.y},
            {0, 0, ds.x, std::max(0.0f, b.y - gap)},
            {0, b.y + b.h + gap, ds.x, std::max(0.0f, ds.y - b.y - b.h - gap)}
        };
        auto usable = [&](gfx::Box area) { return std::min(area.w, size.x) * std::min(area.h, size.y); };
        auto best = spaces[0];
        for (auto area : spaces)
            if (usable(area) > usable(best)) best = area;
        const ImVec2 fitted(std::min(size.x, best.w), std::min(size.y, best.h));
        if (fitted.x >= size.x * 0.75f && fitted.y >= size.y * 0.6f) {
            panelSize = fitted;
            panelPos = ImVec2(best.x + best.w / 2, best.y + best.h / 2);
        }
    }
    lastPlaced = placement, lastPanelSize = panelSize, lastPanelPos = panelPos;
    ImGui::SetNextWindowPos(panelPos, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(panelSize, ImGuiCond_Always);
    ImGuiWindowFlags fl = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                          ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking;  // docking: the editor's panels only
    bool open = true;
    if (U.just_opened) {
        ImGui::SetNextWindowFocus();  // keyboard / controller navigation starts in the menu
        U.just_opened = false;
    }
    if (ImGui::Begin("Wind Waker HD  -  Settings", &open, fl)) {
        const std::vector<ext::ShownTab>& tabs = ext::tabs();  // built-in and added (extensions.h)
        // L / R on a controller switch tabs
        if (U.cap_action < 0 && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
            // in Mods (or an added tab with sub-tabs), L / R move between its areas first
            auto areas = [](int builtin, int direction) {
                if (builtin == kControls) {
                    const int next = U.controls_page + direction;
                    if (next < 0 || next >= 5) return false;
                    U.select_controls_page = next;
                    return true;
                }
                return builtin == kMods && modsui::shoulder(direction);
            };
            for (int direction : {-1, +1})
                if (navigation_pressed(direction < 0 ? input_map::kPadLB : input_map::kPadRB))
                    if (const int t = ext::shoulder(U.tab, direction, areas); t >= 0) U.select_tab = t;
        }
        if(!setup_run.rebuilding)code_mod_dialog();
        restart_notice_frame(true);
        if (ImGui::BeginTabBar("tabs", ImGuiTabBarFlags_FittingPolicyShrink)) {
            for (int i = 0; i < int(tabs.size()); i++) {
                if (!tabs[i].visible()) continue;  // a tab only some launches have (the world editor's, with --editor)
                ImGuiTabItemFlags f = U.select_tab == i ? ImGuiTabItemFlags_SetSelected : 0;
                if (ImGui::BeginTabItem(tabs[i].name.c_str(), nullptr, f)) {
                    if (U.tab != i) U.cap_action = -1, g_capturing_keys = false, U.cap_note.clear();
                    U.tab = i;
                    // the page ends one row above the bottom of the window: the bottom row (quit_row)
                    ImGui::BeginChild("page", ImVec2(0, -ImGui::GetFrameHeightWithSpacing()), ImGuiChildFlags_NavFlattened);
                    switch (tabs[i].builtin) {
                    case kSaves: tab_saves(); break;
                    case kGraphics: tab_graphics(); break;
                    case kVr: tab_vr(); break;
                    case kDisplay: tab_display(); break;
                    case kAudio: tab_audio(); break;
                    case kMods: tab_mods(); break;
                    case kControls: tab_controls(); break;
                    case kShortcuts: tab_shortcuts(); break;
                    case kAbout: tab_about(); break;
                    default:  // an added tab
                        popup::tab_back() = {navigation_pressed(input_map::menu_input(input_map::kB)), false};
                        if (tabs[i].draw) tabs[i].draw();
                        if (popup::tab_back().used) g_pad_b_used = true;
                        break;
                    }
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
            }
            U.select_tab = -1;
            ImGui::EndTabBar();
        }
        quit_row(open);
        controller_setup_frame();  // the controller setup and its offer, over any tab
        remote_pad_pairing_frame();  // a phone waits for its pairing code
        touch_question_frame();    // the first-start touch controls question (P8)
    }
    ImGui::End();
    // B (not while choosing an input or in a list) or the close button closes the menu
    if (!open) set_open(false, OpenReason::CloseButton);
    if (U.cap_action < 0 && navigation_pressed(input_map::menu_input(input_map::kB)) && !g_pad_b_used && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId))
        set_open(false, OpenReason::B);
    g_pad_b_used = false;
}

}  // namespace

// ---------------------------------------------------------------- API
bool is_open() { return g_open.load(std::memory_order_relaxed); }
static std::atomic<bool> g_shortcut_took{false};  // a platform shortcut took a poll's input (shortcut_took_input)
void activate_shortcut(int action, KeyOrigin origin) {
    using namespace input_map;
    if (action < 0 || action >= kShortcutCount) return;
    if (action == kSettings) { set_open(!is_open(), OpenReason::F1, origin); return; }
    if (action == kQuit) {
        if (g_capturing_keys.load() || g_external_capture.load() || g_dialog_open.load() || text_entry::active()) return;
        auto expected = QuitShortcut::None;
        const auto request = is_open() ? QuitShortcut::PendingSettings : QuitShortcut::PendingGame;
        if (!g_quit_shortcut.compare_exchange_strong(expected, request)) return;
        set_open(true, OpenReason::API, origin);
        if (!is_open()) g_quit_shortcut = QuitShortcut::None;  // no visible window to host the question
        return;
    }
    LOG("[shortcuts] %s", shortcut_info(action).id);
    hostui::post([action] {
        if (action >= kSave1 && action <= kSave5) { ss::request_save(action - kSave1 + 1); return; }
        if (action >= kLoad1 && action <= kLoad5) { ss::request_load(action - kLoad1 + 1); return; }
        switch (action) {
        case kFullscreen: hostui::set_fullscreen(!hostui::fullscreen()); break;
        case kPhoto: screenshot::request(); break;
        case kResolution: {
            const float scales[] = {0.5f, 0.75f, 1, 1.5f, 2, 3};
            float next = scales[0];
            for (float scale : scales) if (scale > hostui::res_scale() + 0.01f) { next = scale; break; }
            hostui::set_res_scale(next); break;
        }
        case kAO: if (render::feature_available(render::kFeatureAO)) render::set_ao_mode((render::ao_mode() + 1) % 3); break;
        case kAOHires: if (render::feature_available(render::kFeatureAOHires)) render::set_ao_hires(!render::ao_hires()); break;
        case kAniso: if (render::feature_available(render::kFeatureAniso)) render::set_aniso(!render::aniso()); break;
        case kInterpolation: interp::toggle_fps(60); break;
        case kFXAA: if (render::feature_available(render::kFeatureFXAA)) render::set_fxaa(!render::fxaa()); break;
        case kPiP:  // as Cmd+G in picture-in-picture and Automatic (there it pins, or peeks at the song list: #694)
            if (hostui::drc_mode() != gfx::kDrcPip && hostui::drc_mode() != gfx::kDrcAuto) { hostui::set_drc_mode(gfx::kDrcPip); hostui::show_drc(true); }
            else hostui::show_drc(!hostui::drc_shown());
            break;
        case kPerformance:  // off -> minimal -> full -> off
            set_perf_mode(perf_mode() == PerfOverlay::Off ? PerfOverlay::Minimal
                          : perf_mode() == PerfOverlay::Minimal ? PerfOverlay::Full : PerfOverlay::Off);
            break;
        case kMute: {
            static float before = 1;
            float v = audio::master_volume(); if (v > 0) before = v;
            audio::set_master_volume(v > 0 ? 0 : before); break;
        }
        case kVolumeDown: audio::set_master_volume(std::max(0.0f, audio::master_volume() - 0.05f)); break;
        case kVolumeUp: audio::set_master_volume(std::min(1.0f, audio::master_volume() + 0.05f)); break;
        case kAimStick: ss::notice(mods::switch_aim_stick()); break;  // #666: saved; the next pad read uses it
        case kShowHud: mods::hud_show_all(); break;  // #453: the faded HUD for 5 s (the next logic step)
        case kMark: editor::start_mark(); break;    // the world editor's test mode: a note on the spot shown (marks.h)
        default: break;
        }
        hostui::graphics_changed();
    });
}
void offer_controller_setup(const std::string& guid, const std::string& name) {
    {
        std::lock_guard<std::mutex> lk(g_offer_mu);
        for (const auto& o : g_offers)
            if (o.first == guid && o.second == name) return;
        g_offers.emplace_back(guid, name);
    }
    LOG("[input] new controller %s: the controller setup is offered", name.c_str());
    if (!is_open()) {
        g_setup_opened_menu = true;
        set_open(true, OpenReason::API);
    }
}
void external_binding_capture(bool active) {
    if (active) { g_external_capture = true; g_external_capture_finished = false; }
    else if (g_external_capture.load()) {
        g_external_capture_finished = true; // publish before releasing the active capture flag
        g_external_capture = false;
    }
}
// The held-Select Settings shortcut is on: Select is no other shortcut's modifier and no binding capture runs
// (poll_controller_shortcuts opens Settings with it; hold_select_for_settings keeps Select from the game meanwhile).
static bool select_hold_shortcut(const input_map::Mapping& m) {
    for (const auto& b : m.shortcuts) if (b.hold == input_map::kPadOptions && b.button) return false;
    return !g_capturing_keys.load();
}
void poll_controller_shortcuts(const float* values) {
    if (g_no_host && !getenv("WWHD_TEST_PAD")) return;
    PadValues pad;
    std::copy(values, values + input_map::kPadCount, pad.begin());
    static ReleaseGate capture_gate;
    capture_gate.filter(pad.data(), g_capturing_keys.load() || g_external_capture.load() || g_external_capture_finished.exchange(false));
    // the platform's shortcuts (extensions.h) first: the inputs one takes stay from the settings shortcut
    // until released, and from the game (shortcut_took_input)
    if (!ext::shortcuts().empty() && ext::poll_shortcuts(pad, is_open())) g_shortcut_took = true;
    static input_map::ShortcutPoll bindings;
    const auto m = input_map::current();
    const PadValues available = pad;
    const auto pressed = bindings.poll(m, available.data(), pad.data());
    // issue #267: a background controller press never opens Settings (settings_shortcut.h)
    const bool may_open = controller_may_open_settings(input::window_focused(), input::background_controllers());
    auto activate = [&](int a) {
        if (a == input_map::kQuit && !is_open() && !may_open) return;
        if (a == input_map::kSettings) {
            const auto& b = m.shortcuts[a];
            if (!is_open() && !may_open) return;
            set_open(!is_open(), !b.hold && b.button == input_map::kPadHome ? OpenReason::Home : OpenReason::API);
        } else activate_shortcut(a);
    };
    if (!captures()) for (int a : pressed) activate(a);
    else for (int a : pressed) if (a == input_map::kSettings && !g_capturing_keys.load()) activate(a);
    static SettingsShortcut shortcut;
    const auto action = shortcut.poll(now_s(), select_hold_shortcut(m) && pad[input_map::kPadOptions] > 0.5f,
                                     false, is_open()); // Home is an ordinary, remappable Settings binding.

    if (action == SettingsShortcut::Close || (action == SettingsShortcut::Open && may_open))
        set_open(action == SettingsShortcut::Open, shortcut.reason());
}
void hold_select_for_settings(uint64_t device, float* game) {
    static std::mutex mu;
    static std::map<uint64_t, SelectForGame> states;
    if (g_no_host && !getenv("WWHD_TEST_PAD")) return;
    // while a Select hold could open Settings (the conditions of poll_controller_shortcuts)
    const bool active = select_hold_shortcut(input_map::current()) && !is_open() &&
        controller_may_open_settings(input::window_focused(), input::background_controllers());
    std::lock_guard<std::mutex> lk(mu);
    game[input_map::kPadOptions] = states[device].filter(now_s(), game[input_map::kPadOptions], active);
}
bool shortcut_took_input() { return g_shortcut_took.exchange(false); }

void set_open(bool open, OpenReason reason, KeyOrigin origin) {
#ifdef WWHD_SDL_HOST
    if (open && window_target::selected.load() == window_target::Window::None) return;
#endif
    if (g_open.exchange(open) == open) return;
    if (!open) {
        g_dialog_open = false;
        g_quit_shortcut = QuitShortcut::None;
    }
    for (auto& k : g_held_keys) k = false;
    input::release_keys();  // keys held now belong to the menu (opening) or are not stuck in the game (closing)
    if (open) {
        mods::fast_forward_reset();
        mods::lock_on_reset();
        mods::quick_use_reset();
        mods::mouse_suspend();  // a captured mouse is captured again when play has the window back (issue #733)
        U.just_opened = true;
        U.slots_time = -1;
        g_binding_choice_due = true;  // Controls opens on the controller in use again
    }
    const auto message = open_message(open, reason, origin, render::frame_count());
    LOG("%s", message.c_str());
}
void set_vr_controller(const float* values) {
    std::lock_guard<std::mutex> lk(g_vr_pad_mu);
    g_vr_pad_on = values != nullptr;
    if (values) std::copy(values, values + input_map::kPadCount, g_vr_pad);
}
// VR (docs/VR_MENU.md): the menu on the VR tab, at its top (its first option focused)
void open_vr_settings() {
    g_vr_tab_pending = true;
    g_scroll_to_vr = true;
    set_open(true, OpenReason::API);
}
// inputs still held when the overlay closes stay from the game in the hosts' input pumps (release_gate.h)
bool blocks_input() { return captures(); }
// A platform's input layer (extensions.h, the world editor): its mode while the menu is closed, and
// whether its overlay windows were under the pointer at the last frame.
std::atomic<bool> g_layer_mouse{false};
std::atomic<float> g_quit_pointer_x{-1}, g_quit_pointer_y{-1};
int layer_mode() {
    if (!ext::sealed() || is_open()) return 0;
    const auto& layer = ext::input_layer();
    return layer.mode ? layer.mode() : 0;
}
bool layer_takes_pointer() {
    const int m = layer_mode();
    return file_select_quit::pointer(g_quit_pointer_x.load(), g_quit_pointer_y.load()) || m == 1 || (m == 2 && g_layer_mouse.load());
}
bool pointer_layer_active() { return file_select_quit::visible() || layer_mode() != 0; }
bool captures() { return is_open() || text_entry::active(); }
bool dialog_open() { return is_open() && g_dialog_open.load(); }
bool alive() { return now_s() - g_last_frame.load(std::memory_order_relaxed) < 1.0; }
PerfOverlay perf_mode() { return PerfOverlay(g_perf.load(std::memory_order_relaxed)); }
bool perf_shown() { return perf_mode() != PerfOverlay::Off; }
void set_perf_mode(PerfOverlay mode) {
    g_perf = int(mode);
    // settings.ini keeps 1 = full (files from before the minimal mode), 2 = minimal
    const char* saved = mode == PerfOverlay::Full ? "1" : mode == PerfOverlay::Minimal ? "2" : "0";
    hostui::post([saved] { hostui::set("perfOverlay", saved); });
}
void set_perf_shown(bool on) { set_perf_mode(on ? PerfOverlay::Full : PerfOverlay::Off); }

void focus_lost() {
    for (auto& k : g_held_keys) k = false;
    if (captures()) push({Event::Focus});
}

bool key(int code, bool down, bool repeat, int mods, KeyOrigin origin) {
    if (g_no_host_keys) return false;
#ifdef __ANDROID__
    if (!getenv("WWHD_ANDROID_KEYBOARD") && !captures()) return false;
#endif
#ifdef __ANDROID__
    const int action = getenv("WWHD_ANDROID_KEYBOARD") ? input_map::shortcut_for_key(input_map::current(), code, mods) : -1;
#else
    const int action = input_map::shortcut_for_key(input_map::current(), code, mods);
#endif
    const bool escape = code == kVK_Escape;
    // Esc with a captured mouse (mouse camera) only frees the mouse, whatever it is bound to; Settings
    // opens on the next Esc. Both hosts route keys here before their own mouse handling.
    if (escape && !captures() && mods::mouse_captured()) {
        if (down && !repeat) mods::mouse_release();
        return true;
    }
    // Next, an action of a platform layer (the world editor's placing, handle drag or quest connection):
    // the first Esc cancels it, its release and repeats stay with it; Settings opens on an Esc with nothing
    // to cancel.
    static LayerEscape layer_escape;
    if (escape) {
        static const std::function<bool()> none;
        const bool active = !captures() && layer_mode() != 0;  // layer_mode: only once the registry is sealed
        if (layer_escape.route(down, repeat, active, active ? ext::input_layer().cancel : none)) return true;
    }
    // Inside Settings or the game's text prompt Esc keeps its own meaning (close, cancel) below,
    // also when it is the Settings key.
    const bool settings = action == input_map::kSettings && !(escape && captures());
    if (!g_capturing_keys.load() && action >= 0 && (settings || !captures())) {
        static ToggleGuard settingsGuard;
        const bool activate = settings ? settingsGuard.press(down, repeat, now_s()) : down && !repeat;
        if (activate && settings && escape) set_open(!is_open(), OpenReason::Esc, origin);
        else if (activate) activate_shortcut(action, origin);
        return true;
    }
    if (const int layer = text_entry::active() ? 0 : layer_mode()) {
        // the world editor's overlays: their key handler first (Tab), then Dear ImGui sees the key too;
        // the game keeps it unless a text field of the overlays has the keyboard
        const bool typing = g_wants_text.load();
        const auto& filter = ext::input_layer().key;
        if (filter && filter(code, down, repeat, typing)) return true;
        if (layer == 1 || typing) {
            if (code >= 0 && code < 256 && !repeat) g_held_keys[code] = down;
            push({Event::Key, code, down, 0, 0, mods});
        }
        if (typing) return true;
    }
    if (!is_open()) {
        // the game's text prompt (text_entry.h) has the keyboard while it shows; F1 above still opens the menu
        if (!text_entry::active()) return false;
        text_entry::key(code, down, repeat);
        return true;
    }
    if (code >= 0 && code < 256 && !repeat) g_held_keys[code] = down;
    if (g_capturing_keys.load()) {
        if (down && !repeat) {
            g_capture_mods = mods; g_capture_key = code;
        }
        return true;
    }
    // a dialog or a list in Settings: Esc closes that (popup.h), the menu stays
    if (code == kVK_Escape && g_dialog_open.load()) {
        push({Event::Key, code, down, 0, 0, mods});
        return true;
    }
    if (code == kVK_Escape && down && !repeat) {
        set_open(false, OpenReason::Esc, origin);
        return true;
    }
    push({Event::Key, code, down, 0, 0, mods});
    return true;
}
bool text(const char* utf8) {
    if ((!is_open() && !(layer_mode() && g_wants_text.load())) || g_no_host_keys || !utf8 || !*utf8) return false;
    Event e{Event::Text};
    e.text = utf8;
    push(e);
    return true;
}
void set_clipboard_text(const char* utf8) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_clipboard = utf8 ? utf8 : "";
}
bool wants_text() { return (is_open() || layer_mode() != 0) && g_wants_text.load(); }
void set_stereo_pointer_visible(bool visible) { g_stereo_pointer_visible=visible; }
bool mouse_move(float nx, float ny, bool touch) {
    g_quit_pointer_x = nx; g_quit_pointer_y = ny;
    const int layer = layer_mode();
    if (g_no_host_mouse || (!captures() && stereo::requestedMode==stereo::Off && !layer && !file_select_quit::visible())) return false;
    push({Event::MousePos, 0, false, nx, ny, 0, touch});
    return captures() || layer_takes_pointer();
}
void test_pointer(float nx, float ny, bool down) {
    g_quit_pointer_x = nx; g_quit_pointer_y = ny;
    push({Event::MousePos, 0, false, nx, ny, 0, false});
    push({Event::MouseButton, 0, down, 0, 0, 0, false});
}
// The capture and navigation order is shared with the game-free SDL UI regression.
void prepare_menu_input(ImGuiIO& io, bool open, bool mouse_used) {
    U.capture_completed = false;
    const bool capturing_at_start = U.cap_action >= 0;
    apply_capture();
    std::copy(std::begin(U.prev), std::end(U.prev), U.nav_prev.begin());
    std::copy(std::begin(U.values), std::end(U.values), U.nav_values.begin());
    const auto quit = g_quit_shortcut.load();
    const bool opening_quit = quit == QuitShortcut::PendingGame || quit == QuitShortcut::PendingSettings;
    // The opening chord must not activate a Settings control before the confirmation is drawn.
    U.capture_navigation_gate.filter(U.nav_values.data(), capturing_at_start || U.capture_completed || opening_quit);
    const int face[4] = {input_map::menu_input(input_map::kA), input_map::menu_input(input_map::kB),
                          input_map::menu_input(input_map::kX), input_map::menu_input(input_map::kY)};
    U.gamepad_navigation.feed(io, U.nav_values.data(), U.nav_prev.data(), open && U.cap_action < 0 && !capturing_at_start, mouse_used, face);  // the text prompt reads the controller itself
    popup::controller_nav() = (io.ConfigFlags & ImGuiConfigFlags_NavEnableGamepad) != 0;  // dialogs: a selection, stick scrolling
}
bool pointer_shortcut(int code, bool down) {
    if (g_no_host_mouse || captures()) return false;
    const int action = input_map::shortcut_for_key(input_map::current(), code, 0);
    if (action < 0) return false;
    if (down) activate_shortcut(action);
    return true;
}
bool mouse_button(int button, bool down, bool touch) {
    if (!captures() && layer_takes_pointer() && !g_no_host_mouse) {
        if (button >= 0 && button < 5) push({Event::MouseButton, button, down, 0, 0, 0, touch});
        return true;
    }
    if (!captures() || g_no_host_mouse) return false;
    if (button < 0 || button >= 5) return true;
    if (!touch && g_capturing_keys.load() && down) {
        g_capture_mods = 0; g_capture_key = input_map::kMouse1 + button;
        return true;
    }
    push({Event::MouseButton, button, down, 0, 0, 0, touch});
    return true;
}
bool mouse_wheel(float dx, float dy) {
    if (!captures() && layer_takes_pointer() && !g_no_host_mouse) {
        push({Event::Wheel, 0, false, dx, dy, 0});
        return true;
    }
    if (!captures() || g_no_host_mouse) return false;
    if (g_capturing_keys.load() && dy != 0) {
        g_capture_mods = 0; g_capture_key = dy > 0 ? input_map::kWheelUp : input_map::kWheelDown;
        return true;
    }
    push({Event::Wheel, 0, false, dx, dy, 0});
    return true;
}
void set_android_screen_dpi(float dpi) { g_android_dpi = dpi; }
void set_density(float d) { g_density = d > 0.5f ? d : 1.0f; }

ImDrawData* frame(float pw, float ph, void (*renderer_init)()) {
    static TestSwitch test = parse_test();
    static bool prefs_read = false;
    if (!prefs_read) {
        prefs_read = true;
        std::string v;
        if (hostui::get("perfOverlay", v))
            g_perf = int(v == "1" ? PerfOverlay::Full : v == "2" ? PerfOverlay::Minimal : PerfOverlay::Off);
        // the saved controller choice (WWHD_PRO_CONTROLLER wins); it also hides or shows the GamePad screen
        if (!getenv("WWHD_PRO_CONTROLLER") && hostui::get("proController", v))
            hostui::post([pro = v == "1"] { hostui::set_pro_controller(pro); });
        // the iPhone GamePad: its paired phones, and on if it was (WWHD_REMOTE_PAD starts it anyway)
        remote_pad::load_paired(hostui::get("remotePadPhones", v) ? v : std::string());  // (also when none is saved)
        if (remote_pad::host_supported() && hostui::get("remotePad", v) && v == "1") remote_pad::set_enabled(true);
        // the saved rumble choice (WWHD_RUMBLE wins)
        if (!rumble::env_override() && hostui::get("rumble", v)) rumble::set_enabled(v != "0");
#ifdef __ANDROID__
        if (!phone_rumble::env_override() && hostui::get("phoneRumble", v)) phone_rumble::choice = phone_rumble::parse(v.c_str());
        // the saved "Keep off the fastest cores" (WWHD_AVOID_FASTEST_CORES wins)
        if (!core_choice::env_override() && hostui::get("avoidFastestCores", v)) core_choice::choose(v == "1");
#endif
        // the saved aspect ratio (WWHD_ASPECT wins; issue #108: it was not remembered)
        if(!getenv("WWHD_FOV_SCALE")&&hostui::get("gameplayFovScale",v))aspect::set_fov_scale(strtof(v.c_str(),nullptr));
        // the saved dynamic resolution (WWHD_DYNRES_MIN wins)
        if (!dynres::min_from_env() && hostui::get("dynResMin", v)) dynres::set_min(strtof(v.c_str(), nullptr));
        if (!getenv("WWHD_ASPECT") && hostui::get("aspectMode", v)) {
            const int m = atoi(v.c_str());
            if (aspect::is_preset(m)) aspect::set_mode(m);
        }
        if (!getenv("WWHD_HUD_ASPECT") && hostui::get("hudAspectMode", v)) {
            const int m = atoi(v.c_str());
            if (m >= 0 && m < aspect::kHudModes) aspect::set_hud_mode(m);
        }
        // the saved gyro settings (WWHD_GYRO overrides the source)
        hostui::post([] { load_gyro(); });
    }
    if (!test.done && render::frame_count() + 1 >= test.at) {
        test.done = true;
        if (test.tab >= 0) U.select_tab = U.tab = test.tab;
        if (test.open) set_open(true);
        if (test.quit) g_test_quit = true;
        if (test.perf) g_perf = int(PerfOverlay::Full);
        if (test.perf_minimal) g_perf = int(PerfOverlay::Minimal);
        LOG("[overlay] test switch: %s", getenv("WWHD_TEST_OVERLAY"));
    }
    // WWHD_TEST_OVERLAY_CLOSE=<TV frame>: the menu closed again (a test that opened it goes on playing)
    static uint64_t test_close = getenv("WWHD_TEST_OVERLAY_CLOSE") ? strtoull(getenv("WWHD_TEST_OVERLAY_CLOSE"), nullptr, 10) : 0;
    if (test_close && render::frame_count() + 1 >= test_close) {
        test_close = 0;
        set_open(false);
        LOG("[overlay] test switch: closed");
    }
#ifdef WWHD_HAS_VULKAN
    // debug: WWHD_TEST_PRESENT_MODE=mailbox@330 picks Graphics > Presentation at TV frame 330, as the
    // radio button does (the swapchains are recreated)
    static const char* tpm = getenv("WWHD_TEST_PRESENT_MODE");
    if (tpm) {
        const char* at = strchr(tpm, '@');
        if (render::frame_count() + 1 >= (at ? strtoull(at + 1, nullptr, 10) : 1)) {
            std::string m(tpm, at ? at - tpm : strlen(tpm));
            int mode = m == "mailbox" ? gfxvk::kPresentMailbox : m == "immediate" ? gfxvk::kPresentImmediate : gfxvk::kPresentFifo;
            LOG("[overlay] test: presentation %s", m.c_str());
            post_changed([mode] { gfxvk::set_present_mode(mode); });
            tpm = nullptr;
        }
    }
#endif
    // debug: WWHD_TEST_PROFILING=1@600 (or 0@N) sets Graphics > Detailed performance profiling at TV
    // frame N, as the checkbox does (saved too)
    static const char* tprof = getenv("WWHD_TEST_PROFILING");
    if (tprof) {
        const char* at = strchr(tprof, '@');
        if (render::frame_count() + 1 >= (at ? strtoull(at + 1, nullptr, 10) : 1)) {
            const bool on = tprof[0] == '1';
            LOG("[overlay] test: detailed performance profiling %s", on ? "on" : "off");
            rprof::set_requested(on);
            hostui::post([on] { hostui::set(rprof::kSettingKey, on ? "1" : "0"); });
            tprof = nullptr;
        }
    }
    // debug: WWHD_TEST_BG_SHADERS=fast@600 (or 0@N) sets Graphics > Shader compile at TV frame N, as the
    // radio buttons do (saved too)
    static const char* tbg = getenv("WWHD_TEST_BG_SHADERS");
    if (tbg) {
        const char* at = strchr(tbg, '@');
        if (render::frame_count() + 1 >= (at ? strtoull(at + 1, nullptr, 10) : 1)) {
            const std::string value(tbg, at ? size_t(at - tbg) : strlen(tbg));
            const auto l = bgshaders::parse_level(value.c_str());
            LOG("[overlay] test: shader compile %s", bgshaders::level_name(l));
            bgshaders::set_level(l);
            hostui::post([l] { hostui::set(bgshaders::kSettingKey, bgshaders::level_value(l)); });
            tbg = nullptr;
        }
    }
    // the iPhone GamePad: a phone asks to pair (Settings opens with the code); a changed list is saved
    if (remote_pad::take_pairing_request() && !is_open()) {
        g_pairing_opened_menu = true;
        set_open(true, OpenReason::API);
    }
    if (std::string phones; remote_pad::take_paired_changed(phones))
        hostui::post([phones] { hostui::set("remotePadPhones", phones); });
    const double t = now_s();
    if (U.last_present > 0) {
        U.frame_ms[U.frame_i] = (float)((t - U.last_present) * 1000.0);
        U.frame_i = (U.frame_i + 1) % 120;
    }
    U.last_present = t;
    g_last_frame = t;
    g_average.sample(t, gx2::flips_presented(), interp::executed_steps(), int(render::active()),
                     interp::mode(), interp::fps(), hostui::res_scale());
#if WWHD_DECOMP
    g_t60_rate.sample(t);
#endif
    read_controller();
    // the game's text prompt shows unless the menu is open over it (the menu has the input then)
    const PerfOverlay perfMode = perf_mode();
    const bool open = is_open(), perf = perfMode != PerfOverlay::Off, text = !open && text_entry::active();
    if (wwhd_trace::enabled()) {
        wwhd_trace::sink = [](const char* line) { LOG("[overlay-trace] %s",line); };
        wwhd_trace::open = open;
        static bool was_open = false;
        if (open && !was_open) { U.gamepad_navigation.reset_trace(); wwhd_trace::emit("open frame=%d", U.init ? ImGui::GetFrameCount() : 0); }
        was_open = open;
    }
    perf::set_demand(perf, open && shown_builtin() == kGraphics, perfMode == PerfOverlay::Full);
    // Headless report QA uses the same formatter as the clipboard button; no clipboard mutation.
    // WWHD_TEST_PERF_REPORT=file (at WWHD_TEST_PERF_REPORT_AT presented frames, default 300), or
    // file@frames,file@frames,... for several reports in one run
    struct TestReport { std::string path; uint64_t at; bool written; };
    static std::vector<TestReport> testReports = [] {
        std::vector<TestReport> list;
        const char* e = getenv("WWHD_TEST_PERF_REPORT");
        const char* a = getenv("WWHD_TEST_PERF_REPORT_AT");
        const uint64_t defaultAt = a ? strtoull(a, nullptr, 10) : 300;
        for (std::string rest = e ? e : ""; !rest.empty();) {
            const size_t comma = rest.find(',');
            std::string item = rest.substr(0, comma);
            rest = comma == std::string::npos ? "" : rest.substr(comma + 1);
            const size_t at = item.rfind('@');
            if (at != std::string::npos && at + 1 < item.size() && isdigit((unsigned char)item[at + 1]))
                list.push_back({item.substr(0, at), strtoull(item.c_str() + at + 1, nullptr, 10), false});
            else if (!item.empty()) list.push_back({item, defaultAt, false});
        }
        return list;
    }();
    for (TestReport& r : testReports)
        if (!r.written && gx2::flips_presented() >= r.at)
            if (FILE* f = fopen(r.path.c_str(), "w")) {
                const std::string report = performance_report();
                fwrite(report.data(), 1, report.size(), f); fclose(f);
                r.written = true;
            }
    // save state notices (saved, refused during a cutscene, loaded into another Quest Log) show over the
    // game for a few seconds while the menu is closed (the window title is not visible everywhere)
    std::string toast = open ? std::string() : ss::last_message();
    // the platform's layers over the game (extensions.h): which draw this frame; their notice replaces
    // the save state notice
    const std::vector<ext::FrameLayer>& layers = ext::frame_layers();
    static std::vector<const ext::FrameLayer*> drawn_layers;
    drawn_layers.clear();
    if (!open)
        for (const ext::FrameLayer& layer : layers) {
            std::string line;
            if (layer.wanted(line)) drawn_layers.push_back(&layer);
            if (!line.empty()) toast = std::move(line);
        }
    const bool stereoPointer=stereo::frame.mode!=stereo::Off && g_stereo_pointer_visible.load()
#ifdef WWHD_SDL_HOST
        && window_target::selected.load()==window_target::Window::TV
#endif
        ;
    U.linearized = false;
    // a mod install keeps running (and shows its progress) while the menu is closed
    const bool mods_busy = !setup_run.id.empty() || (U.init && modsui::wants_background()) || modsui::startup_notice_pending() ||
                           mods::packages::toasts_waiting();  // a notice posted while nothing was drawn
    if (!open) gfx::g_pip_preview=false;
    if (!open && !perf && !text && toast.empty() && !guesthud::active() && !file_select_quit::visible() && !mods_busy && !stereoPointer && drawn_layers.empty()) {
        if (U.init) {  // forget events and pressed keys while nothing is shown
            std::lock_guard<std::mutex> lk(g_mu);
            g_events.clear();
        }
        menu_sounds::observe({});  // Settings closed: its closing sound (menu_sounds.h)
        return nullptr;
    }
    if (pw < 16 || ph < 16) return nullptr;
    if (!U.init) {
        init_context();
        if (renderer_init) renderer_init();
    }
    ImGuiIO& io = ImGui::GetIO();
    // UI scale: HiDPI backing scale, and larger on large windows (a TV across the room)
#ifdef __ANDROID__
    static const bool loadedUiSize = [] {
        std::string saved;
        if (hostui::get("uiSize", saved)) g_ui_size = std::clamp(atoi(saved.c_str()), 0, 3);
        return true;
    }();
    (void)loadedUiSize;
    // phones get a more compact layout than tablets and handhelds (mobile_ui.h); a UI size the player chose decides
    const mobile_ui::Layout ui = mobile_ui::layout(g_android_dpi, g_density, g_ui_size, float(pw), float(ph));
    mobile_ui::apply_touch_style(ImGui::GetStyle(), ui);
    const float scale = ui.scale;
#else
    const float scale = mobile_ui::desktop_scale(g_density.load(), float(ph));
#endif
    io.DisplaySize = ImVec2(pw / scale, ph / scale);
    io.DisplayFramebufferScale = ImVec2(scale, scale);
    io.MouseDrawCursor=stereoPointer;
    // Refresh a stationary pointer too: resizing/HiDPI can change DisplaySize.
    const ImVec2 pointer=pointer_position(U.mouse_position.x,U.mouse_position.y,io.DisplaySize);
    overlay_trace::mouse_pos(io,pointer.x,pointer.y);
    io.DeltaTime = U.last_time > 0 ? (float)std::clamp(t - U.last_time, 1e-4, 0.25) : 1.0f / 60.0f;
    U.last_time = t;
    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        events.swap(g_events);
    }
    bool mouse_used = false;
    for (const Event& e : events) {
        if (wwhd_trace::enabled() && open && e.kind == Event::Key)
            wwhd_trace::emit("event kind=%d code=%d down=%d x=%.6f y=%.6f mods=%d", int(e.kind), e.code, e.down, e.x, e.y, e.mods);
        switch (e.kind) {
        case Event::Key:
            io.AddKeyEvent(ImGuiMod_Shift, e.mods & kShift);
            io.AddKeyEvent(ImGuiMod_Ctrl, e.mods & kCtrl);
            io.AddKeyEvent(ImGuiMod_Alt, e.mods & kAlt);
            io.AddKeyEvent(ImGuiMod_Super, e.mods & kSuper);
            if (ImGuiKey k = imgui_key(e.code); k != ImGuiKey_None) io.AddKeyEvent(k, e.down);
            break;
        case Event::MousePos:
            io.AddMouseSourceEvent(e.touch ? ImGuiMouseSource_TouchScreen : ImGuiMouseSource_Mouse);
            mouse_used |= e.x != U.mouse_position.x || e.y != U.mouse_position.y;
            U.mouse_position = ImVec2(e.x, e.y);
            {
                const ImVec2 p=pointer_position(e.x,e.y,io.DisplaySize);
                overlay_trace::mouse_pos(io,p.x,p.y);
            }
            break;
        case Event::MouseButton: io.AddMouseSourceEvent(e.touch ? ImGuiMouseSource_TouchScreen : ImGuiMouseSource_Mouse); mouse_used = true; overlay_trace::mouse_button(io, e.code, e.down); break;
        case Event::Wheel: mouse_used |= e.x != 0 || e.y != 0; overlay_trace::wheel(io, e.x, e.y); break;
        case Event::Text: io.AddInputCharactersUTF8(e.text.c_str()); break;
        case Event::Focus:
            // Clear ImGui keys/buttons in event order; the overlay stays active on the other window.
            release_focus_inputs(io);
            break;
        default: break;
        }
    }
    prepare_menu_input(io, open, mouse_used);
    merge_japanese_font();
    ImGui::NewFrame();
    setup_run_tick();
    modsui::tick(mods_host(), open);
    if (!open && !g_restart_notice.started()) restart_notice_frame(false);
    touch_question_check(open);
    const int layer = open ? 0 : layer_mode();
    g_wants_text = (open || layer) && io.WantTextInput;
    guesthud::set_tv_hud_anchor_extra(aspect::hud_anchor_extra(1280.0f));
    guesthud::frame();
    if (!open && !text) file_select_quit::frame(io.DisplaySize.x, io.DisplaySize.y);
    gfx::g_pip_preview=false;
    if (open) settings_window();
    else modsui::background(mods_host());
    g_dialog_open = open && ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    {
        // the game's menu sounds for what happened in Settings this frame (menu_sounds.h)
        const ImGuiContext& g = *ImGui::GetCurrentContext();
        menu_sounds::Frame mf;
        mf.open = open && is_open();  // (closed by B or the close button this frame: its closing sound)
        if (mf.open) {
            mf.tab = U.tab;
            mf.moved = g.NavJustMovedToId != 0 && g.NavCursorVisible;
            mf.activated = g.ActiveId != 0 && g.ActiveIdIsJustActivated;
            mf.edited = g.ActiveIdHasBeenEditedThisFrame;
            mf.popups = g.OpenPopupStack.Size;
            mf.back = navigation_pressed(input_map::menu_input(input_map::kB)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        }
        menu_sounds::observe(mf);
    }
    pip_live_drag();
    if (text) {
        float pad[input_map::kPadCount];
        std::copy(std::begin(U.values), std::end(U.values), pad);
        if (g_no_host) test_pad(pad);  // WWHD_TEST_PAD drives the on-screen keyboard in test runs
        if (text_entry::draw(pad)) {
            // answered: the button that confirmed stays from the game until released (release_gate.h)
            for (auto& k : g_held_keys) k = false;
        }
    }
    bool covered = false;  // a platform layer drew over the whole picture: no notice
    for (const ext::FrameLayer* layer : drawn_layers) covered |= layer->draw(io.DisplaySize.x, io.DisplaySize.y);
    if (perfMode == PerfOverlay::Full) perf_window(open);
    else if (perfMode == PerfOverlay::Minimal) perf_line();
    if (!toast.empty() && !covered) {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y - 24), ImGuiCond_Always, ImVec2(0.5f, 1.0f));
        ImGui::SetNextWindowBgAlpha(0.7f);
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(io.DisplaySize.x * 0.8f, FLT_MAX));
        const ImGuiWindowFlags fl = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
        if (ImGui::Begin("##savestate_notice", nullptr, fl)) {
            ImGui::PushTextWrapPos(io.DisplaySize.x * 0.75f);
            ImGui::TextUnformatted(toast.c_str());
            ImGui::PopTextWrapPos();
        }
        ImGui::End();
    }
    g_layer_mouse = !open && layer && io.WantCaptureMouse;
    // test aid: WWHD_TEST_LOG_HOVER=1 logs the window under the pointer when it changes, and each click
    static const bool log_hover = getenv("WWHD_TEST_LOG_HOVER") != nullptr;
    if (log_hover) {
        static std::string last;
        const ImGuiWindow* hw = ImGui::GetCurrentContext()->HoveredWindow;
        std::string now = hw ? hw->Name : "(none)";
        const ImGuiID hid = ImGui::GetHoveredID();
        if (now != last || io.MouseClicked[0] || io.MouseClicked[1])
            LOG("[overlay] hover: %s id %08x at %.0f %.0f (layer %d, clicked %d/%d, open %d)", now.c_str(), hid, io.MousePos.x,
                io.MousePos.y, layer, io.MouseClicked[0], io.MouseClicked[1], open);
        if (io.MouseClicked[0]) {  // the windows under the pointer's reach, back to front
            std::string order;
            for (ImGuiWindow* w : ImGui::GetCurrentContext()->Windows)
                if (w->Active && (!(w->Flags & ImGuiWindowFlags_ChildWindow) || w->DockNode))
                    order += std::string(w->Name) + (w->DockNode ? " (docked)" : "") + " | ";
            LOG("[overlay] windows back to front: %s", order.c_str());
        }
        last = std::move(now);
    }
    ImGui::Render();
    overlay_trace::state();
    return ImGui::GetDrawData();
}

void linearize_colors(ImDrawData* d,bool fresh_copy) {
    if (!d || (!fresh_copy && U.linearized)) return;
    if (!fresh_copy) U.linearized = true;
    static uint8_t table[256];
    static bool made = false;
    if (!made) {
        for (int i = 0; i < 256; i++) {
            float c = i / 255.0f;
            c = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
            table[i] = (uint8_t)std::lround(c * 255.0f);
        }
        made = true;
    }
    for (ImDrawList* l : d->CmdLists)
        for (ImDrawVert& v : l->VtxBuffer) {
            uint32_t c = v.col;
            v.col = (c & 0xFF000000u) | (uint32_t)table[(c >> 16) & 0xFF] << 16 | (uint32_t)table[(c >> 8) & 0xFF] << 8 |
                    table[c & 0xFF];
        }
}

// WWHD_TEST_PAD's controller inputs now (see test_pad), for the hosts' WWHD_TEST_PAD_GAME
void test_pad_values(float* v) { test_pad(v); }

}  // namespace overlay
