// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// The VR launcher (docs/VR_LAUNCHER.md): sets the VR settings before the game starts and starts it, normally or in
// VR. SDL3 + Dear ImGui with the SDL_Renderer backend, as the setup program (tools/installer/gui).
//
// One source of truth: the settings are the game's own settings file (host::config_dir()/settings.ini, the same
// rule the game uses: portable folder, %APPDATA%\WWHD, $XDG_CONFIG_HOME/wwhd ...), read and written through
// vr/vr_settings_file.h with the definitions, defaults and ranges of vr/vr_config.h and vr/vr_bindings.h. The
// launcher writes only the vr.* keys and the game graphics keys it shows (resScale, fxaa, aniso, perfOverlay,
// prepareShaders, logFile);
// everything else in the file stays as it is. Its own state (where the game is) goes to vr-launcher.ini next to it.
//
// The game does not need the launcher: it reads the same file at start (and the settings overlay, F1, changes the
// same settings while it runs). The game keeps its settings in memory and rewrites the file when one of them
// changes, so the launcher does not save while a game it started is running.
#define NOMINMAX
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "launcher_theme.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define XR_NO_PROTOTYPES
#ifdef __ANDROID__
#include <jni.h>
#define XR_USE_PLATFORM_ANDROID  // the loader's and the instance's Android structures, as the game (openxr_session.h)
#endif
#include <openxr/openxr.h>
#ifdef __ANDROID__
#include <openxr/openxr_platform.h>
#endif

#include "launcher_xr.h"  // (Show Launcher in Headset: the launcher's picture on a panel in the headset, desktop builds)
#include "extract_runner.h"
#include "dll_loader.h"
#include "gfx/vulkan/ngx_core.h"
#include "game_install.h"
#include "platform/host.h"
#include "build_info.h"
#include "platform/start_folder.h"
#include "vr/vr_bindings.h"
#include "vr/vr_config.h"
#include "vr/vr_settings_file.h"
#include "steamvr_binding.h"
#include "../installer/gui/path_text.h"  // (a typed, pasted or dropped path: quotes, file:// URLs, ~)
#if defined(__linux__) && !defined(__ANDROID__)
// (the Extract game tab's Browse buttons on Linux: the installer's own picker, not SDL's; linux_pick_async.h)
#include "../installer/gui/linux_pick_async.h"
#endif
#include <fstream>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#else
#include <dlfcn.h>
#endif
#ifdef __ANDROID__
#include <algorithm>
#include <jni.h>
#include <unistd.h>
#endif

namespace {

// ---------------------------------------------------------------------------------------------
// files

std::string settings_path() {
    if (const char* e = SDL_getenv("WWHD_SETTINGS")) return e;
    return host::config_dir() + "/settings.ini";
}
std::string launcher_path() { return host::config_dir() + "/vr-launcher.ini"; }
// (2026-12-08) Show Launcher in Headset (launcher_xr.h): the launcher's own setting, launcher.showInHeadset in
// vr-launcher.ini, written as soon as the checkbox changes (not with Save: it is the launcher's, not the game's)
bool g_showInHeadset = false;
bool replace(const std::string& from, const std::string& to) { return host::replace_file(from, to); }
std::string utf8(const std::filesystem::path& p) {
    const auto u = p.u8string();
    return std::string(u.begin(), u.end());
}
// "~" or "~/..." in a saved path: the current user's home folder (the game is started without a shell, which
// would otherwise expand it), so vr-launcher.ini need not name one user's home
std::string expand_home(const std::string& p) {
    if (p.empty() || p[0] != '~' || (p.size() > 1 && p[1] != '/' && p[1] != '\\')) return p;
    const char* home = SDL_GetUserFolder(SDL_FOLDER_HOME);  // ends with a separator
    if (!home || !*home) return p;
    std::string h = home;
    while (h.size() > 1 && (h.back() == '/' || h.back() == '\\')) h.pop_back();
    return h + p.substr(1);
}
bool exists(const std::string& p) {
    std::error_code ec;
    return !p.empty() && std::filesystem::exists(std::filesystem::u8path(expand_home(p)), ec);
}

// the game's graphics settings the launcher shows (their keys and values as the game saves them)
struct GameGraphics {
    // (as the game: PC VR at 3x unless one is saved, vr_vulkan.cpp apply_vr_res_default; the launcher starts VR)
#if defined(__ANDROID__) || defined(__aarch64__)
    float resScale = 1;
#else
    float resScale = 3;
#endif
    bool fxaa = false, aniso = true, perfOverlay = false;
    bool prepareShaders = true;  // (the game's Prepare shaders at start, gfx/shader_prepare.h: missing = on)
    ngx::Mode dlss = ngx::Mode::Off;  // NVIDIA DLSS ("dlss", docs/VR_DLSS.md); the game runs Off unless it is offered
    bool dlss5 = false;               // DLSS 5 Neural Rendering ("dlss5"): its own toggle
    ngx::NrSettings nr;               // and its own settings ("dlss5.*", ngx_core.h NrSettings)
    std::vector<std::string> dlls;    // Extra DLLs ("extraDlls", dll_loader.h): loaded from where they are at every start
    // the game's log file ("logFile", main.cpp start_log_file; F1 > Graphics > Write a log file): captures/wwhd.log.
    // On unless saved off, on every platform (as the game reads it)
    bool logFile = true;
};
constexpr float kResScales[] = {1.0f, 1.5f, 2.0f, 3.0f, 4.0f};  // (4x: added 2026-11-04 for PC VR)
GameGraphics read_graphics(const vr::settings::File& f) {
    GameGraphics g;
    std::string v;
    float x;
    if (f.get("resScale", v) && vr::parse_float(v, x)) {
        g.resScale = kResScales[0];
        for (float s : kResScales)
            if (std::fabs(s - x) < std::fabs(g.resScale - x)) g.resScale = s;
    }
    if (f.get("fxaa", v)) vr::parse_bool(v, g.fxaa);
    if (f.get("aniso", v)) vr::parse_bool(v, g.aniso);
    if (f.get("perfOverlay", v)) vr::parse_bool(v, g.perfOverlay);
    if (f.get("prepareShaders", v)) vr::parse_bool(v, g.prepareShaders);
    if (f.get("dlss", v)) g.dlss = ngx::parse_mode(v);
    if (f.get("dlss5", v)) vr::parse_bool(v, g.dlss5);
    g.nr = ngx::nr_from_kv([&](const char* k, std::string& out) { return f.get(k, out); });
    if (f.get(dll_loader::kSettingKey, v)) g.dlls = dll_loader::split_setting(v);
    if (f.get("logFile", v)) vr::parse_bool(v, g.logFile);
    return g;
}
void write_graphics(vr::settings::File& f, const GameGraphics& g, const GameGraphics& loaded) {
    // only what the player changed here: a value the launcher merely showed is not rewritten
    char buf[16];
    if (g.resScale != loaded.resScale) { std::snprintf(buf, sizeof buf, "%g", double(g.resScale)); f.set("resScale", buf); }
    if (g.fxaa != loaded.fxaa) f.set("fxaa", g.fxaa ? "1" : "0");
    if (g.aniso != loaded.aniso) f.set("aniso", g.aniso ? "1" : "0");
    if (g.perfOverlay != loaded.perfOverlay) f.set("perfOverlay", g.perfOverlay ? "1" : "0");
    if (g.prepareShaders != loaded.prepareShaders) f.set("prepareShaders", g.prepareShaders ? "1" : "0");
    if (g.dlss != loaded.dlss) f.set("dlss", ngx::mode_key(g.dlss));
    if (g.dlss5 != loaded.dlss5) f.set("dlss5", g.dlss5 ? "1" : "0");
    if (g.dlls != loaded.dlls) f.set(dll_loader::kSettingKey, dll_loader::join_setting(g.dlls));
    if (g.logFile != loaded.logFile) f.set("logFile", g.logFile ? "1" : "0");
    const auto now = ngx::nr_to_kv(g.nr), was = ngx::nr_to_kv(loaded.nr);
    for (size_t i = 0; i < now.size(); ++i)
        if (now[i].second != was[i].second) f.set(now[i].first, now[i].second);
}

// ---------------------------------------------------------------------------------------------
// OpenXR: which runtime is active (from its manifest, nothing started), and on request whether a headset is there

std::string read_text(const std::string& path) {
    std::FILE* f = nullptr;
#ifdef _WIN32
    f = _wfopen(std::filesystem::u8path(path).c_str(), L"rb");
#else
    f = std::fopen(path.c_str(), "rb");
#endif
    if (!f) return {};
    std::string s;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    std::fclose(f);
    return s;
}
// the "name" of the manifest's "runtime" object (a small search: the manifest format is fixed)
std::string manifest_name(const std::string& json) {
    size_t r = json.find("\"runtime\"");
    size_t k = json.find("\"name\"", r == std::string::npos ? 0 : r);
    if (k == std::string::npos) return {};
    size_t q1 = json.find('"', json.find(':', k) + 1);
    size_t q2 = q1 == std::string::npos ? q1 : json.find('"', q1 + 1);
    return q2 == std::string::npos ? std::string() : json.substr(q1 + 1, q2 - q1 - 1);
}
struct RuntimeInfo {
    std::string manifest, name;
};
RuntimeInfo active_runtime() {
    RuntimeInfo r;
    if (const char* e = SDL_getenv("XR_RUNTIME_JSON"); e && *e) r.manifest = e;
#ifdef _WIN32
    if (r.manifest.empty()) {
        wchar_t buf[1024];
        DWORD size = sizeof buf;
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", L"ActiveRuntime", RRF_RT_REG_SZ, nullptr, buf,
                         &size) == ERROR_SUCCESS) {
            int n = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
            std::string u(n > 0 ? size_t(n - 1) : 0, '\0');
            if (n > 1) WideCharToMultiByte(CP_UTF8, 0, buf, -1, u.data(), n, nullptr, nullptr);
            r.manifest = u;
        }
    }
#else
    if (r.manifest.empty()) {
        std::vector<std::string> candidates;
        if (const char* x = SDL_getenv("XDG_CONFIG_HOME"); x && *x) candidates.push_back(std::string(x) + "/openxr/1/active_runtime.json");
        if (const char* h = SDL_getenv("HOME"); h && *h) candidates.push_back(std::string(h) + "/.config/openxr/1/active_runtime.json");
        candidates.push_back("/etc/xdg/openxr/1/active_runtime.json");
        candidates.push_back("/usr/share/openxr/1/active_runtime.json");
        for (const auto& c : candidates)
            if (exists(c)) { r.manifest = c; break; }
    }
#endif
    if (!r.manifest.empty()) r.name = manifest_name(read_text(r.manifest));
    return r;
}

struct Probe {
    std::atomic<bool> running{false};
    std::mutex mutex;
    bool done = false, loader = false, instance = false, headset = false, refreshRateExt = false;
    // what the runtime offers for the upscaling and frame synthesis choices (Graphics: what Auto picks here)
    bool superResolutionExt = false;  // XR_FB_composition_layer_settings (Meta's compositor: Quest Super Resolution)
    bool frameSynthesisExt = false;   // XR_EXT_frame_synthesis or XR_FB_space_warp
    std::string runtime, headsetName, error;
    // the refresh rate (the game's --vr-refresh-probe: Hz the headset runs, the rates the game may ask for); `fresh`
    // until the window has applied it to the settings
    bool refreshKnown = false, fresh = false;
    int streamed = -1;  // the headset is streamed (1), wired (0), not said (-1): Streaming optimal (Detect Headset)
    float refreshHz = 0;
    std::vector<float> offered;
    std::string refreshError, refreshMessage;
    std::string gameExe;  // (the window's choice, read by the worker)
} g_probe;
std::string find_game(const std::string& configured);
bool is_game_itself(const std::string& exe);

#ifndef __ANDROID__
// Runs the game program with one of its probe options (`flag`) and returns the text after its last "<tag>: " line in
// `line`, waiting `seconds` at most. false with `error` set if it could not start or did not answer
bool run_game_probe(const std::string& exe, const char* flag, const std::string& tag, int seconds, std::string& line,
                    std::string& error) {
    const char* argv[] = {exe.c_str(), flag, nullptr};
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)argv);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
    SDL_Process* p = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    if (!p) {
        error = std::string("the game could not be started: ") + SDL_GetError();
        return false;
    }
    // its output until it ends
    SDL_IOStream* out = static_cast<SDL_IOStream*>(SDL_GetPointerProperty(SDL_GetProcessProperties(p), SDL_PROP_PROCESS_STDOUT_POINTER, nullptr));
    std::string text;
    char buf[4096];
    const Uint64 until = SDL_GetTicks() + Uint64(seconds) * 1000;
    while (out && SDL_GetTicks() < until) {
        const size_t n = SDL_ReadIO(out, buf, sizeof buf);
        if (n) { text.append(buf, n); continue; }
        if (SDL_GetIOStatus(out) != SDL_IO_STATUS_NOT_READY) break;
        SDL_Delay(10);
    }
    if (SDL_GetTicks() >= until) SDL_KillProcess(p, true);
    int code = 0;
    SDL_WaitProcess(p, true, &code);
    SDL_DestroyProcess(p);
    const std::string prefix = tag + ": ";
    const size_t at = text.rfind(prefix);
    if (at == std::string::npos) {
        error = "the game did not answer (exit " + std::to_string(code) + ")";
        return false;
    }
    const size_t from = at + prefix.size(), end = text.find('\n', from);
    line = text.substr(from, end == std::string::npos ? std::string::npos : end - from);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return true;
}
#endif

// The headset's refresh rate from the game program (`wwhd --vr-refresh-probe`, vr/vr_probe.cpp): OpenXR tells it only
// to a running session, which the game's own code starts. Only the game itself: the release's program starts the game.
// true with `hz` (and `offered`) read, else `error` says why
#ifdef __ANDROID__
bool android_call(const char* method, const std::vector<std::string>* args);
#endif
bool probe_refresh_rate(const std::string& exe, float& hz, std::vector<float>& offered, int& streamed, std::string& error) {
    streamed = -1;  // (not said: an older game program)
    std::string line;
#ifdef __ANDROID__
    // (2026-11-12, Quest 3 / 3S: Detect Headset found the headset but never its refresh rate) the game activity, started
    // for the probe only (VrLauncherActivity.probeRefreshRate: the launcher stays open behind it), runs the same short
    // session as on a PC and writes its answer line to this file (vr/vr_probe.cpp), then its process ends
    (void)exe;
    // (absolute: the game's process starts in another folder)
    std::error_code ec;
    const std::string out = std::filesystem::absolute(host::config_dir() + "/vr-refresh-probe.txt", ec).string();
    std::filesystem::remove(out, ec);
    const std::vector<std::string> args = {"--vr-refresh-probe", "--vr-refresh-probe-out", out};
    if (!android_call("probeRefreshRate", &args)) {
        error = "the game could not be started to read the refresh rate";
        return false;
    }
    // 40 s at most (the probe gives up after 15 s without a running session; the activity has to start first)
    const Uint64 until = SDL_GetTicks() + 40000;
    std::string text;
    while (SDL_GetTicks() < until) {
        text = read_text(out);
        if (text.find('\n') != std::string::npos) break;
        SDL_Delay(200);
    }
    const std::string prefix = "vr-refresh-probe: ";
    const size_t at = text.rfind(prefix);
    if (at == std::string::npos) {
        error = "the game did not answer (put the headset on, then Detect Headset again)";
        return false;
    }
    line = text.substr(at + prefix.size());
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
#else
    if (exe.empty() || !is_game_itself(exe)) {
        error = "the game program (wwhd) was not found next to the launcher, so the rate could not be read";
        return false;
    }
    // 30 s at most (it gives up after 15 s without a session)
    if (!run_game_probe(exe, "--vr-refresh-probe", "vr-refresh-probe", 30, line, error)) return false;
#endif
    if (!line.compare(0, 6, "error=")) {
        error = line.substr(6);
        return false;
    }
    float current = 0;
    if (std::sscanf(line.c_str(), "current=%f", &current) != 1 || !(current > 0)) {
        error = "the runtime reported no refresh rate";
        return false;
    }
    hz = current;
    offered.clear();
    if (const size_t o = line.find("offered="); o != std::string::npos) {
        const char* c = line.c_str() + o + 8;
        while (*c && *c != ' ') {
            char* end = nullptr;
            const float r = std::strtof(c, &end);
            if (end == c) break;
            if (r > 0) offered.push_back(r);
            c = *end == ',' ? end + 1 : end;
        }
    }
    if (const size_t st = line.find("streamed="); st != std::string::npos) streamed = line[st + 9] == '1' ? 1 : 0;
    return true;
}

void* open_loader() {
#ifdef _WIN32
    const std::wstring dir = std::filesystem::u8path(host::exe_dir()).wstring();
    HMODULE m = LoadLibraryW((dir + L"\\openxr_loader.dll").c_str());
    if (!m) m = LoadLibraryW(L"openxr_loader.dll");
    return m;
#else
    void* m = dlopen((host::exe_dir() + "/libopenxr_loader.so.1").c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!m) m = dlopen("libopenxr_loader.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!m) m = dlopen("libopenxr_loader.so", RTLD_NOW | RTLD_LOCAL);
    return m;
#endif
}
PFN_xrGetInstanceProcAddr loader_gipa(void* m) {
#ifdef _WIN32
    return reinterpret_cast<PFN_xrGetInstanceProcAddr>(GetProcAddress(static_cast<HMODULE>(m), "xrGetInstanceProcAddr"));
#else
    return reinterpret_cast<PFN_xrGetInstanceProcAddr>(dlsym(m, "xrGetInstanceProcAddr"));
#endif
}

// Starts the runtime the way the game would (SteamVR may open), asks for a headset, closes again. A worker thread:
// a runtime that starts slowly never blocks the window.
// gameExe: the game program, for the refresh rate (probe_refresh_rate)
void probe_headset(const std::string& gameExe) {
    if (g_probe.running.exchange(true)) return;
    {
        std::lock_guard<std::mutex> lock(g_probe.mutex);
        g_probe.gameExe = gameExe;
    }
    std::thread([] {
        Probe r;
        void* m = open_loader();
        PFN_xrGetInstanceProcAddr gipa = m ? loader_gipa(m) : nullptr;
        r.loader = gipa != nullptr;
#ifdef __ANDROID__
        // Android (Quest, Steam Frame - Lepton): the loader needs the app's Java VM and context before any other call
        // (XR_KHR_loader_init_android), and the instance the VM and Activity (XR_KHR_android_create_instance), as the
        // game's session does (vr/openxr_session.cpp). The launcher's activity, a global reference kept for the process
        static JavaVM* vm = nullptr;
        static jobject activity = nullptr;
        static bool loaderInitialized = false;
        if (gipa && !activity) {
            JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
            jobject local = env ? static_cast<jobject>(SDL_GetAndroidActivity()) : nullptr;
            if (env && local) {
                env->GetJavaVM(&vm);
                activity = env->NewGlobalRef(local);
                env->DeleteLocalRef(local);
            }
        }
        if (gipa && (!vm || !activity)) {
            r.error = "the Android activity was not available to OpenXR";
            gipa = nullptr;
        }
        if (gipa && !loaderInitialized) {
            PFN_xrInitializeLoaderKHR initializeLoader = nullptr;
            gipa(XR_NULL_HANDLE, "xrInitializeLoaderKHR", reinterpret_cast<PFN_xrVoidFunction*>(&initializeLoader));
            if (initializeLoader) {
                XrLoaderInitInfoAndroidKHR li{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
                li.applicationVM = vm;
                li.applicationContext = activity;
                const XrResult lr = initializeLoader(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR*>(&li));
                if (XR_FAILED(lr)) {
                    r.error = "the OpenXR loader could not start (xrInitializeLoaderKHR " + std::to_string(int(lr)) + ")";
                    gipa = nullptr;
                } else {
                    loaderInitialized = true;
                }
            }
        }
        if (!gipa && r.error.empty())
#else
        if (!gipa)
#endif
        {
            r.error = "the OpenXR loader was not found (openxr_loader.dll / libopenxr_loader.so.1)";
        } else if (gipa) {
            PFN_xrEnumerateInstanceExtensionProperties enumerate = nullptr;
            PFN_xrCreateInstance create = nullptr;
            gipa(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", reinterpret_cast<PFN_xrVoidFunction*>(&enumerate));
            gipa(XR_NULL_HANDLE, "xrCreateInstance", reinterpret_cast<PFN_xrVoidFunction*>(&create));
            uint32_t n = 0;
            if (enumerate && XR_SUCCEEDED(enumerate(nullptr, 0, &n, nullptr))) {
                std::vector<XrExtensionProperties> ext(n, {XR_TYPE_EXTENSION_PROPERTIES});
                enumerate(nullptr, n, &n, ext.data());
                for (const auto& e : ext) {
                    if (!std::strcmp(e.extensionName, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME)) r.refreshRateExt = true;
                    if (!std::strcmp(e.extensionName, "XR_FB_composition_layer_settings")) r.superResolutionExt = true;
                    if (!std::strcmp(e.extensionName, "XR_EXT_frame_synthesis") ||
                        !std::strcmp(e.extensionName, "XR_FB_space_warp"))
                        r.frameSynthesisExt = true;
                }
            }
            XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
            std::snprintf(ci.applicationInfo.applicationName, sizeof ci.applicationInfo.applicationName, "WWHD VR launcher");
            ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
#ifdef __ANDROID__
            const char* androidExtension = XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME;
            XrInstanceCreateInfoAndroidKHR androidInfo{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
            androidInfo.applicationVM = vm;
            androidInfo.applicationActivity = activity;
            ci.next = &androidInfo;
            ci.enabledExtensionCount = 1;
            ci.enabledExtensionNames = &androidExtension;
#endif
            XrInstance instance = XR_NULL_HANDLE;
            XrResult cr = create ? create(&ci, &instance) : XR_ERROR_FUNCTION_UNSUPPORTED;
#ifdef __ANDROID__
            // a runtime that takes only OpenXR 1.1 (Android XR) is asked again with 1.1, as the game does
            if (cr == XR_ERROR_API_VERSION_UNSUPPORTED) {
                ci.applicationInfo.apiVersion = XR_API_VERSION_1_1;
                cr = create(&ci, &instance);
            }
#endif
            if (XR_FAILED(cr)) {
                r.error = "no OpenXR runtime could be started (" + std::to_string(int(cr)) + ")";
            } else {
                r.instance = true;
                PFN_xrGetInstanceProperties props = nullptr;
                PFN_xrGetSystem getSystem = nullptr;
                PFN_xrGetSystemProperties sysProps = nullptr;
                PFN_xrDestroyInstance destroy = nullptr;
                gipa(instance, "xrGetInstanceProperties", reinterpret_cast<PFN_xrVoidFunction*>(&props));
                gipa(instance, "xrGetSystem", reinterpret_cast<PFN_xrVoidFunction*>(&getSystem));
                gipa(instance, "xrGetSystemProperties", reinterpret_cast<PFN_xrVoidFunction*>(&sysProps));
                gipa(instance, "xrDestroyInstance", reinterpret_cast<PFN_xrVoidFunction*>(&destroy));
                XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
                if (props && XR_SUCCEEDED(props(instance, &ip))) {
                    char v[64];
                    std::snprintf(v, sizeof v, " %u.%u.%u", XR_VERSION_MAJOR(ip.runtimeVersion), XR_VERSION_MINOR(ip.runtimeVersion),
                                  XR_VERSION_PATCH(ip.runtimeVersion));
                    r.runtime = std::string(ip.runtimeName) + v;
                }
                XrSystemGetInfo si{XR_TYPE_SYSTEM_GET_INFO};
                si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
                XrSystemId system = XR_NULL_SYSTEM_ID;
                const XrResult sr = getSystem ? getSystem(instance, &si, &system) : XR_ERROR_FUNCTION_UNSUPPORTED;
                if (XR_SUCCEEDED(sr)) {
                    r.headset = true;
                    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
                    if (sysProps && XR_SUCCEEDED(sysProps(instance, system, &sp))) r.headsetName = sp.systemName;
                } else {
                    r.error = sr == XR_ERROR_FORM_FACTOR_UNAVAILABLE ? "the runtime sees no headset (connect it and wake it up)"
                                                                     : "the runtime did not answer for a headset (" + std::to_string(int(sr)) + ")";
                }
                if (destroy) destroy(instance);
            }
        }
        // with a headset, its refresh rate (the game's probe: a short session)
        bool refreshKnown = false;
        float refreshHz = 0;
        std::vector<float> offered;
        std::string refreshError;
        int streamed = -1;
        if (r.headset) {
            std::string exe;
            {
                std::lock_guard<std::mutex> lock(g_probe.mutex);
                exe = g_probe.gameExe;
            }
            refreshKnown = probe_refresh_rate(exe, refreshHz, offered, streamed, refreshError);
        }
        // the loader stays loaded: unloading a runtime that started threads is not safe everywhere
        std::lock_guard<std::mutex> lock(g_probe.mutex);
        g_probe.refreshKnown = refreshKnown;
        g_probe.refreshHz = refreshHz;
        g_probe.offered = offered;
        g_probe.streamed = streamed;
        g_probe.refreshError = refreshError;
        g_probe.fresh = true;
        g_probe.done = true;
        g_probe.loader = r.loader;
        g_probe.instance = r.instance;
        g_probe.headset = r.headset;
        g_probe.refreshRateExt = r.refreshRateExt;
        g_probe.superResolutionExt = r.superResolutionExt;
        g_probe.frameSynthesisExt = r.frameSynthesisExt;
        g_probe.runtime = r.runtime;
        g_probe.headsetName = r.headsetName;
        g_probe.error = r.error;
        g_probe.running = false;
    }).detach();
}

// Detect PC (Graphics > NVIDIA DLSS): the game's NVIDIA check on a device of its own (`wwhd --dlss-probe`,
// gfx/vulkan/ngx_vk.h), which writes dlss-status.ini; the window reads that file again when `fresh`
struct PcProbe {
    std::atomic<bool> running{false};
    std::mutex mutex;
    bool done = false, fresh = false;
    std::string error;  // why the check did not run, empty if it did
    std::string line;   // the probe's own answer ("NVIDIA DLSS ..."), shown if its status file could not be read
} g_pc;

// a finished Detect PC: the status file the game wrote, else the probe's answer itself (a folder it could not write)
ngx::StatusFile read_pc_status(const std::string& line) {
    ngx::StatusFile f = ngx::parse_status_file(read_text(host::config_dir() + "/" + ngx::kStatusFileName));
    if (!f.present && !line.empty() && line.compare(0, 6, "error=")) {
        f.present = true;
        f.status = line;
    }
    return f;
}

// a DLSS 5 model of the player's own next to the game (nvngx_dlssnr.dll, modified or not: NVIDIA publishes none, and
// NGX looks for feature libraries in the program's folder first). Its path, empty if there is none
std::string own_dlss5_copy(const std::string& gameExe) {
    if (gameExe.empty()) return {};
    std::error_code ec;
    const std::filesystem::path dll = std::filesystem::u8path(gameExe).parent_path() / "nvngx_dlssnr.dll";
    if (!std::filesystem::exists(dll, ec)) return {};
    const auto u8 = dll.u8string();
    return std::string(u8.begin(), u8.end());
}

void probe_pc(const std::string& gameExe) {
    if (g_pc.running.exchange(true)) return;
    std::thread([gameExe] {
        std::string error, line;
#ifdef __ANDROID__
        error = "not on Android: NVIDIA DLSS is for PCs with an NVIDIA RTX GPU";
#else
        if (gameExe.empty() || !is_game_itself(gameExe))
            error = "the game program (wwhd) was not found next to the launcher";
        else if (run_game_probe(gameExe, "--dlss-probe", "dlss-probe", 30, line, error) && !line.compare(0, 6, "error="))
            error = line.substr(6);
#endif
        std::lock_guard<std::mutex> lock(g_pc.mutex);
        g_pc.error = error;
        g_pc.line = line;
        g_pc.done = g_pc.fresh = true;
        g_pc.running = false;
    }).detach();
}

// ---------------------------------------------------------------------------------------------
// the game

struct Launch {
    SDL_Process* process = nullptr;
    std::chrono::steady_clock::time_point started;
    std::string message;  // the last launch's result
    bool error = false;
} g_launch;

#ifdef _WIN32
constexpr const char* kGameNames[] = {"wwhd.exe", "wind-waker-hd-vr.exe", "Wind Waker HD.exe"};
#else
constexpr const char* kGameNames[] = {"wwhd", "wind-waker-hd-vr", "wind-waker-hd"};
#endif

#ifdef __ANDROID__
// Android (docs/VR_ANDROID.md, "The VR launcher"): the launcher is its own activity (VrLauncherActivity, its own
// process); the game is the app's game activity. These call the launcher activity's Java methods: launchGame(String[])
// starts the game activity with these arguments and closes the launcher, openSetup() the app's setup screens
bool android_call(const char* method, const std::vector<std::string>* args) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = env ? static_cast<jobject>(SDL_GetAndroidActivity()) : nullptr;
    if (!env || !activity) return false;
    jclass cls = env->GetObjectClass(activity);
    jmethodID m = env->GetMethodID(cls, method, args ? "([Ljava/lang/String;)V" : "()V");
    bool ok = m != nullptr;
    if (ok && args) {
        jclass str = env->FindClass("java/lang/String");
        jobjectArray a = env->NewObjectArray(jsize(args->size()), str, nullptr);
        for (size_t i = 0; i < args->size(); ++i) {
            jstring v = env->NewStringUTF((*args)[i].c_str());
            env->SetObjectArrayElement(a, jsize(i), v);
            env->DeleteLocalRef(v);
        }
        env->CallVoidMethod(activity, m, a);
        env->DeleteLocalRef(a);
        env->DeleteLocalRef(str);
    } else if (ok) {
        env->CallVoidMethod(activity, m);
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        ok = false;
    }
    env->DeleteLocalRef(cls);
    env->DeleteLocalRef(activity);
    return ok;
}
// a launcher activity method returning a long (one string argument) or a boolean (none)
long long android_call_long(const char* method, const std::string& arg) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = env ? static_cast<jobject>(SDL_GetAndroidActivity()) : nullptr;
    if (!env || !activity) return -1;
    jclass cls = env->GetObjectClass(activity);
    jmethodID m = env->GetMethodID(cls, method, "(Ljava/lang/String;)J");
    long long r = -1;
    if (m) {
        jstring a = env->NewStringUTF(arg.c_str());
        r = env->CallLongMethod(activity, m, a);
        env->DeleteLocalRef(a);
    }
    if (env->ExceptionCheck()) { env->ExceptionClear(); r = -1; }
    env->DeleteLocalRef(cls);
    env->DeleteLocalRef(activity);
    return r;
}
bool android_call_bool(const char* method) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = env ? static_cast<jobject>(SDL_GetAndroidActivity()) : nullptr;
    if (!env || !activity) return false;
    jclass cls = env->GetObjectClass(activity);
    jmethodID m = env->GetMethodID(cls, method, "()Z");
    bool r = m && env->CallBooleanMethod(activity, m);
    if (env->ExceptionCheck()) { env->ExceptionClear(); r = false; }
    env->DeleteLocalRef(cls);
    env->DeleteLocalRef(activity);
    return r;
}
// the app's external files folder (where the game runs, its settings and its default game folder "game")
std::string android_files() {
    const char* d = SDL_GetAndroidExternalStoragePath();
    return d ? d : "";
}
#endif

// The game to start: the configured one, else next to the launcher the game itself (source builds) or the release's
// setup program (which starts the prepared game and passes --vr / --no-vr on)
std::string find_game(const std::string& configured) {
#ifdef __ANDROID__
    (void)configured;
    return "android";  // (the app's game activity: always there)
#endif
    if (exists(configured)) return expand_home(configured);
    for (const char* n : kGameNames) {
        const std::string p = host::exe_dir() + "/" + n;
        if (exists(p)) return p;
    }
    return {};
}
// (a release, 2026-11-11) the game setup built, installed beside this launcher in <data>/bin: <data>/install.json
// names its game files ("game_dir", relative to <data> or absolute), as setup starts it (--game, --save <data>/save,
// in <data>). Empty when this launcher is not in such a folder.
// (2026-11-11) --game DIR / --save DIR on the launcher's command line: setup passes the player's game files and the
// saves' folder when it opens the launcher after preparing the game (setup_gui.cpp launch_game, setup.py launch)
std::string g_argGame, g_argSave;
std::string installed_game_dir(const std::filesystem::path& data) {
    std::FILE* f = std::fopen((data / "install.json").string().c_str(), "rb");
    if (!f) return {};
    std::string text;
    char buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
    std::fclose(f);
    const size_t key = text.find("\"game_dir\"");
    if (key == std::string::npos) return {};
    size_t i = text.find('"', text.find(':', key) + 1);
    if (i == std::string::npos) return {};
    std::string v;
    for (++i; i < text.size() && text[i] != '"'; ++i) {
        if (text[i] == '\\' && i + 1 < text.size()) ++i;  // (\\ and \" in a path)
        v += text[i];
    }
    if (v.empty()) return {};
    const std::filesystem::path p = std::filesystem::u8path(v);
    return utf8(p.is_absolute() ? p : data / p);
}
bool is_game_itself(const std::string& exe) {
    const std::string name = utf8(std::filesystem::u8path(exe).filename());
    return name == "wwhd" || name == "wwhd.exe";
}

void refresh_measured_stature();
bool game_running() {
    if (!g_launch.process) return false;
    int code = 0;
    if (!SDL_WaitProcess(g_launch.process, false, &code)) return true;
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_launch.started).count();
    if (code != 0) {
        g_launch.error = true;
        g_launch.message = "The game ended with exit code " + std::to_string(code) +
                           (secs < 15 ? " right after starting: see its log (wwhd.log / data/captures)." : ".");
    } else {
        g_launch.error = false;
        g_launch.message = "The game has closed.";
    }
    SDL_DestroyProcess(g_launch.process);
    g_launch.process = nullptr;
    refresh_measured_stature();  // (True size: what the game may have measured, shown and kept)
    return false;
}

void start_game(const std::string& exe, const std::string& gameDir, bool vrStart, bool vrTest = false) {
    // (Show Launcher in Headset) the launcher's panel gone and the headset let go before the game starts: it is the game's
    headset_panel::panel().stop();
#ifdef __ANDROID__
    // the game activity with the same arguments the desktop launcher gives wwhd; the launcher then closes
    (void)exe;
    std::vector<std::string> launch = {vrStart ? "--vr" : "--no-vr"};
    if (!vrStart) launch.push_back("--no-stereo");  // Play Flat: the plain picture, not the saved 3D output
    if (vrTest) launch.push_back("--vr-test");
    if (!gameDir.empty()) {
        launch.push_back("--game");
        launch.push_back(expand_home(gameDir));
    }
    g_launch.error = !android_call("launchGame", &launch);
    g_launch.message = g_launch.error ? "The game could not be started." : "The game is starting.";
    return;
#endif
    if (game_running()) return;  // one at a time
    if (exe.empty() || !exists(exe)) {
        g_launch.error = true;
        g_launch.message = "The game was not found. Set its path in General > Game.";
        return;
    }
    // arguments as a list (no shell): spaces and quotes in paths are safe
    std::vector<std::string> args = {exe, vrStart ? "--vr" : "--no-vr"};
    // Play Flat: the plain picture, not the desktop 3D output a setting may have saved (wwhd itself only:
    // the release's program passes its own arguments on)
    if (!vrStart && is_game_itself(exe)) args.push_back("--no-stereo");
    if (vrTest) args.push_back("--vr-test");  // the Forsaken Fortress test environment (docs/VR_TEST_ENVIRONMENT.md)
    std::string cwd = utf8(std::filesystem::u8path(exe).parent_path());
    if (is_game_itself(exe)) {
        // the game files: as set here (setup passes them with --game), else those of the game setup installed beside
        // this launcher (<data>/install.json); the saves: setup's --save, else <data>/save; it runs in <data>, as
        // setup starts it
        const auto data = std::filesystem::u8path(exe).parent_path().parent_path();
        const std::string installed = installed_game_dir(data);
        const std::string game = !gameDir.empty() ? expand_home(gameDir) : installed;
        if (!game.empty()) {
            args.push_back("--game");
            args.push_back(game);
        }
        const std::string save = !g_argSave.empty() ? g_argSave : !installed.empty() ? utf8(data / "save") : std::string();
        if (!save.empty()) {
            args.push_back("--save");
            args.push_back(save);
        }
        if (!installed.empty()) cwd = utf8(data);
    }
    std::vector<const char*> argv;
    for (auto& a : args) argv.push_back(a.c_str());
    argv.push_back(nullptr);
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)argv.data());
    SDL_SetStringProperty(props, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING, cwd.c_str());
    // its own process: closing the launcher never ends the game
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    g_launch.process = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    if (!g_launch.process) {
        g_launch.error = true;
        g_launch.message = std::string("The game could not be started: ") + SDL_GetError();
        return;
    }
    g_launch.started = std::chrono::steady_clock::now();
    g_launch.error = false;
    g_launch.message = vrTest ? "The game is starting in VR; the test environment opens once your save is loaded."
                     : vrStart ? "The game is starting in VR." : "The game is starting on the desktop.";
}

// ---------------------------------------------------------------------------------------------
// the window's state

struct State {
    vr::settings::File file, launcherFile;
    vr::Config config, saved;
    vr::Bindings bindings, savedBindings;
    GameGraphics graphics, savedGraphics;
    std::string gameExe, gameDir;
    std::string savedGameExe, savedGameDir;
    std::vector<std::string> problems;  // values in the file that were not usable (defaults kept)
    std::string status, error;
    RuntimeInfo runtime;
    ngx::StatusFile dlss;  // what the game's last start found (dlss-status.ini, written by the game)
} S;

// (True size) the stature the game measured (vr.bodyStature): read back when the game closes, shown, and not counted as
// a change of the launcher's
void refresh_measured_stature() {
    vr::settings::File f;
    std::string err, v;
    float m = 0;
    if (f.load(settings_path(), err) && f.get("vr.bodyStature", v) && vr::parse_float(v, m))
        S.config.bodyStature = S.saved.bodyStature = m;
}

void load() {
    S.error.clear();
    S.problems.clear();
    std::string err;
    if (!S.file.load(settings_path(), err)) S.error = err + " (defaults shown; saving will try again)";
    S.config = S.saved = vr::settings::read_config(S.file, &S.problems);
    S.bindings = S.savedBindings = vr::settings::read_bindings(S.file, &S.problems);
    S.graphics = S.savedGraphics = read_graphics(S.file);
    S.launcherFile.load(launcher_path(), err);
    // (cleared first: get leaves a value as it was when the key is missing, so Start fresh, with vr-launcher.ini set
    // aside, kept the old game program in memory and saved it again)
    S.gameExe.clear();
    S.gameDir.clear();
    S.launcherFile.get("launcher.gameExe", S.gameExe);
    {
        std::string v;
        g_showInHeadset = headset_panel::kSupported && S.launcherFile.get("launcher.showInHeadset", v) && v == "1";
    }
    S.launcherFile.get("launcher.gameDir", S.gameDir);
    if (!g_argGame.empty()) S.gameDir = g_argGame;  // (setup's: the game it just prepared)
    S.savedGameExe = S.gameExe;
    S.savedGameDir = S.gameDir;
    S.runtime = active_runtime();
    S.dlss = ngx::parse_status_file(read_text(host::config_dir() + "/" + ngx::kStatusFileName));
}

bool changed() {
    return vr::to_kv(S.config) != vr::to_kv(S.saved) || S.bindings.to_kv() != S.savedBindings.to_kv() ||
           S.graphics.resScale != S.savedGraphics.resScale || S.graphics.fxaa != S.savedGraphics.fxaa ||
           S.graphics.aniso != S.savedGraphics.aniso || S.graphics.perfOverlay != S.savedGraphics.perfOverlay ||
           S.graphics.prepareShaders != S.savedGraphics.prepareShaders || S.graphics.dlss != S.savedGraphics.dlss ||
           S.graphics.dlss5 != S.savedGraphics.dlss5 || !(S.graphics.nr == S.savedGraphics.nr) ||
           S.graphics.dlls != S.savedGraphics.dlls || S.graphics.logFile != S.savedGraphics.logFile ||
           S.gameExe != S.savedGameExe || S.gameDir != S.savedGameDir;
}

// (docs/VR_LAUNCHER.md, "Settings from an older build") the build that last saved the settings file through the
// launcher: a file from another build may hold the defaults that build had (the game keeps every key it reads, so a
// changed default never reaches it). Asked once per build; any save here records this one
constexpr const char* kSettingsBuildKey = "settingsBuild";
std::string settings_build() {
    std::string v;
    return S.file.get(kSettingsBuildKey, v) ? v : std::string();
}
// (2026-11-21, a tester's log came from an older game than the zip's: deleting settings.ini left vr-launcher.ini, whose
// launcher.gameExe still named the old folder's wwhd.exe, and find_game starts that one first) the launcher's own file
// carries the build that saved it too: one from another build (or from before this key) is asked about as well
constexpr const char* kLauncherBuildKey = "launcher.build";
std::string launcher_build() {
    std::string v;
    return S.launcherFile.get(kLauncherBuildKey, v) ? v : std::string();
}
bool old_launcher_file() { return exists(launcher_path()) && launcher_build() != build::version(); }
bool old_settings() {
    return (exists(settings_path()) && settings_build() != build::version()) || old_launcher_file();
}

bool save() {
    S.error.clear();
    if (game_running()) {
        S.error = "The game is running and rewrites its settings file: close it first, or change the settings in the "
                  "game (F1).";
        return false;
    }
    // re-read first: keep every change another program made to keys the launcher does not own
    vr::settings::File f;
    std::string err;
    if (!f.load(settings_path(), err)) { S.error = "Not saved: " + err; return false; }
    // (True Height) your measured height is the game's (it measures and saves it, vr::save_body_stature): kept as the file
    // has it, never the launcher's copy, which may be from before the game measured you
    std::string stature;
    const bool haveStature = f.get("vr.bodyStature", stature);
    vr::settings::write(f, S.config, S.bindings);
    if (haveStature) f.set("vr.bodyStature", stature);
    write_graphics(f, S.graphics, S.savedGraphics);
    f.set(kSettingsBuildKey, build::version());
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::u8path(settings_path()).parent_path(), ec);
    if (!f.save(settings_path(), err, replace)) { S.error = "Not saved: " + err; return false; }
    vr::settings::File lf;
    lf.load(launcher_path(), err);
    lf.set("launcher.format", "1");
    lf.set(kLauncherBuildKey, build::version());
    lf.set("launcher.gameExe", S.gameExe);
    lf.set("launcher.gameDir", S.gameDir);
    if (!lf.save(launcher_path(), err, replace)) { S.error = "The VR settings were saved, the launcher's own were not: " + err; }
    S.file = f;
    vr::validate(S.config);
    S.saved = S.config;
    S.savedBindings = S.bindings;
    S.savedGraphics = S.graphics;
    S.savedGameExe = S.gameExe;
    S.savedGameDir = S.gameDir;
    S.status = "Saved to " + settings_path();
    return S.error.empty();
}

// the settings file kept as it is, recorded as this build's (not asked again)
// (Show Launcher in Headset) the checkbox written to vr-launcher.ini at once, the file's other keys kept
void save_show_in_headset() {
    vr::settings::File lf;
    std::string err;
    lf.load(launcher_path(), err);
    lf.set("launcher.showInHeadset", g_showInHeadset ? "1" : "0");
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::u8path(launcher_path()).parent_path(), ec);
    if (!lf.save(launcher_path(), err, replace)) S.error = "The launcher's own settings were not saved: " + err;
    S.launcherFile.set("launcher.showInHeadset", g_showInHeadset ? "1" : "0");
}
bool keep_old_settings() {
    if (game_running()) { S.error = "Close the game first: it rewrites its settings file."; return false; }
    vr::settings::File f;
    std::string err;
    if (!f.load(settings_path(), err)) { S.error = "Not saved: " + err; return false; }
    f.set(kSettingsBuildKey, build::version());
    // (no settings.ini, only an old vr-launcher.ini: none written, the game keeps its defaults)
    if (exists(settings_path()) && !f.save(settings_path(), err, replace)) { S.error = "Not saved: " + err; return false; }
    S.file = f;
    // (the launcher's own file recorded as this build's too, its game paths kept)
    vr::settings::File lf;
    lf.load(launcher_path(), err);
    lf.set(kLauncherBuildKey, build::version());
    if (!lf.save(launcher_path(), err, replace)) { S.error = "The launcher's own settings were not saved: " + err; return false; }
    S.launcherFile = lf;
    return true;
}
// the settings file set aside (renamed with the time, not deleted) and a new one written with this build's defaults
bool fresh_settings(std::string& backup) {
    if (game_running()) { S.error = "Close the game first: it rewrites its settings file."; return false; }
    char stamp[32];
    const std::time_t t = std::time(nullptr);
    std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", std::localtime(&t));
    // both files set aside: settings.ini and vr-launcher.ini (its "Game program": a remembered program from another
    // folder was started before the wwhd.exe beside this launcher, find_game). The game folder is kept (the owner,
    // 2026-11-29: "keep their game disc location in place so they don't need to set it again"): it is the player's own
    // files, not the build's
    const std::string gameDir = S.savedGameDir;
    backup.clear();
    for (const std::string& path : {settings_path(), launcher_path()}) {
        if (!exists(path)) continue;
        const std::string to = path + ".bak-" + stamp;
        std::error_code ec;
        std::filesystem::rename(std::filesystem::u8path(path), std::filesystem::u8path(to), ec);
        if (ec) { S.error = "Could not set " + path + " aside: " + ec.message(); return false; }
        backup += (backup.empty() ? "" : " and ") + to;
    }
    load();         // (no files: every setting at this build's default, no remembered game program or folder)
    if (S.gameDir.empty()) S.gameDir = gameDir;  // (setup's --game before it: the game it just prepared)
    if (!save()) return false;  // (every VR key written at its default; the game's other settings left to their defaults)
    S.status = "Fresh settings with this build's defaults; the old files are " + backup;
    return true;
}

// ---------------------------------------------------------------------------------------------
// widgets

// (2026-12-08) the screens' scale (launcher_theme.h apply_style): widths in the sections follow it
float g_k = 1.0f;
// a section's heading: Bree Serif, the logo's letters, over a rule
void heading(const char* text) {
    ImGui::Dummy(ImVec2(0, ImGui::GetStyle().ItemSpacing.y * 0.4f));
    ImGui::PushFont(lt::g_fonts.display, ImGui::GetFontSize() * 1.28f);
    ImGui::SeparatorText(text);
    ImGui::PopFont();
}
void help(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, lt::v4(lt::kMuted));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}
// a slider with the setting's own range (vr_config.h)
bool slider(const char* label, const char* key, float& v, const char* format) {
    float lo = 0, hi = 1;
    vr::float_range(key, lo, hi);
    const bool c = ImGui::SliderFloat(label, &v, lo, hi, format, ImGuiSliderFlags_AlwaysClamp);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s (%g .. %g); Ctrl+click to type", key, double(lo), double(hi));
    return c;
}
bool restore_button(const char* id) {
    ImGui::PushID(id);
    const bool r = ImGui::SmallButton("Restore this section's defaults");
    ImGui::PopID();
    return r;
}
template <class E>
void choice(const char* label, E& value, std::initializer_list<const char*> names) {
    int i = int(value);
    std::vector<const char*> v(names);
    if (ImGui::Combo(label, &i, v.data(), int(v.size()))) value = E(i);
}

// A finished Detect Headset, once: the headset's refresh rate into the settings (vr_config.h apply_detected_refresh:
// that rate, the frame rate capped at it), saved at once when nothing else was waiting to be saved; else left for Save
// with the rest. A rate not read changes none of the rate's settings, only the streaming ones (a streamed headset)
void apply_detected_refresh() {
    bool known, headset;
    float hz;
    std::vector<float> offered;
    std::string error, name, runtime;
    int streamed;
    {
        std::lock_guard<std::mutex> lock(g_probe.mutex);
        if (!g_probe.fresh) return;
        g_probe.fresh = false;
        streamed = g_probe.streamed;
        known = g_probe.refreshKnown;
        headset = g_probe.headset;
        hz = g_probe.refreshHz;
        offered = g_probe.offered;
        error = g_probe.refreshError;
        name = g_probe.headsetName;
        runtime = g_probe.runtime;
    }
    std::string message;
    if (headset || known) {
        const bool clean = !changed();
        vr::DetectedRefresh d;
        if (known) {
            d = vr::apply_detected_refresh(S.config, hz, offered);
            message = d.message;
        } else {
            message = "Refresh rate not read: " + error + ". The rate's settings are unchanged.";
        }
        // Streaming optimal and Depth for Virtual Desktop (docs/VR_STREAMING.md, vr_config.h detected_streamed): on for a
        // streamed headset, also when its rate was not read; a wired headset: Streaming optimal off
        streamed = vr::detected_streamed(streamed, name, runtime, S.config.headsetOverride, S.config.headsetModel);
        bool streamChanged = vr::apply_detected_streaming(S.config, streamed);
        // a streamed headset: the best settings for the stream (asked for, 2026-11-05): Streaming optimal on, Auto Mode
        // (apply_detected_refresh: there its streamed optimal profile, a frame on every refresh, interp_pacing.h
        // kAutoWindowStreamed) and frame interpolation for VR on (the rates above 30 fps need it). A wired headset:
        // Streaming optimal off, Auto Mode's wired optimal profile
        if (streamed == 1 && d.applied && !S.config.autoFrameRate) {
            S.config.autoFrameRate = true;
            streamChanged = true;
        }
        if (streamed == 1)
            message += d.applied
                           ? " A streamed headset: set for streaming (Streaming optimal on, Depth for Virtual Desktop on; "
                             "Auto Mode streamed optimal: a frame on every refresh, held steady; 90 or 120 Hz in the "
                             "streaming app is smoother still if this computer keeps up)."
                           : " A streamed headset: Streaming optimal and Depth for Virtual Desktop on.";
        else if (streamed == 0)
            message += " A wired headset: Streaming optimal off (Auto Mode wired optimal).";
        if (d.applied || streamChanged) {
            if (!clean) message += " Save to keep it (other changes are waiting to be saved too).";
            else if (save()) message += " Saved.";
            else message += " Not saved: " + S.error;
        }
    }
    std::lock_guard<std::mutex> lock(g_probe.mutex);
    g_probe.refreshMessage = message;
}

#ifndef __ANDROID__
// ---- PS VR2 Sense controllers: the game's binding set in SteamVR (steamvr_binding.h, docs/VR_CONTROLS.md)
std::string g_psvr2Message;
bool steamvr_running() {
    static const char* kNames[] = {"vrserver", "vrmonitor", "vrcompositor", "vrdashboard"};
#ifdef _WIN32
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof pe;
    bool found = false;
    for (BOOL more = Process32FirstW(snap, &pe); more && !found; more = Process32NextW(snap, &pe)) {
        std::wstring n = pe.szExeFile;
        for (auto& ch : n) ch = wchar_t(towlower(ch));
        for (const char* k : kNames) {
            std::wstring w(k, k + std::strlen(k));
            if (n == w + L".exe") found = true;
        }
    }
    CloseHandle(snap);
    return found;
#else
    std::error_code ec;
    for (const auto& d : std::filesystem::directory_iterator("/proc", ec)) {
        std::ifstream f(d.path() / "comm");
        std::string n;
        if (f && std::getline(f, n))
            for (const char* k : kNames)
                if (n == k || n == std::string(k) + ".sh") return true;
    }
    return false;
#endif
}
// Steam's config folder (where steamvr.vrsettings is), empty if not found
std::filesystem::path steam_config_dir() {
    std::vector<std::filesystem::path> tries;
#ifdef _WIN32
    wchar_t buf[1024];
    DWORD size = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\Valve\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, buf, &size) ==
        ERROR_SUCCESS)
        tries.push_back(std::filesystem::path(buf) / "config");
    tries.push_back("C:/Program Files (x86)/Steam/config");
#else
    if (const char* home = std::getenv("HOME")) {
        tries.push_back(std::filesystem::path(home) / ".local/share/Steam/config");
        tries.push_back(std::filesystem::path(home) / ".steam/steam/config");
    }
#endif
    std::error_code ec;
    for (const auto& t : tries)
        if (std::filesystem::exists(t / "steamvr.vrsettings", ec)) return t;
    return {};
}
// writes the binding next to the game and points SteamVR at it; the message says what happened
void set_psvr2_binding(const std::string& gameExe) {
    namespace fs = std::filesystem;
    if (gameExe.empty() || !fs::exists(gameExe)) {
        g_psvr2Message = "The game was not found: choose it first (Game folder).";
        return;
    }
    if (steamvr_running()) {
        g_psvr2Message = "SteamVR is running: close SteamVR first (it writes its settings back when it exits), then press "
                         "this again.";
        return;
    }
    const fs::path config = steam_config_dir();
    if (config.empty()) {
        g_psvr2Message = "SteamVR's settings were not found (start SteamVR once, close it, then press this again).";
        return;
    }
    const std::string key = steamvr_binding::app_key(fs::path(gameExe).filename().string());
    const fs::path bindingDir = fs::path(gameExe).parent_path() / "steamvr";
    const fs::path bindingFile = bindingDir / "wwhd_psvr2_sense_binding.json";
    std::error_code ec;
    fs::create_directories(bindingDir, ec);
    {
        std::ofstream f(bindingFile, std::ios::binary);
        f << steamvr_binding::binding_file(key);
        if (!f) {
            g_psvr2Message = "Could not write " + bindingFile.string();
            return;
        }
    }
    const fs::path settings = config / "steamvr.vrsettings";
    std::string text;
    {
        std::ifstream f(settings, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        text = ss.str();
    }
    std::string out, error;
    bool changed = false;
    if (!steamvr_binding::set_binding(text, key, steamvr_binding::file_url(fs::absolute(bindingFile).string()), out, error,
                                      changed)) {
        g_psvr2Message = error + ": nothing changed.";
        return;
    }
    if (!changed) {
        g_psvr2Message = "Already set: SteamVR uses the game's PS VR2 binding.";
        return;
    }
    fs::copy_file(settings, config / "steamvr.vrsettings.wwhd-backup", fs::copy_options::overwrite_existing, ec);
    {
        std::ofstream f(settings, std::ios::binary);
        f << out;
        if (!f) {
            g_psvr2Message = "Could not write SteamVR's settings (" + settings.string() + ")";
            return;
        }
    }
    g_psvr2Message = "Set: SteamVR uses the game's PS VR2 binding (Create is the menu) the next time it starts. The settings "
                     "before are kept in steamvr.vrsettings.wwhd-backup.";
}
[[maybe_unused]] void psvr2_section() {
    heading("PS VR2 Sense controllers (SteamVR)");
    if (ImGui::Button("Use the game's PS VR2 controller binding")) set_psvr2_binding(find_game(S.gameExe));
    if (!g_psvr2Message.empty()) ImGui::TextWrapped("%s", g_psvr2Message.c_str());
    help("SteamVR has no controller profile of its own for the PS VR2 Sense controllers and maps the game's buttons onto "
         "them; with nothing saved for the game it leaves the menu on a button they do not have. This points SteamVR at "
         "the game's binding (triggers L2/R2, grips L1/R1, Square/Cross and Triangle/Circle the face buttons, Create the "
         "menu), written next to the game in steamvr\. SteamVR must be closed. SteamVR > Settings > Controllers > Manage "
         "controller bindings changes it back.");
}
#endif

// Detect Headset: what the last check found, and its button (General tab, on every platform)
void headset_section() {
    {
        std::lock_guard<std::mutex> lock(g_probe.mutex);
        if (g_probe.running) ImGui::TextDisabled("Asking the runtime for a headset...");
        else if (g_probe.done) {
            if (g_probe.headset)
                ImGui::TextColored(ImVec4(0.5f, 0.9f, 0.5f, 1), "Headset found: %s (runtime %s)", g_probe.headsetName.c_str(), g_probe.runtime.c_str());
            else
                ImGui::TextColored(ImVec4(1, 0.6f, 0.4f, 1), "No headset: %s", g_probe.error.c_str());
            if (!g_probe.refreshMessage.empty())
                ImGui::TextWrapped("%s", g_probe.refreshMessage.c_str());
        } else {
            ImGui::TextDisabled("Headset: not checked yet");
        }
    }
    ImGui::BeginDisabled(g_probe.running.load());
    if (ImGui::Button("Detect Headset")) probe_headset(find_game(S.gameExe));
    ImGui::EndDisabled();
    // (vr_headset.h, 2026-11-25) the headset's profile: the one the runtime's name identifies, or the override's
    {
        std::string name, runtime;
        bool found;
        {
            std::lock_guard<std::mutex> lock(g_probe.mutex);
            found = g_probe.done && g_probe.headset;
            name = g_probe.headsetName, runtime = g_probe.runtime;
        }
#ifdef __ANDROID__
        const vr::HeadsetId id = vr::identify_headset(name, runtime, quest_theater::steam_frame(), quest_theater::product_model());
#else
        const vr::HeadsetId id = vr::identify_headset(name, runtime, vr::kSteamFrameBuild);
#endif
        if (S.config.headsetOverride)
            ImGui::TextColored(ImVec4(1, 0.85f, 0.4f, 1), "Headset profile: %s (the override)", vr::headset_name(S.config.headsetModel));
        else if (found)
            ImGui::Text("Headset profile: %s", vr::headset_name(id.model));
        else
            ImGui::TextDisabled("Headset profile: decided when the game starts (Detect Headset shows it here)");
        if (found && !S.config.headsetOverride) ImGui::TextWrapped("From %s.", id.reason.c_str());
        help("The game tells the headset from what its OpenXR runtime reports (a Quest 3S apart from a Quest 3) and uses "
             "that headset's profile: its controllers' calibration and, on a Quest, the Quest's tracking fixes. A Quest "
             "seen through SteamVR does not say which Quest it is: it gets the generic profile. Resolution, refresh rates "
             "and field of view always come from the runtime. "
             "The game's log says which profile it used and why ([vr] headset profile).");
    }
#ifdef __ANDROID__
    help("Asks the headset's own OpenXR runtime for the headset, and what it offers the game (Quest Super Resolution, "
         "frame synthesis: Graphics > Upscaling and frame synthesis says what Auto picks). The refresh rate is asked for "
         "by the game when it starts.");
#else
    help("This starts the runtime briefly (SteamVR may open) and, with a headset, a second-long session of the game's to "
         "read the refresh rate it runs at. That rate is then selected (Graphics) with the frame rate capped at it "
         "(Capped 90 FPS at 90 Hz). A found headset is not yet a running VR session: the game starts that, and says in "
         "its log ([vr] lines) and settings overlay whether it runs.");
    // (2026-12-08, the owner's list) the PS VR2 controller binding button is no longer shown (psvr2_section)
#endif
}

void tab_general() {
    // (2026-12-08, the launcher redesign) Play in VR and Play flat are on the main menu; "Start in VR" is no longer
    // shown here (the owner's list): vr.enabled keeps its saved value
    const std::string exe = find_game(S.gameExe);
    const bool running = game_running();
    heading("VR test");
    ImGui::BeginDisabled(running || exe.empty());
    if (ImGui::Button("VR Weapons Test")) {
        if (!changed() || save()) start_game(exe, S.gameDir, true, true);
    }
    ImGui::EndDisabled();
    help("Unsaved changes are saved first. Once you load your save, Link goes to Forsaken Fortress with every item "
         "(--vr-test); your world comes back as it was when you leave it (F1 > VR > Leave). docs/VR_TEST_ENVIRONMENT.md");
    if (running) ImGui::TextColored(ImVec4(0.5f, 0.9f, 0.5f, 1), "The game is running (started from here).");
    if (!g_launch.message.empty())
        ImGui::TextColored(g_launch.error ? ImVec4(1, 0.5f, 0.4f, 1) : ImVec4(0.8f, 0.8f, 0.8f, 1), "%s", g_launch.message.c_str());

#ifdef __ANDROID__
    // Android: the headset's own OpenXR runtime, and the app's own game program; the game's folder and the setup
    heading("Game");
    {
        const std::string dir = S.gameDir.empty() ? android_files() + "/game" : expand_home(S.gameDir);
        std::error_code ec;
        const bool there = std::filesystem::is_regular_file(std::filesystem::u8path(dir) / "code" / "cking.rpx", ec);
        ImGui::TextWrapped("Game folder: %s", dir.c_str());
        if (there) ImGui::TextColored(ImVec4(0.5f, 0.9f, 0.5f, 1), "The game's files are there.");
        else ImGui::TextColored(ImVec4(1, 0.6f, 0.4f, 1), "No game files there yet: extract them in the Extract Game tab, or "
                                                          "use the app's setup.");
    }
    heading("Headset");
    headset_section();
    heading("Setup");
    if (ImGui::Button("Set up your game (the app's setup screens)")) android_call("openSetup", nullptr);
    help("The app's own setup: choose your game files, and (in builds with it) prepare the game on this device.");
    if (ImGui::Button("Open the VR documentation"))
        SDL_OpenURL("https://github.com/ZeldaWWHDRecomp/ZeldaWWHDRecomp/blob/main/docs/VR_ANDROID.md");
    return;
#endif
    heading("OpenXR");
    ImGui::Text("Active runtime: %s", S.runtime.manifest.empty() ? "none set" : S.runtime.name.empty() ? "set (unnamed)" : S.runtime.name.c_str());
    if (!S.runtime.manifest.empty()) help(S.runtime.manifest.c_str());
    else help("Install an OpenXR runtime (SteamVR, Monado, WiVRn, Meta Quest Link, Windows Mixed Reality) and make it the active one.");
    headset_section();

    heading("Game");
    char buf[1024];
    std::snprintf(buf, sizeof buf, "%s", S.gameExe.c_str());
    if (ImGui::InputText("Game program", buf, sizeof buf)) S.gameExe = buf;
    help(exe.empty() ? "Not found next to the launcher: enter the path of wwhd(.exe), or of the release's Wind Waker HD program."
                     : ("Starts: " + exe).c_str());
    std::snprintf(buf, sizeof buf, "%s", S.gameDir.c_str());
    if (ImGui::InputText("Game files (--game)", buf, sizeof buf)) S.gameDir = buf;
    help("Only for a game built from source (wwhd): the folder with code, content and meta. A release's own program knows it. "
         "No game folder yet? The Extract Game tab extracts it from your disc image or Cemu archive and sets it here.");
    if (ImGui::Button("Open the settings folder")) {
        const std::string dir = utf8(std::filesystem::u8path(settings_path()).parent_path());
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::u8path(dir), ec);
        SDL_OpenURL(("file:///" + dir).c_str());
    }
    ImGui::SameLine();
    if (ImGui::Button("Open the VR documentation"))
        SDL_OpenURL("https://github.com/ZeldaWWHDRecomp/ZeldaWWHDRecomp/blob/main/docs/VR_LAUNCHER.md");
}

// the wrist displays (docs/VR_WRIST_HUD.md): which, their size, when they show and each one's place on its wrist
void tab_wrist_displays(vr::Config& c) {
    heading("Wrist HUD");
    ImGui::Checkbox("Hearts on top of the left wrist", &c.armHearts);
    ImGui::Checkbox("Item buttons under the left wrist", &c.wristItems);
    ImGui::Checkbox("Magic on top of the right wrist", &c.wristMagic);
    ImGui::Checkbox("Rupees under the right wrist", &c.wristRupees);
    slider("Along the forearm", "vr.wristHudAlong", c.wristHudAlong, "%.3f m from the grip");
    slider("Off the wrist", "vr.wristHudLift", c.wristHudLift, "%.3f m");
    slider("Size", "vr.wristHudScale", c.wristHudScale, "%.2fx");
    help("Your hearts, the items on X, Y and R, your magic and your rupees on your wrists, as the game has them. Each shows while you "
         "turn it towards your eyes, in normal play. Nothing else of the game's HUD is shown in VR, except the action "
         "prompt and dialogue.");
    if (restore_button("wrist")) {
        const vr::Config d;
        c.armHearts = d.armHearts; c.wristItems = d.wristItems; c.wristRupees = d.wristRupees; c.wristMagic = d.wristMagic;
        c.wristHudAlong = d.wristHudAlong; c.wristHudLift = d.wristHudLift; c.wristHudScale = d.wristHudScale;
    }
}

// (2026-12-08, the launcher redesign) the menu panel, the handheld GamePad and the wrist HUD: their own section
void tab_menus() {
    auto& c = S.config;
    heading("Menu panel (pause, item, map and bag menus)");
    choice("Show the GamePad screen", c.gamepadScreen, {"While its menus are open", "Always", "Never", "Handheld at your hip"});
    if (c.gamepadScreen == vr::GamePadScreen::Handheld) {
        ImGui::Checkbox("Take it from your hips", &c.gamepadHolster);
        ImGui::Checkbox("Touch its screen with your other hand", &c.gamepadTouch);
        ImGui::Checkbox("Handheld vibration", &c.gamepadHaptics);
        slider("Handheld size", "vr.gamepad.scale", c.gamepadScale, "%.2fx");
        slider("Hip height", "vr.gamepad.holster.height", c.gamepadHolsterHeight, "%+.2f m");
        slider("Grab zone size", "vr.gamepad.holster.zoneScale", c.gamepadZoneScale, "%.2fx");
        slider("Pull to take it out", "vr.gamepad.holster.pullDistance", c.gamepadPullDistance, "%.2f m");
        slider("Screen tilt", "vr.gamepad.gripRotation", c.gamepadGripRotation, "%.0f deg");
        slider("Touch sensitivity", "vr.gamepad.touch.sensitivity", c.gamepadTouchSensitivity, "%.2fx");
        help("With empty hands, put a hand anywhere on your body but the back of your shoulders (chest, neck, stomach, "
             "side, hip or thigh; standing or sitting back), hold the grip and pull to take out the handheld GamePad; touch its screen with your other hand's "
             "index finger. Hold it at a hip, or press its hand's trigger, to put it back. Menus opened with a button "
             "still show the panel.");
    }
    choice("Placement", c.menuPlacement, {"Where you look when it opens", "Follows your head", "Straight ahead"});
    slider("Distance", "vr.menuDistance", c.menuDistance, "%.2f m");
    slider("Height", "vr.menuHeight", c.menuHeight, "%+.2f m");
    slider("Size", "vr.menuScale", c.menuScale, "%.2fx");
    slider("Curvature", "vr.menuCurvature", c.menuCurvature, "%.2f");
    help("Curvature needs a runtime with curved layers (XR_KHR_composition_layer_cylinder, e.g. SteamVR); others show it flat.");
    if (restore_button("menu")) {
        const vr::Config d;
        c.gamepadScreen = d.gamepadScreen; c.menuPlacement = d.menuPlacement; c.menuDistance = d.menuDistance;
        c.menuHeight = d.menuHeight; c.menuScale = d.menuScale; c.menuCurvature = d.menuCurvature;
    }
    tab_wrist_displays(c);
}

void tab_camera() {
    auto& c = S.config;
    heading("Player camera (normal play)");
    {
        int view = c.startThirdPerson ? 1 : 0;
        if (ImGui::Combo("View at the start", &view, "First person (Link's eyes)\0Third person (the game's camera)\0"))
            c.startThirdPerson = view == 1;
    }
    help("A short click of the right thumbstick switches between them in the game.");
    slider("HUD position", "vr.hudInset", c.hudInset, "%.2f");
    help("The game's own HUD (item buttons, rupees; the hearts in third person, on the arm in first person) is drawn this "
         "share of the way from the view's centre to its edges: at 1 it sits at the picture's edges, outside what most "
         "headsets' lenses show. Lower brings it nearer the centre.");
    slider("HUD size", "vr.hudSize", c.hudSize, "%.2fx");
    help("The HUD's size: 1 is the game's own, 0.5 half of it. The hearts on the arm have their own size below.");
    {
        // the scale in use: matched to Link's arms (from your arm length) or set directly; moving the slider sets it
        int mode = c.matchLinkBody ? 0 : 1;
        if (ImGui::Combo("World scale", &mode, "Matched to Link's arms\0Set directly\0")) {
            if (mode == 1 && c.matchLinkBody) c.unitsPerMetre = std::round(vr::matched_world_scale(c.realArmLength));
            c.matchLinkBody = mode == 0;
        }
        float scale = c.matchLinkBody ? vr::matched_world_scale(c.realArmLength) : c.unitsPerMetre;
        if (slider("World scale (units per metre)", "vr.unitsPerMetre", scale, "%.0f units per metre")) {
            c.unitsPerMetre = scale;
            c.matchLinkBody = false;
        }
    }
    help("Game units per real metre. Lower: the world looks bigger around you; higher: smaller (100 is about the game's "
         "own size, Link about 1.2 m tall). Matched: from your arm length (Controllers), so your hands are drawn where "
         "they are; moving the slider sets the scale directly.");
    ImGui::Checkbox("Show Link's head in first person", &c.showBody);
    {
        // (2026-12-16, the owner) one dropdown: Body off, Toon Link VRIK, Real VRIK (vr::body_mode)
        int mode = int(vr::body_mode(c));
        if (ImGui::Combo("Body", &mode, "Body off\0Toon Link VRIK\0Real VRIK\0")) vr::set_body_mode(c, vr::BodyMode(mode));
    }
    help("Body off: only Link's hands and what they hold are drawn, free at your controllers, your view at the height's "
             "eyes (below). Toon Link VRIK: Link's own body, "
         "following yours (his legs, chest and head as yours face; his arms on his shoulders, his hands at your "
         "controllers), your view at his eyes (about 1 m up). Real VRIK: a body with a person's proportions, your view "
         "at its eyes, in his world at its normal scale; it works the same at every height. Crawling, swimming and "
         "climbing still put the view at his eyes. Also in the game: F1 > VR.");
    if (vr::body_mode(c) != vr::BodyMode::ToonLink) {
        // (2026-12-16, the owner) the height, with Body off as with Real VRIK: True Height or Manual
        int h = c.trueHeight ? 0 : 1;
        if (ImGui::Combo("Height", &h, "True Height\0Manual\0")) c.trueHeight = h == 0;
        help("True Height: your actual height, measured in the game when you hold both arms straight out to your sides for "
             "a moment (asked for until it is; again any time to measure again), kept, so sitting, standing and recentring "
             "never change it. Manual: the height set below, from Link's own 1.22 m. Your view is at that height's eyes; "
             "with Real VRIK its body is that height too.");
        if (c.trueHeight) {
            if (c.bodyStature > 0) ImGui::TextDisabled("Your height: %.2f m, measured in the game", double(c.bodyStature));
            else ImGui::TextDisabled("Your height: not measured yet (hold your arms straight out in the game)");
        } else {
            slider("Manual height", "vr.bodyHeight", c.bodyHeight, "%.2f m");
            help("The height without True Height: your eye height, and with Real VRIK its body's size and proportions, come "
                 "from it (1.22 m is Link's own height). Real VRIK's arms are still yours, measured in the game when you "
                 "hold both arms straight out to your sides for a moment.");
            if (vr::body_mode(c) == vr::BodyMode::Real) {
                if (c.bodyStature > 0)
                    ImGui::TextDisabled("Your arms: %.2f m shoulder to wrist, measured in the game", double(vr::kShoulderToWristShare * c.bodyStature));
                else ImGui::TextDisabled("Your arms: not measured yet (hold your arms straight out in the game)");
            }
        }
    }
    help("The field of view is always your headset's own; it is not a setting.");
    if (restore_button("camera")) {
        const vr::Config d;
        c.startThirdPerson = d.startThirdPerson; c.hudInset = d.hudInset; c.hudSize = d.hudSize;
        c.matchLinkBody = d.matchLinkBody; c.unitsPerMetre = d.unitsPerMetre;
        c.showBody = d.showBody;
        c.trueSize = d.trueSize;
        c.trueHeight = d.trueHeight;
        c.bodyHeight = d.bodyHeight;
        c.playerHeight = d.playerHeight;
        c.hideBody = d.hideBody;
        c.hideArms = d.hideArms;
        c.bodyIk = d.bodyIk;
    }
    heading("Comfort");
    choice("Turning", c.turn, {"Snap", "Smooth"});
    if (c.turn == vr::Turn::Snap) slider("Snap angle", "vr.snapDegrees", c.snapDegrees, "%.0f degrees");
    else slider("Turn speed", "vr.smoothDegreesPerSecond", c.smoothDegreesPerSecond, "%.0f degrees/s");
    ImGui::Checkbox("Smooth Camera while Turning", &c.turnSmoothing);
    help("On (the default): while the view turns at 30 or 45 fps, the headset's refreshes between the game's frames show the "
         "last one turned on, so stick turns are as smooth as head turns. Off: the view's turn steps at the frame rate. Virtual "
         "Desktop: set its Synchronous Spacewarp off (not automatic), or it can replace these frames with its own, which don't "
         "follow the stick. Also in the game: F1 > VR.");
    slider("Movement speed", "vr.moveSpeed", c.moveSpeed, "%.2fx");
    ImGui::Checkbox("Turn the view in spin attacks", &c.spinCamera);
    help("First person: the view turns round with Link during the spin attack and the Hurricane Spin. Off keeps the view "
         "still while he spins. Also in the game: F1 > VR.");
    slider("Spin speed", "vr.spinSpeed", c.spinSpeed, "%.2fx");
    help("The spin attack and the Hurricane Spin slowed together with the view's turn: their animation and Link's turn "
         "stay in step. 1.00x is the game's own speed. Also in the game: F1 > VR.");
    // (vr.eyeCrop, "Eye field of view fix", is no longer offered: each eye is drawn with its own projection; the key is
    // still read from settings files. docs/VR_MENU.md)
    if (restore_button("comfort")) {
        const vr::Config d;
        c.turn = d.turn; c.snapDegrees = d.snapDegrees; c.smoothDegreesPerSecond = d.smoothDegreesPerSecond;
        c.turnSmoothing = d.turnSmoothing;
        c.moveSpeed = d.moveSpeed;
        c.spinCamera = d.spinCamera;
        c.spinSpeed = d.spinSpeed;
    }
    heading("Title, file select and cutscenes");
    slider("Title and file select distance", "vr.menuZoomOut", c.menuZoomOut, "%.2fx");
    ImGui::Checkbox("Look around in cutscenes", &c.cutsceneFollow);
    slider("Cutscene camera distance", "vr.cutsceneZoomOut", c.cutsceneZoomOut, "%.2fx");
    slider("Cutscene and dialogue text distance", "vr.textZoomOut", c.textZoomOut, "%.2fx");
    slider("Cutscene and dialogue text height", "vr.textHeight", c.textHeight, "%+.2f");
    help("Textboxes and subtitles of conversations and cutscenes: smaller around the centre of the view (as if farther "
         "away) and higher or lower (share of half the view's height). The gameplay HUD keeps its size.");
    help("How much farther the game's own camera is from what it shows (1.5 = 50 % farther). The gameplay view is not affected.");
    if (restore_button("scenes")) {
        const vr::Config d;
        c.menuZoomOut = d.menuZoomOut; c.cutsceneFollow = d.cutsceneFollow; c.cutsceneZoomOut = d.cutsceneZoomOut;
        c.textZoomOut = d.textZoomOut; c.textHeight = d.textHeight;
    }
}

void tab_controls() {
    auto& c = S.config;
    heading("Hands");
    ImGui::Checkbox("Left-handed (sword in the left hand)", &c.leftHanded);
    slider("Stick dead zone", "vr.stickDeadZone", c.stickDeadZone, "%.2f");
    heading("Wind Waker");
    ImGui::Checkbox("Conduct with your hands too", &c.batonHands);
    slider("Song screen size", "vr.batonUiSize", c.batonUiSize, "%.2fx");
    help("While conducting, the left stick plays the notes and the right stick the beat, as on the GamePad. With "
         "this on, the hand holding the wand (the sword hand) plays the notes with 8 cm strokes up, down, left or right "
         "(its trigger holds the middle note), and the other hand sets the beat by where it is across your body: out, "
         "middle or in, three bands each twice the reach wide (a stick pushed wins over its hand).");
    heading("Buttons: which GamePad button each controller input presses");
    help("Sword hand = the right controller (left when left-handed). The game decides what a button does where (A talks, "
         "opens, picks up; ZL targets; ZR shields...).");
    std::vector<const char*> names;
    for (const auto& b : vr::kButtonNames) names.push_back(b.name[0] ? b.name : "(nothing)");
    if (ImGui::BeginTable("bindings", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
        for (int i = 0; i < vr::kActionCount; ++i) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(vr::kActions[i].label);
            ImGui::TableNextColumn();
            int sel = 0;
            for (int k = 0; k < int(names.size()); ++k)
                if (vr::kButtonNames[k].bit == S.bindings.button[i]) sel = k;
            ImGui::PushID(i);
            ImGui::SetNextItemWidth(200 * g_k);
            if (ImGui::Combo("##b", &sel, names.data(), int(names.size()))) S.bindings.button[i] = vr::kButtonNames[sel].bit;
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (restore_button("buttons")) S.bindings = vr::Bindings{};
    heading("Item wheel and arms");
    ImGui::Checkbox("Item wheel", &c.itemWheel);
    choice("Item wheel puts items on", c.itemWheelButton, {"X (shield hand primary)", "Y (shield hand secondary)", "R (sword hand grip)"});
    ImGui::Checkbox("Choose items by hand", &c.itemWheelHand);
    if (c.itemWheelHand) slider("Item wheel distance", "vr.itemWheelDistance", c.itemWheelDistance, "%.2f m");
    help("Hold the sword hand's trigger (with nothing in Link's hands), or reach over your shield hand's shoulder and "
         "hold its grip: the item wheel opens in front of you. By hand: move that hand onto an item (it lights up) and "
         "let go of the trigger or grip: the item goes on that button and Link takes it out. Let go in the middle to "
         "cancel; right stick up / down changes the bag. Without it: choose with the right stick, then let go of the "
         "trigger or pull the arm forward. Clicking the right stick cancels.");
    ImGui::Checkbox("Link's arms follow the controllers", &c.armIK);
    ImGui::Checkbox("Detached Arms", &c.detachedArms);
    help("Allows VR arms and hands to move more freely by reducing constraints imposed by the player body model: Link's "
         "hands go where your controllers are even beyond his shoulders' reach (his arms move out from his shoulders), "
         "and his wrists turn as far as yours. Takes effect at once, also while playing.");
    if (restore_button("sword")) {
        const vr::Config d;
        c.leftHanded = d.leftHanded; c.stickDeadZone = d.stickDeadZone; c.batonHands = d.batonHands; c.batonUiSize = d.batonUiSize;
        c.itemWheel = d.itemWheel; c.itemWheelButton = d.itemWheelButton; c.itemWheelHand = d.itemWheelHand;
        c.itemWheelDistance = d.itemWheelDistance; c.armIK = d.armIK; c.detachedArms = d.detachedArms;
    }
}

// what Auto picks on this device (vr/vr_upscale.h choose(), by what Detect Headset and Detect PC found); the game
// decides for itself at its start, and F1 > VR says what it uses
std::string auto_pick_text() {
    bool checked, superResolution, synthesis;
    {
        std::lock_guard<std::mutex> lock(g_probe.mutex);
        checked = g_probe.done && g_probe.instance;
        superResolution = g_probe.superResolutionExt;
        synthesis = g_probe.frameSynthesisExt;
    }
    std::string s = "Auto on this device: ";
#if defined(__ANDROID__)
    if (!checked) return s + "press Detect Headset (General) to see (CAS on a standalone headset).";
    (void)superResolution;
    s += "CAS (a standalone headset: the game's own sharpening, once a frame)";
#elif defined(WWHD_STEAM_FRAME_NATIVE) || defined(__aarch64__)
    (void)superResolution;
    s += "CAS (standalone arm64 headset: the game's own sharpening, once a frame)";
    if (!checked) return s + ". Detect Headset (General) checks frame synthesis.";
#else
    (void)superResolution;
    s += "SGSR1 where the eye picture is upscaled";
#endif
    if (checked) s += synthesis ? "; frame synthesis: offered by the runtime" : "; frame synthesis: not offered by the runtime";
    return s + ".";
}

// VR upscaling and frame synthesis (docs/VR_UPSCALING.md, docs/VR_FRAME_SYNTHESIS.md)
void tab_graphics_upscaling() {
    auto& c = S.config;
    heading("Upscaling, frame synthesis and dynamic resolution");
    {
        // VR upscaling (docs/VR_UPSCALING.md)
        // the choices shown (DLSS is not one: docs/VR_DLSS.md; a saved "dlss" shows and runs as Auto)
        static const vr::upscale::Mode kModes[] = {vr::upscale::Mode::Auto, vr::upscale::Mode::Off,
                                                   vr::upscale::Mode::Sgsr1, vr::upscale::Mode::SuperResolution,
                                                   vr::upscale::Mode::Sgsr2, vr::upscale::Mode::Fsr1,
                                                   vr::upscale::Mode::Cas};
        static const char* const kUpscalers[] = {"Auto", "Off", "SGSR1 (Snapdragon Game Super Resolution)",
                                                 "Quest Super Resolution", "SGSR2 (temporal, Snapdragon)",
                                                 "FSR 1 (AMD FidelityFX)", "CAS (contrast adaptive sharpening)"};
        int u = 0;
        for (int i = 0; i < int(std::size(kModes)); ++i)
            if (kModes[i] == c.upscaler) u = i;
        if (ImGui::Combo("VR upscaling", &u, kUpscalers, int(std::size(kUpscalers)))) c.upscaler = kModes[u];
        help("How each eye's picture is scaled up to the headset's resolution. Off by default on PC VR (Windows, Linux), Auto on standalone headsets. Auto picks the best this device offers: "
             "CAS on a standalone headset (Quest, Steam Frame: the game's own sharpening, once a frame), else SGSR1 where the picture is upscaled (the Steam Frame, a PC). A choice the device does not offer falls back to the "
             "plain scaling. The game shows what is in use in F1 > VR. SGSR2 (by choice only): Qualcomm's temporal "
             "upscaler for Quest and Steam Frame: the game's motion vectors and the previous frames give more detail and "
             "steadier edges, at a higher cost; fast motion can leave trails.");
        ImGui::TextWrapped("%s", auto_pick_text().c_str());
        if (c.upscaler == vr::upscale::Mode::Sgsr1 || c.upscaler == vr::upscale::Mode::Auto) {
            ImGui::SliderFloat("SGSR1 sharpness", &c.upscaleSharpness, 1.0f, 2.0f, "%.2f");
            help("SGSR1's edge sharpening: 1 soft, 2 Qualcomm's default.");
        }
        if (c.upscaler == vr::upscale::Mode::Cas || c.upscaler == vr::upscale::Mode::Auto) {
            ImGui::SliderFloat("CAS sharpness", &c.casSharpness, 0.0f, 1.0f, "%.2f");
            ImGui::Checkbox("Edge smoothing (FXAA)", &c.casFxaa);
            help("Smooths the stair-stepped edges of shapes before CAS sharpens the picture (sharpening is kept off the "
                 "edges it smoothed). Costs about 0.5-1 ms of the GPU a frame. On by default on a Quest. Also in the game: "
                 "F1 > VR.");
            help("CAS (contrast adaptive sharpening; Auto on a Quest): 0 soft, 1 strongest, 0.5 the default. Drawn once "
                 "a frame, cheaper than Quest Super Resolution, which the headset runs at every refresh.");
        }
        if (c.upscaler == vr::upscale::Mode::Fsr1) {
            ImGui::SliderFloat("FSR 1 sharpening (stops softer)", &c.fsrSharpness, 0.0f, 2.0f, "%.2f");
            help("FSR 1 (AMD FidelityFX Super Resolution 1): EASU upscaling then RCAS sharpening; upscaling only, no frame "
                 "generation. 0 is the sharpest; each stop halves the sharpening (AMD's samples use 0.2).");
        }
    }
    {
        // VR frame synthesis (docs/VR_FRAME_SYNTHESIS.md)
        static const char* const kSynthesis[] = {"Auto", "Off", "On"};
        int f = int(c.frameSynthesis);
        if (ImGui::Combo("VR frame synthesis", &f, kSynthesis, 3)) c.frameSynthesis = vr::framesynth::Mode(f);
        help("Off by default on PC VR (Windows, Linux), Auto on standalone headsets. The headset makes every other frame itself from the game's motion vectors and depth while the game draws "
             "at half the refresh rate (Meta's Application SpaceWarp on a Quest, frame synthesis on the Steam Frame). "
             "Auto: on standalone headsets that offer it; on a PC the game sends depth for better reprojection. The game "
             "shows what is in use in F1 > VR.");
    }
    {
        // VR dynamic resolution (docs/VR_DYNAMIC_RESOLUTION.md, vr/vr_dynres.h)
        static const char* const kDynres[] = {"Off", "Quality (0.875x to 1x)", "Balanced (0.75x to 1x)",
                                              "Performance (0.625x to 1x)", "Custom"};
        int d = int(c.dynamicResolution);
        if (ImGui::Combo("VR dynamic resolution", &d, kDynres, 5)) c.dynamicResolution = vr::dynres_vr::Mode(d);
        help("While the GPU holds the headset's frame rate back, each eye is drawn at a lower resolution (of the internal "
             "resolution, in steps of 1/8), and higher again once there is room. Measured on the GPU: a frame rate held "
             "back by the CPU keeps the resolution. On a Quest or Steam Frame - Lepton only with multiview off. Changeable in the "
             "game too (F1 > VR); F1 > VR also shows the resolution in use.");
        if (c.dynamicResolution == vr::dynres_vr::Mode::Custom) {
            ImGui::SliderFloat("Lowest scale", &c.dynresMin, 0.5f, 1.0f, "%.3fx");
            ImGui::SliderFloat("Highest scale", &c.dynresMax, 0.5f, 1.0f, "%.3fx");
            if (c.dynresMin > c.dynresMax) c.dynresMin = c.dynresMax;
            ImGui::SliderFloat("GPU target", &c.dynresGpuTarget, 50.0f, 98.0f, "%.0f%% busy");
            ImGui::SliderFloat("Settle time", &c.dynresSettle, 0.5f, 32.0f, "%.1f s");
            help("Scales are of the internal resolution, linear (0.75x is 56 % of the pixels), kept to the steps inside the range "
                 "(1, 0.875, 0.75, 0.625, 0.5). GPU target: how busy the GPU may be before the resolution goes down (up "
                 "again at 10 points under it). Settle time: the wait after a step down before a step up, doubled (up "
                 "to 32 s) when it swings.");
        }
    }
    if (restore_button("upscaling")) {
        const vr::Config d;
        c.upscaler = d.upscaler; c.upscaleSharpness = d.upscaleSharpness; c.fsrSharpness = d.fsrSharpness;
        c.casSharpness = d.casSharpness; c.casFxaa = d.casFxaa;
        c.frameSynthesis = d.frameSynthesis;
        c.dynamicResolution = d.dynamicResolution; c.dynresMin = d.dynresMin; c.dynresMax = d.dynresMax;
        c.dynresGpuTarget = d.dynresGpuTarget; c.dynresSettle = d.dynresSettle;
    }
}

// Extra DLLs (dll_loader.h, docs/dll-loader.md): any DLL the game loads from where it is, at every start
extern SDL_Window* g_window;  // (the launcher window, below)
std::mutex g_dllPickMutex;
std::vector<std::string> g_dllPicked;  // the file dialog's answers (it may answer on another thread)
void SDLCALL dll_picked(void*, const char* const* files, int) {
    if (!files) return;
    std::lock_guard<std::mutex> lock(g_dllPickMutex);
    for (int i = 0; files[i]; ++i) g_dllPicked.push_back(files[i]);
}
void tab_graphics_dlls() {
    auto& dlls = S.graphics.dlls;
    {
        std::lock_guard<std::mutex> lock(g_dllPickMutex);
        for (const std::string& p : g_dllPicked)
            if (std::find(dlls.begin(), dlls.end(), p) == dlls.end()) dlls.push_back(p);
        g_dllPicked.clear();
    }
    heading("Extra DLLs");
    if (dlls.empty()) help("None chosen.");
    for (size_t i = 0; i < dlls.size(); ++i) {
        ImGui::PushID(int(i));
        const bool found = std::filesystem::is_regular_file(std::filesystem::u8path(dlls[i]));
        if (ImGui::SmallButton("Remove")) {
            dlls.erase(dlls.begin() + i);
            ImGui::PopID();
            break;
        }
        ImGui::SameLine();
        if (found) ImGui::TextWrapped("%s", dlls[i].c_str());
        else ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1), "%s (not found)", dlls[i].c_str());
        ImGui::PopID();
    }
    if (ImGui::Button("Add DLL...")) {
        static const SDL_DialogFileFilter filters[] = {{"DLL files (.dll)", "dll"}, {"All files", "*"}};
        const std::string start = dlls.empty() ? std::string() : utf8(std::filesystem::u8path(dlls.back()).parent_path());
        SDL_ShowOpenFileDialog(dll_picked, nullptr, g_window, filters, 2, start.empty() ? nullptr : start.c_str(), true);
    }
    help("Each DLL chosen here is loaded from where it is every time the game starts, before the renderer and VR start "
         "(so a DLL that hooks Vulkan or OpenXR is in place). Save to keep the list. Also in the game: F1 > Graphics > "
         "Extra DLLs. Only choose DLLs you trust: they run with the game's rights. The game logs each one ([dlls] lines).");
}

void tab_graphics() {
    auto& c = S.config;
    heading("Headset");
    bool known, ext;
    float detected;
    {
        std::lock_guard<std::mutex> lock(g_probe.mutex);
        known = g_probe.done && g_probe.instance;
        ext = g_probe.refreshRateExt;
        detected = g_probe.refreshKnown ? g_probe.refreshHz : 0.0f;
    }
    // the refresh rate (one of five) and, from it, the frame-rate choices (vr_config.h frame_rate_choices: Unlocked,
    // capped at the rate, at half of it, Auto); a new rate keeps the frame rate's meaning, its cap follows
    const int hz = int(c.refreshRate);
    if (ImGui::BeginCombo("Refresh rate", vr::refresh_rate_name(hz).c_str())) {
        for (int r : vr::kRefreshRates)
            if (ImGui::Selectable(vr::refresh_rate_name(r).c_str(), r == hz)) vr::choose_refresh_rate(c, r);
        ImGui::EndCombo();
    }
    if (detected > 0 && vr::supported_refresh_rate(detected) != hz)
        ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1), "The headset ran at %.1f Hz when detected (%d Hz chosen)", double(detected), hz);
    help(!known ? "Asked of the headset at the game's start where the runtime lets applications choose (General > Detect "
                  "Headset reads the rate it runs at and selects it)."
         : ext ? "This runtime lets the game choose: the game asks the headset for this rate when it starts (the headset "
                 "decides which rates it offers; the game's settings overlay shows the rate it runs)."
               : "This runtime does not let applications choose: the headset runs at the rate set in the runtime's own "
                 "settings (SteamVR: Settings > Video). Choose that rate here (Detect Headset does).");
    if (ImGui::BeginCombo("VR frame rate", vr::frame_rate_name(c.frameRate, int(c.refreshRate)).c_str())) {
        for (const auto& r : vr::frame_rate_choices(int(c.refreshRate)))
            if (ImGui::Selectable(r.name.c_str(), r.rate == c.frameRate)) c.frameRate = r.rate;
        ImGui::EndCombo();
    }
    help("Capped: at the refresh rate (90 fps at 90 Hz) or at half of it (45 fps at 90 Hz, 36 at 72 Hz). 72 and 80 fps: "
         "on a streamed headset with Streaming optimal (below), else drawn at 60. Unlocked: as many frames as the headset "
         "shows evenly and this computer draws. Auto Mode: capped at the refresh rate while its frames fit, else at half. "
         "Also in the game: F1 > VR.");
    // (docs/VR_EYE_PROJECTION.md "Field of view", 2026-11-12) standalone headsets only: PC VR always draws the whole field
    if (!vr::kPcVrBuild) {
        int fov = int(std::lround(c.fieldOfView * 100.0f));
        if (ImGui::SliderInt("Field of view", &fov, 75, 100, "%d%%")) {
            fov = std::clamp(int(std::lround(fov / 5.0f)) * 5, 75, 100);  // (steps of 5)
            c.fieldOfView = fov / 100.0f;
        }
        help("How much of the headset's view the game draws: lower draws fewer pixels at the same sharpness, for more "
             "frames a second, with a soft dark edge round the view (the lenses' edges are blurry anyway). 85% by "
             "default on a Quest. Applies at the game's next start.");
    }
    if (slider("Headset resolution", "vr.renderScale", c.renderScale, "%.2fx of the headset's size (the eye pictures)"))
        c.renderScale = vr::snap_headset_resolution(c.renderScale);
    for (size_t i = 0; i < std::size(vr::kHeadsetResolutionPresets); ++i) {
        const float p = vr::kHeadsetResolutionPresets[i];
        char label[24];
        std::snprintf(label, sizeof label, "%.2fx##headsetres", double(p));
        if (i) ImGui::SameLine();
        if (ImGui::RadioButton(label, std::fabs(c.renderScale - p) < 0.001f)) c.renderScale = p;
    }
    {
        static const char* const kFoveation[] = {"Off", "Low", "Medium", "High"};
        int f = std::clamp(c.foveation, 0, 3);
        if (ImGui::Combo("Foveated rendering", &f, kFoveation, 4)) c.foveation = f;
        help("The edges of each eye drawn at less detail (where the lenses blur them anyway), for less GPU work: Low, Medium, High. Only on GPUs that support it (Quest); applies at once.");
    }
    if (vr::kPcVrBuild) {
        // (2026-11-12) the desktop window's VR View, SteamVR's choices (vr_config.h vr.desktopView, present.cpp)
        static const char* const kDesktopView[] = {"Left eye", "Right eye", "Both eyes", "Off",
                                                   "Both eyes - Left dominant", "Both eyes - Right dominant"};
        int v = std::clamp(c.desktopView, 0, 5);
        if (ImGui::Combo("VR View (desktop window)", &v, kDesktopView, 6)) c.desktopView = v;
        ImGui::BeginDisabled(c.desktopView == 3);
        ImGui::Checkbox("Fill the window", &c.desktopViewFill);
        ImGui::EndDisabled();
        help("What the game's desktop window shows while you play in the headset, as SteamVR's VR View: the left eye, "
             "the right eye, both eyes side by side, or nothing (Off: a black window, a little less work for the PC). "
             "Both eyes - Left / Right dominant, as SteamVR's: one picture of both eyes' views, wider than one eye's, "
             "the dominant eye's with the other eye's blended in. "
             "Fill the window: the eye picture fills the window with its edges cropped, instead of the whole picture "
             "with black bars (for recording or streaming). The headset's picture does not change.");
    }
    if (vr::kPcVrBuild) {
        ImGui::Checkbox("Automatic streaming settings", &c.streamingAuto);
        help("On: a headset known to be streamed to this computer (a Quest or Pico, Virtual Desktop, ALVR) gets Streaming "
         "optimal when the game starts, and on Virtual Desktop's own runtime (VDXR) Depth for Virtual Desktop too. "
         "Changing either of the two below turns this off, and your choice is kept. No effect on a wired headset. "
             "Also in the game: F1 > VR.");
    }
    {
        // the headset Detect Headset found, if it ran (the game decides at its start): the settings as they will be there
        std::string name, runtime;
        bool found;
        {
            std::lock_guard<std::mutex> lock(g_probe.mutex);
            found = g_probe.done && g_probe.headset;
            name = g_probe.headsetName, runtime = g_probe.runtime;
        }
        vr::StreamNamed n;
        if (found && vr::kPcVrBuild) {
            n.streamed = vr::detected_streamed(0, name, runtime, c.headsetOverride, c.headsetModel) == 1;
            for (char& ch : runtime) ch = char(std::tolower((unsigned char)ch));
            n.vdxr = runtime.find("virtualdesktop") != std::string::npos;
        }
        bool optimal = vr::streaming_optimal(c, n), depth = c.vdxrDepth || vr::vdxr_depth(c, n);
        bool chosen = ImGui::Checkbox("Streaming optimal", &optimal);
        ImGui::BeginDisabled(!optimal);
        chosen |= ImGui::Checkbox("Depth for Virtual Desktop", &depth);
        ImGui::EndDisabled();
        if (chosen) vr::choose_streaming(c, optimal, depth);
        if (vr::kPcVrBuild && c.streamingAuto && !found)
            ImGui::TextDisabled("Automatic: a streamed headset gets them when the game starts (to choose, turn Automatic off).");
    }
    help("With Streaming optimal, on Virtual Desktop's own runtime (VDXR): each eye's depth is sent, so Virtual "
         "Desktop's frame smoothing and reprojection follow head movement and depth when a frame is late or "
         "the network stalls. Not sent while text, menus, the GamePad screen or the item wheel show. "
         "Applies at the next start. Detect Headset turns it on for a streamed headset." " Also in the game: F1 > VR.");
    help("For headsets streamed over Wi-Fi or a cable (Virtual Desktop, Air Link, Steam Link, ALVR). At 72 or 80 Hz "
             "the game draws 72 or 80 fps, a frame on every refresh, instead of 60 (a frame missing every sixth refresh, "
             "which the stream shows as lag). At 90 and 120 Hz nothing changes (90 and 120 fps already fit). No effect on "
             "a wired headset. Auto Mode then holds its rate steadier (judged over 6 s, half the rate below 85 %); off, every "
             "frame-rate mode keeps the wired headset's rules. Detect Headset sets it." " Also in the game: F1 > VR.");
    ImGui::Checkbox("Frame interpolation for VR (at the headset's rate: 90 fps at 90 Hz)", &c.autoFrameRate);
    help("Switches interpolation on for the VR session when it is off; the game logic stays at 30 steps per second.");
    heading("Screen effects in the headset");
    {
        bool noBlur = !c.screenBlur, noBloom = !c.bloom;
        if (ImGui::Checkbox("Disable screen blur", &noBlur)) c.screenBlur = !noBlur;
        help("The game's motion blur (the Swift Sail, some attacks and bosses): the last frame laid over the new one, "
             "zoomed. In the headset it follows the world as your head turns; some find its zoom uncomfortable. Also in "
             "the game: F1 > VR.");
        if (ImGui::Checkbox("Disable bloom", &noBloom)) c.bloom = !noBloom;
        help("The glow around bright light (the sun, torches, glowing items). Off in the headset only: the desktop keeps "
             "the game's Bloom strength setting. Also in the game: F1 > VR.");
        bool noHaze = !c.heatHaze;
        if (ImGui::Checkbox("Disable heat haze", &noHaze)) c.heatHaze = !noHaze;
        help("The shimmer over lava and hot ground (Dragon Roost, lava rooms): in the headset it wobbles with your head, "
             "and drawing it costs frames there. Also in the game: F1 > VR.");
        bool noDof = !c.depthOfField;
        if (ImGui::Checkbox("Disable depth of field", &noDof)) c.depthOfField = !noDof;
        help("The game's blur of distant (and very near) scenery. The headset's stereo already shows how far things are, "
             "and the blur stays where the game focuses, not where you look; off, the distance is sharp and it costs less "
             "GPU time. Only the blur: Hyrule's grey and the telescope's edge are kept. Also in the game: F1 > VR.");
        bool noAo = !c.ambientOcclusion;
        if (ImGui::Checkbox("Disable ambient occlusion", &noAo)) c.ambientOcclusion = !noAo;
        help("The soft dark shading under characters and objects and in corners. Off, its pass is skipped (less GPU time "
             "for each eye) and the picture looks flatter; the sun's shadows stay. Also in the game: F1 > VR.");
        bool noFlare = !c.lensFlare;
        if (ImGui::Checkbox("Disable lens flare", &noFlare)) c.lensFlare = !noFlare;
        help("The sun's rays, rings and glow laid over the picture when you look near the sun: large see-through shapes "
             "over much of both eyes. The sun itself stays. Off by default on a Quest. Also in the game: F1 > VR.");
        bool noShadows = !c.sunShadows;
        if (ImGui::Checkbox("Disable shadow map", &noShadows)) c.sunShadows = !noShadows;
        help("The sun's shadows: Link, characters, trees, grass and objects casting shadows on the ground and on each "
             "other. The game draws them from the sun's view every frame, three times over (near, middle and far), which "
             "costs a lot of CPU on a Quest. Off, nothing casts a sun shadow and everything is lit. Off by default on a "
             "Quest 3 and Quest 3S. Also in the game: F1 > VR.");
        int distance = int(c.drawDistance * 100.0f + 0.5f);
        if (ImGui::SliderInt("Draw distance", &distance, 40, 100, "%d%%")) c.drawDistance = distance / 100.0f;
        help("How far away things are drawn, as a share of the game's own distance: characters, the islands' scenery, "
             "grass and trees farther than that are not drawn (less GPU time). 70% by default on a Quest, 100% (the "
             "original) elsewhere. Also in the game: F1 > VR.");
    }
    heading("Game picture (the game's own graphics settings)");
    int res = 0;
    for (int i = 0; i < 5; ++i)
        if (S.graphics.resScale == kResScales[i]) res = i;
    const char* resNames[] = {"1x (1280x720)", "1.5x (1920x1080)", "2x (2560x1440)", "3x (3840x2160)", "4x (5120x2880)"};
    if (ImGui::Combo("Internal resolution", &res, resNames, 5)) S.graphics.resScale = kResScales[res];
    help("In VR the eye pictures follow Headset resolution (above); this sizes the shadows and the game's other buffers, "
         "and the picture on the desktop outside VR.");
    ImGui::Checkbox("FXAA", &S.graphics.fxaa);
    ImGui::Checkbox("Anisotropic filtering", &S.graphics.aniso);
    ImGui::Checkbox("Prepare shaders at start", &S.graphics.prepareShaders);
    help("Before the game starts, it builds every shader pipeline saved from earlier play while it waits, so first "
         "visits to a place do not stutter while they are built (seconds to a minute or two, longer after a graphics "
         "driver update). On by default. Off: they are built in the background during the title screen. Also in the "
         "game: F1 > Graphics > Shader cache and F1 > VR.");
    tab_graphics_upscaling();
    tab_graphics_dlls();
    heading("Diagnostics");
    ImGui::Checkbox("GamePad window on the desktop too", &c.desktopGamePad);
    help("Off (faster): while VR runs the GamePad screen is shown only in the headset; presenting its desktop window "
         "cost about 8 ms of every frame.");
    ImGui::Checkbox("Performance overlay (in the game window)", &S.graphics.perfOverlay);
    help("The game always logs [vr] timing and eye lines every 10 seconds while VR runs.");
    ImGui::Checkbox("Write a log file", &S.graphics.logFile);
    help("On by default. The game writes everything it logs to captures/wwhd.log (the run before is kept as "
         "wwhd-previous.log; each stops at 64 MiB), from its next start. Send that file with a bug report. The same "
         "setting as F1 > Graphics > Write a log file.");
    if (ImGui::Button("Open the log folder")) {
        // where the game writes captures/: the folder it works in, its release's data folder when it has one (main.cpp
        // enter_data_folder, the same rule), else the game program's folder, where the launcher starts it
        const std::string exe = find_game(S.gameExe);
        if (!exe.empty()) {
            const std::filesystem::path exeDir = std::filesystem::u8path(exe).parent_path();
            const char* install = std::getenv("WWHD_INSTALL_DIR");
            const std::filesystem::path data = start_folder::find(exeDir, "", install ? install : "");
            const std::filesystem::path dir = (data.empty() ? exeDir : data) / "captures";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            SDL_OpenURL(("file:///" + utf8(dir)).c_str());
        }
    }
    help("Opens the captures folder: wwhd.log, wwhd-previous.log and crash logs (crash-<time>.log). Set the game's path "
         "in General > Game first.");
    if (restore_button("graphics")) {
        const vr::Config d;
        c.refreshRate = d.refreshRate; c.renderScale = d.renderScale; c.fieldOfView = d.fieldOfView; c.autoFrameRate = d.autoFrameRate; c.frameRate = d.frameRate;
        c.streamingOptimal = d.streamingOptimal;
        c.vdxrDepth = d.vdxrDepth;
        c.streamingAuto = d.streamingAuto;
        c.desktopGamePad = d.desktopGamePad;
    }
}

// ---------------------------------------------------------------------------------------------
// Extract Game (docs/VR_LAUNCHER.md, "Extract Game"): a disc image (.wud, .wux) or a Cemu archive (.wua) extracted
// by wwhd-extract to a folder, checked, and that folder set as the game's (vr-launcher.ini launcher.gameDir). The
// decisions are game_install.h's, the process extract_runner.h's; this is the window.

SDL_Window* g_window = nullptr;

#ifdef _WIN32
constexpr const char* kExtractorName = "wwhd-extract.exe";
#else
constexpr const char* kExtractorName = "wwhd-extract";
#endif
// wwhd-extract: next to the launcher, else next to the game program
std::string find_extractor() {
#ifdef __ANDROID__
    // the app's native-library folder (VrLauncherActivity passes it), where Android lets an app run a program: there as
    // libwwhd-extract-driver.so (android/build_native.sh VR=1; the name the app's setup uses too)
    if (const char* d = SDL_getenv("WWHD_NATIVE_LIB_DIR")) {
        const std::string p = std::string(d) + "/libwwhd-extract-driver.so";
        if (exists(p)) return p;
    }
    return {};
#endif
    std::vector<std::string> dirs = {host::exe_dir()};
    const std::string exe = find_game(S.gameExe);
    if (!exe.empty()) dirs.push_back(utf8(std::filesystem::u8path(exe).parent_path()));
    for (const auto& d : dirs) {
        const std::string p = d + "/" + kExtractorName;
        if (exists(p)) return p;
    }
    return {};
}

struct Install {
    enum class Step { Idle, Info, Meta, Ready, Extracting, Done, Failed, Cancelled };
    Step step = Step::Idle;
    std::string source, discKey, commonKey, dest;
    bool configure = true;
    // what was detected
    install::SourceInfo info;
    std::string titleId, title, folder, detectError, titleNote;
    std::string metaDir;  // the temporary folder meta/meta.xml was extracted to
    // the destination (checked when it changes)
    std::string checkedDest;
    install::Destination destInfo;
    bool destWasEmpty = true;  // before this extraction: may its folder be removed after a cancel or failure
    // the result
    std::vector<std::string> done;  // what was verified, in order
    std::string result, resultError;
    std::string configPath, backupPath;
    install::Runner runner;
    // a picker's answer (its callback may come on another thread)
    std::mutex pickMutex;
    int pickWhat = -1;
    std::string picked;
    // (desktop) why a picker, a typed path or a dropped file did not take, shown under the source; the path boxes'
    // text while they are edited
    std::string pathProblem;
    std::string typedSource, typedDiscKey, typedCommonKey, typedDest;
    int shownFrame = -100;  // (the last frame the tab was drawn: a dropped file is used only while it is shown)
#if defined(__linux__) && !defined(__ANDROID__)
    std::shared_ptr<linux_picker::Pending> linuxPick;  // the pick open (main thread only)
    int linuxPickWhat = -1;
#endif
    bool confirmOverwrite = false, confirmCleanup = false;
#ifdef __ANDROID__
    // Android: what the system's file picker gives is a content:// link, not a path the extractor can open. It is
    // copied into the app's folder first (import/), on a worker thread, and the copy is used (and removed after the
    // game is extracted)
    struct Import {
        std::thread thread;
        std::atomic<uint64_t> done{0}, total{0};
        std::atomic<bool> running{false}, finished{false}, cancel{false};
        std::string error, path;
        int what = -1;
    } import;
    // several files picked at once (an image with its keys): copied one after another, each to what its name says
    std::vector<std::string> pickedAll;
    std::vector<std::pair<int, std::string>> importQueue;
    bool importedAny = false;
    // the extract location's browser (Android has no folder picker): real folders, the app's storage or (with All
    // files access) the device's shared storage
    bool browse = false;
    std::string browseDir, newFolder;
#endif
} I;

enum Pick { kPickSource, kPickDest, kPickDiscKey, kPickCommonKey };
void SDLCALL picked(void* what, const char* const* files, int) {
    if (!files || !files[0]) return;  // cancelled (or an error: nothing chosen)
    std::lock_guard<std::mutex> lock(I.pickMutex);
    I.pickWhat = int(reinterpret_cast<intptr_t>(what));
    I.picked = files[0];
#ifdef __ANDROID__
    I.pickedAll.clear();
    for (int i = 0; files[i]; ++i) I.pickedAll.push_back(files[i]);
#endif
}
void pick(Pick what) {
    void* tag = reinterpret_cast<void*>(intptr_t(what));
#ifdef __ANDROID__
    // (Android's picker filters by MIME type, which .wud / .wux / .wua have none of: every file is offered)
    // the source: several files at once (the image with its .key file and common.key: each is used for what its name
    // says, and the extractor finds the keys next to the image)
    if (what != kPickDest) SDL_ShowOpenFileDialog(picked, tag, g_window, nullptr, 0, nullptr, what == kPickSource);
    return;
#endif
    static const SDL_DialogFileFilter games[] = {{"Wii U games (.wud, .wux, .wua)", "wud;wux;wua"}, {"All files", "*"}};
    static const SDL_DialogFileFilter keys[] = {{"Key files (.key, .bin, .txt)", "key;bin;txt"}, {"All files", "*"}};
    const std::string start = what == kPickDest ? (!I.dest.empty() ? I.dest : I.source.empty() ? std::string() :
                                                   utf8(std::filesystem::u8path(I.source).parent_path()))
                              : I.source.empty() ? std::string() : utf8(std::filesystem::u8path(I.source).parent_path());
    I.pathProblem.clear();
#if defined(__linux__) && !defined(__ANDROID__)
    // Linux: the installer's own picker (the portal, listened to before it can answer, then GTK, zenity, kdialog) on
    // a worker thread; install_update takes its answer. SDL's own Linux dialog lost the portal's answer or took a
    // failure for a cancel, and Browse did nothing (Niri, SteamOS: the installer's report, 2026-12-09)
    static bool envLogged = false;
    if (!envLogged) envLogged = true, SDL_Log("[launcher] file picker: session: %s", linux_picker::describe_environment().c_str());
    linux_picker::Request rq;
    rq.folder = what == kPickDest;
    rq.title = what == kPickDest ? "Choose where to extract the game" : what == kPickSource ? "Choose your Wii U game (.wud, .wux, .wua)"
               : what == kPickDiscKey ? "Choose the disc key file" : "Choose the Wii U common key file";
    if (!rq.folder) linux_picker::add_sdl_filters(rq, what == kPickSource ? games : keys, 2);
    rq.initial_dir = start;
    if (rq.initial_dir.empty())
        if (const char* home = SDL_getenv("HOME")) rq.initial_dir = home;
    linux_picker::set_parent(rq, g_window);
    linux_picker::abandon(I.linuxPick);  // (a picker still open from before stops waiting)
    I.linuxPickWhat = int(what);
    I.linuxPick = linux_picker::start(rq, [](const std::string& l) { SDL_Log("[launcher] file picker: %s", l.c_str()); });
    (void)tag;
    return;
#endif
    if (what == kPickDest) {
        SDL_ShowOpenFolderDialog(picked, tag, g_window, start.empty() ? nullptr : start.c_str(), false);
        return;
    }
    SDL_ShowOpenFileDialog(picked, tag, g_window, what == kPickSource ? games : keys, 2, start.empty() ? nullptr : start.c_str(), false);
}
#ifndef __ANDROID__
// a path given other than by the picker: typed or pasted into a box (Enter), or a file dropped onto the window. Taken
// as a picker's answer would be (install_update), once it names something there
bool use_path(Pick what, const std::string& typed) {
    const std::string p = path_text::clean(typed);
    if (p.empty()) return false;
    std::error_code ec;
    const auto fp = std::filesystem::u8path(p);
    if (what != kPickDest && !std::filesystem::exists(fp, ec)) {
        I.pathProblem = "Nothing was found at " + p + ". Check the path (the full path).";
        return false;
    }
    I.pathProblem.clear();
    std::lock_guard<std::mutex> lock(I.pickMutex);
    I.pickWhat = int(what);
    I.picked = p;
    return true;
}
// a file or folder dropped onto the launcher's window (SDL_EVENT_DROP_FILE): used while the Extract game tab is shown,
// by what it is: a folder is where to extract to, a .key file a key (one with "common" in its name the common key,
// any other the disc's; keys.txt is not one of them), anything else the game source
void install_dropped(const char* data, int frame) {
    if (!data) return;
    if (frame - I.shownFrame > 2) {
        SDL_Log("[launcher] a dropped file not used: the Extract game tab is not shown (%s)", data);
        return;
    }
    if (I.runner.running()) {
        I.pathProblem = "Busy: drop it again when the extraction or check in progress is done.";
        return;
    }
    const std::string p = path_text::clean(data);
    std::error_code ec;
    const auto fp = std::filesystem::u8path(p);
    if (!std::filesystem::exists(fp, ec)) {
        I.pathProblem = "Nothing was found at the dropped path " + p + ".";
        return;
    }
    Pick what = kPickSource;
    if (std::filesystem::is_directory(fp, ec)) what = kPickDest;
    else {
        const std::string n = install::lower(utf8(fp.filename()));
        if (n.size() > 4 && n.compare(n.size() - 4, 4, ".key") == 0)
            what = n.find("common") != std::string::npos ? kPickCommonKey : kPickDiscKey;
    }
    SDL_Log("[launcher] dropped onto the window: %s (used as the %s)", p.c_str(), what == kPickDest ? "extract location"
            : what == kPickSource ? "game source" : what == kPickDiscKey ? "disc key" : "common key");
    use_path(what, p);
}
#endif

bool is_archive_source() { return I.info.archive; }
std::vector<std::string> key_args() {
    std::vector<std::string> a;
    if (!I.discKey.empty()) { a.push_back("--disc-key"); a.push_back(I.discKey); }
    if (!I.commonKey.empty()) { a.push_back("--common-key"); a.push_back(I.commonKey); }
    return a;
}
void remove_meta_dir() {
    if (I.metaDir.empty()) return;
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::u8path(I.metaDir), ec);
    I.metaDir.clear();
}
// a source chosen (or its keys changed): read it again from the start
void detect() {
    I.runner.cancel();
    I.runner.wait();
    remove_meta_dir();
    I.info = {};
    I.titleId.clear(); I.title.clear(); I.folder.clear(); I.detectError.clear(); I.titleNote.clear();
    I.result.clear(); I.resultError.clear(); I.done.clear();
    I.step = Install::Step::Idle;
    if (I.source.empty()) return;
    std::error_code ec;
    const auto src = std::filesystem::u8path(I.source);
#ifdef __ANDROID__
    // keys imported before (they are kept in the app's import folder): the image's own (<name>.key, which the
    // extractor finds next to it by itself) and the console's common key (common.key, or a file named "common")
    if (I.commonKey.empty() && src.parent_path() == std::filesystem::u8path(android_files()) / "import") {
        for (const auto& e : std::filesystem::directory_iterator(src.parent_path(), ec)) {
            const std::string n = install::lower(utf8(e.path().filename()));
            if (n != "common.key" && n.find("common") != std::string::npos && e.is_regular_file(ec)) I.commonKey = utf8(e.path());
        }
    }
#endif
    if (!std::filesystem::exists(src, ec)) { I.detectError = "The selected file does not exist."; I.step = Install::Step::Failed; return; }
    if (std::filesystem::is_directory(src, ec)) {
        I.detectError = "This is a folder. If it is an already extracted game (with code, content and meta in it), set it "
                        "in General > Game files; otherwise choose the .wud, .wux or .wua file.";
        I.step = Install::Step::Failed;
        return;
    }
    const std::string x = find_extractor();
    if (x.empty()) {
        I.detectError = std::string("The extractor (") + kExtractorName + ") was not found next to the launcher or the game.";
        I.step = Install::Step::Failed;
        return;
    }
    std::vector<std::string> args = {x};
    for (auto& k : key_args()) args.push_back(k);
    args.push_back("info");
    args.push_back(I.source);
    I.step = Install::Step::Info;
    if (!I.runner.start(args)) {
        I.detectError = "The extractor could not be started: " + I.runner.snapshot().error;
        I.step = Install::Step::Failed;
    }
}
// after `info`: the title id (and the archive's title); then its meta/meta.xml for the name
#ifdef __ANDROID__
// what the extractor said, for the message: its own error lines, else (a code not its own: it did not run, as when
// Android's linker refused it) its last lines; also to the device log
std::string android_detail(const install::Runner::Snapshot& s) {
    std::string d = install::error_detail(s.output);
    if (d.empty() && (s.exitCode < 2 || s.exitCode > 10)) {
        std::string tail = s.startFailed ? s.error : s.output;
        while (!tail.empty() && (tail.back() == '\n' || tail.back() == '\r')) tail.pop_back();
        if (tail.size() > 400) tail = "..." + tail.substr(tail.size() - 400);
        d = tail;
    }
    SDL_Log("[launcher] wwhd-extract ended with %d: %s", s.exitCode, s.startFailed ? s.error.c_str() : s.output.c_str());
    return d;
}
#endif
void after_info(const install::Runner::Snapshot& s) {
    I.info = install::parse_info(s.output);
    if (s.exitCode != 0) {
        // an archive with several titles and none chosen also ends here only when info failed otherwise
#ifdef __ANDROID__
        I.detectError = install::extract_error(s.exitCode, android_detail(s), I.info.archive);
#else
        I.detectError = install::extract_error(s.exitCode, install::error_detail(s.output), I.info.archive);
#endif
        I.step = Install::Step::Failed;
        return;
    }
    if (I.info.archive) {
        std::string why;
        const install::ArchiveTitle* t = install::choose_archive_title(I.info.titles, why);
        if (!t) { I.detectError = why; I.step = Install::Step::Failed; return; }
        I.folder = t->folder;
        I.titleId = t->id;
        I.info.files = t->files;
        I.info.bytes = t->bytes;
        I.info.version = t->version;
    } else {
        I.titleId = I.info.titleId;
    }
    if (!install::is_hex16(I.titleId)) { I.detectError = "The extractor did not report a title ID for this file."; I.step = Install::Step::Failed; return; }
    // its meta/meta.xml alone, to a temporary folder
    char name[64];
    std::snprintf(name, sizeof name, "wwhd-install-%llu", (unsigned long long)SDL_GetTicksNS());
    std::error_code ec;
    I.metaDir = utf8(std::filesystem::temp_directory_path(ec) / name);
    std::vector<std::string> args = {find_extractor()};
    for (auto& k : key_args()) args.push_back(k);
    if (!I.folder.empty()) { args.push_back("--title"); args.push_back(I.folder); }
    args.insert(args.end(), {"--only", "meta/meta.xml", "--progress", "extract", I.source, I.metaDir});
    I.step = Install::Step::Meta;
    if (!I.runner.start(args)) { I.step = Install::Step::Ready; I.title.clear(); }
}
void after_meta(const install::Runner::Snapshot& s) {
    const install::Meta m = s.exitCode == 0 ? install::parse_meta(install::read_file(std::filesystem::u8path(I.metaDir) / "meta" / "meta.xml"))
                                            : install::Meta{};
    remove_meta_dir();
    I.title = m.title;
    if (I.title.empty())
        I.titleNote = s.exitCode != 0 ? "Its name could not be read: " + install::extract_error(s.exitCode, install::error_detail(s.output), I.info.archive)
                                      : "Its meta/meta.xml has no English name.";
    const install::KnownTitle* k = install::known_title(I.titleId);
    if (!k) I.titleNote += std::string(I.titleNote.empty() ? "" : " ") + "This title ID is not The Wind Waker HD's.";
    else if (!k->supported) I.titleNote += std::string(I.titleNote.empty() ? "" : " ") + "This is the " + k->region +
                                           " version of The Wind Waker HD, which this port is not built for (USA or Europe).";
    I.step = Install::Step::Ready;
#ifdef __ANDROID__
    // Android: the game's own folder in the app's storage (the game's default "game", where it runs); no folder picker
    if (I.dest.empty()) I.dest = android_files() + "/game";
#endif
    // a suggestion for where it goes: a new folder next to the file, never the launcher's own folder
    if (I.dest.empty()) {
        const auto src = std::filesystem::u8path(I.source);
        I.dest = utf8(src.parent_path() / (utf8(src.stem()) + " (extracted)"));
    }
}

#ifdef __ANDROID__
void remove_imported_source();
#endif
// which version the configured game program was built from (wwhd --guest-build); empty when it cannot say (the
// release's own program, or an older wwhd)
std::string game_build_title(std::string& note) {
#ifdef __ANDROID__
    note = "on Android the game checks this itself when it starts";
    return {};
#endif
    const std::string exe = find_game(S.gameExe);
    if (exe.empty() || !is_game_itself(exe)) { note = "the game program is not wwhd itself, so its version was not asked"; return {}; }
    install::Runner r;
    if (!r.start({exe, "--guest-build"})) { note = "the game program could not be asked for its version"; return {}; }
    const auto s = r.wait();
    std::istringstream in(s.output);
    std::string word, name, id;
    while (in >> word)
        if (word == "build" && in >> name >> id) return install::lower(id);
    note = "the game program did not report its version (an older build)";
    return {};
}
// the extracted (or already present) game checked, then set as the game's folder
void finish(bool extracted) {
    I.done.clear();
    if (extracted) I.done.push_back("Extraction completed.");
    const install::Verify v = install::verify_game(I.dest, I.titleId);
    if (!v.ok) {
        I.step = Install::Step::Failed;
        I.resultError = "The extracted folder is not a complete game:";
        for (auto& p : v.problems) I.resultError += "\n- " + p;
        return;
    }
    I.done.push_back("The game's files are all there (code/cking.rpx, content, meta/meta.xml, title " + install::title_text(I.titleId) + ").");
    I.step = Install::Step::Done;
#ifdef __ANDROID__
    if (extracted && I.source.rfind(android_files() + "/import/", 0) == 0) {
        remove_imported_source();  // (the launcher's own copy of the picked file)
        I.done.push_back("The copy of the source file in the app's folder was removed.");
    }
#endif
    if (!I.configure) {
        I.result = "Not set as the game's folder (you chose not to). To use it, set it in General > Game files.";
        return;
    }
    std::string note;
    const std::string built = game_build_title(note);
    if (!built.empty() && built != I.titleId) {
        I.resultError = "The game's settings were not changed: this game program was built from title " + install::title_text(built) +
                        ", and the extracted game is " + install::title_text(I.titleId) +
                        ". It would refuse to start with it. The extracted files are kept.";
        return;
    }
    if (!built.empty()) I.done.push_back("The game program was built from this same version (title " + install::title_text(built) + ").");
    else I.done.push_back("Not checked: whether the game program was built from this version (" + note + ").");
    if (game_running()) {
        I.resultError = "The game is running: close it, then press \"Use the game already there\" to set this folder.";
        return;
    }
    I.configPath = launcher_path();
    const install::ConfigResult c = install::configure_game_dir(I.configPath, I.dest, replace);
    if (!c.ok) {
        I.resultError = "The game was extracted, but the launcher's settings could not be updated (" + c.error +
                        "). Set the folder by hand in General > Game files:\n" + I.dest;
        return;
    }
    I.backupPath = c.backup;
    S.gameDir = S.savedGameDir = I.dest;  // the launcher's own state, so it is not an unsaved change
    S.launcherFile.load(launcher_path(), note);
    I.done.push_back("Set as the game's folder: launcher.gameDir in " + I.configPath + " (read back and checked)" +
                     (c.backup.empty() ? "." : "; the previous file is kept as " + c.backup + "."));
    I.result = "The game is ready to start from the General tab. (It has not been started yet.)";
}
void start_extract() {
    const auto d = install::check_destination(I.dest, host::exe_dir());
    if (!d.valid) { I.resultError = d.problem; return; }
    I.destWasEmpty = !d.exists || d.empty;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::u8path(I.dest), ec);
    if (ec) { I.resultError = "The folder could not be created: " + ec.message(); return; }
    std::vector<std::string> args = {find_extractor()};
    for (auto& k : key_args()) args.push_back(k);
    if (!I.folder.empty()) { args.push_back("--title"); args.push_back(I.folder); }
    args.insert(args.end(), {"--progress", "extract", I.source, I.dest});
    I.result.clear(); I.resultError.clear(); I.done.clear();
    I.step = Install::Step::Extracting;
    if (!I.runner.start(args)) { I.step = Install::Step::Failed; I.resultError = "The extractor could not be started: " + I.runner.snapshot().error; }
    I.checkedDest.clear();
}
#ifdef __ANDROID__
// the file name in a content:// link (its last path segment, %-decoded; documents name it "primary:Download/x.wua")
std::string uri_file_name(const std::string& uri) {
    std::string d;
    for (size_t i = 0; i < uri.size(); ++i) {
        if (uri[i] == '%' && i + 2 < uri.size()) {
            d += char(std::strtol(uri.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else {
            d += uri[i];
        }
    }
    const size_t cut = d.find_last_of("/:");
    std::string name = cut == std::string::npos ? d : d.substr(cut + 1);
    for (char& c : name)
        if (c == '\\' || c == '"' || c < 32) c = '_';
    return name.empty() ? std::string("picked-file") : name;
}
// a picked file copied into the app's folder (import/) on a worker thread
void start_import(int what, const std::string& uri) {
    auto& im = I.import;
    if (im.running) return;
    if (im.thread.joinable()) im.thread.join();
    im.what = what;
    im.error.clear();
    im.done = im.total = 0;
    im.finished = false;
    im.cancel = false;
    im.running = true;
    const std::filesystem::path dir = std::filesystem::u8path(android_files()) / "import";
    im.path = utf8(dir / std::filesystem::u8path(uri_file_name(uri)));
    const long long known = android_call_long("contentSize", uri);  // (its provider's size: SDL's may be unknown)
    SDL_Log("[launcher] copying %s into %s (%lld bytes)", uri.c_str(), im.path.c_str(), known);
    im.thread = std::thread([uri, dir, known] {
        auto& m = I.import;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        SDL_IOStream* in = SDL_IOFromFile(uri.c_str(), "rb");
        std::FILE* out = in ? std::fopen(m.path.c_str(), "wb") : nullptr;
        if (!in) m.error = std::string("The file could not be opened: ") + SDL_GetError();
        else if (!out) m.error = "The app's folder could not be written (" + m.path + ").";
        else {
            const Sint64 size = SDL_GetIOSize(in);
            m.total = size > 0 ? uint64_t(size) : known > 0 ? uint64_t(known) : 0;
            std::vector<char> buf(4 << 20);
            for (;;) {
                if (m.cancel) { m.error = "Copying was cancelled."; break; }
                const size_t n = SDL_ReadIO(in, buf.data(), buf.size());
                if (n == 0) {
                    if (SDL_GetIOStatus(in) != SDL_IO_STATUS_EOF) m.error = std::string("Reading the file failed: ") + SDL_GetError();
                    break;
                }
                if (std::fwrite(buf.data(), 1, n, out) != n) { m.error = "The copy could not be written (is the storage full?)."; break; }
                m.done += n;
            }
        }
        if (out && std::fclose(out) != 0 && m.error.empty()) m.error = "The copy could not be written (is the storage full?).";
        if (in) SDL_CloseIO(in);
        if (!m.error.empty()) std::filesystem::remove(std::filesystem::u8path(m.path), ec);
        m.running = false;
        m.finished = true;
    });
}
// the copy of the source, once the game is extracted from it (or another file is chosen): removed
void remove_imported_source() {
    if (I.source.empty()) return;
    const std::filesystem::path src = std::filesystem::u8path(I.source);
    if (src.parent_path() != std::filesystem::u8path(android_files()) / "import") return;  // (only our own copies)
    std::error_code ec;
    std::filesystem::remove(src, ec);
}
#endif

// each frame: a picker's answer, and a finished process
void install_update() {
#if defined(__linux__) && !defined(__ANDROID__)
    {
        linux_picker::Result r;
        if (linux_picker::take(I.linuxPick, r)) {
            I.linuxPick.reset();
            if (r.status == linux_picker::Status::Ok && !r.path.empty()) {
                std::lock_guard<std::mutex> lock(I.pickMutex);
                I.pickWhat = I.linuxPickWhat;
                I.picked = r.path;
            } else if (r.status == linux_picker::Status::Failed || r.status == linux_picker::Status::Unavailable) {
                I.pathProblem = "No file browser could open (" + r.error + "). Type or paste the path into the box and press "
                                "Enter, or drop the file onto this window.";
            }
            SDL_Log("[launcher] file picker: %s%s%s", linux_picker::status_name(r.status), r.method.empty() ? "" : " by ",
                    r.method.c_str());
        }
    }
#endif
    {
        std::lock_guard<std::mutex> lock(I.pickMutex);
        if (I.pickWhat >= 0) {
            const int what = I.pickWhat;
            I.pickWhat = -1;
            if (what == kPickDest) { I.dest = I.picked; I.checkedDest.clear(); }
#ifdef __ANDROID__
            else if (I.picked.rfind("content://", 0) == 0) {
                // each picked file to what its name says: a .key file is a key (common.key, or one named "common",
                // the console's common key; any other the disc's), anything else the game source
                I.importQueue.clear();
                bool source = false;
                for (const auto& uri : I.pickedAll) {
                    int as = what;
                    if (what == kPickSource) {
                        const std::string n = install::lower(uri_file_name(uri));
                        const bool key = n.size() > 4 && n.compare(n.size() - 4, 4, ".key") == 0;
                        as = key ? (n.find("common") != std::string::npos ? kPickCommonKey : kPickDiscKey) : kPickSource;
                    }
                    if (as == kPickSource) {
                        if (source) continue;  // (one game source: the first)
                        source = true;
                    }
                    I.importQueue.push_back({as, uri});
                }
                if (source) remove_imported_source();
                I.importedAny = false;
                if (!I.importQueue.empty()) {
                    const auto next = I.importQueue.front();
                    I.importQueue.erase(I.importQueue.begin());
                    start_import(next.first, next.second);
                }
            }
#endif
            else {
                if (what == kPickSource) { I.source = I.picked; I.dest.clear(); }
                if (what == kPickDiscKey) I.discKey = I.picked;
                if (what == kPickCommonKey) I.commonKey = I.picked;
                detect();
            }
        }
    }
#ifdef __ANDROID__
    if (I.import.finished.exchange(false)) {
        if (I.import.thread.joinable()) I.import.thread.join();
        if (!I.import.error.empty()) {
            SDL_Log("[launcher] copy failed: %s", I.import.error.c_str());
            I.importQueue.clear();
            I.detectError = I.import.error;
            I.step = Install::Step::Failed;
        } else {
            if (I.import.what == kPickSource) I.source = I.import.path;
            if (I.import.what == kPickDiscKey) I.discKey = I.import.path;
            if (I.import.what == kPickCommonKey) I.commonKey = I.import.path;
            I.importedAny = true;
            if (!I.importQueue.empty()) {
                const auto next = I.importQueue.front();
                I.importQueue.erase(I.importQueue.begin());
                start_import(next.first, next.second);
            } else {
                detect();
            }
        }
    }
#endif
    const auto s = I.runner.snapshot();
    if (!s.finished || s.running) return;
    if (I.step == Install::Step::Info) after_info(s);
    else if (I.step == Install::Step::Meta) after_meta(s);
    else if (I.step == Install::Step::Extracting) {
        I.checkedDest.clear();
        if (s.cancelled) {
            I.step = Install::Step::Cancelled;
            I.resultError = "Extraction was cancelled. Some files may remain in the destination folder; the game's settings "
                            "were not changed.";
        } else if (s.exitCode != 0 || s.startFailed) {
            I.step = Install::Step::Failed;
#ifdef __ANDROID__
            I.resultError = "Extraction failed. " + install::extract_error(s.exitCode, android_detail(s), I.info.archive) +
#else
            I.resultError = "Extraction failed. " + install::extract_error(s.exitCode, install::error_detail(s.output), I.info.archive) +
#endif
                            "\nSome files may remain in the destination folder; the game's settings were not changed.";
        } else {
            finish(true);
        }
    }
}

#ifdef __ANDROID__
// The extract location on Android: real folders (the extractor writes by path), in the app's own storage (always) or
// the device's shared storage (with All files access, which this asks the system for). The game reads it from the
// same app, so it can use it too (its folder is passed with --game)
void dest_browser() {
    if (I.browse) {
        ImGui::OpenPopup("Extract to##browser");
        I.browse = false;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x * 0.9f, vp->WorkSize.y * 0.85f), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal("Extract to##browser", nullptr, ImGuiWindowFlags_NoSavedSettings)) return;
    static double checked = -10;
    static bool allFiles = false;
    if (ImGui::GetTime() - checked > 1.0) {  // (back from the system's permission screen)
        allFiles = android_call_bool("hasAllFilesAccess");
        checked = ImGui::GetTime();
    }
    const std::string appRoot = android_files(), deviceRoot = "/storage/emulated/0";
    if (ImGui::Button("App storage")) I.browseDir = appRoot;
    ImGui::SameLine();
    if (allFiles) {
        if (ImGui::Button("Device storage")) I.browseDir = deviceRoot;
    } else if (ImGui::Button("Allow device storage...")) {
        android_call("requestAllFilesAccess", nullptr);
    }
    if (!allFiles) help("Device storage (your Download folder, for example) needs All files access for this app; App storage always works.");
    ImGui::Separator();
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path here = fs::u8path(I.browseDir);
    ImGui::TextWrapped("%s", I.browseDir.c_str());
    const bool atRoot = I.browseDir == appRoot || I.browseDir == deviceRoot || here == here.parent_path();
    ImGui::BeginDisabled(atRoot);
    if (ImGui::Button("Up")) I.browseDir = utf8(here.parent_path());
    ImGui::EndDisabled();
    ImGui::SameLine();
    char name[128];
    std::snprintf(name, sizeof name, "%s", I.newFolder.c_str());
    ImGui::SetNextItemWidth(260 * g_k);
    if (ImGui::InputTextWithHint("##newfolder", "new folder name", name, sizeof name)) I.newFolder = name;
    ImGui::SameLine();
    ImGui::BeginDisabled(I.newFolder.empty() || I.newFolder.find('/') != std::string::npos || I.newFolder == "." || I.newFolder == "..");
    if (ImGui::Button("Create folder")) {
        const fs::path made = here / fs::u8path(I.newFolder);
        if (fs::create_directories(made, ec) || fs::is_directory(made, ec)) {
            I.browseDir = utf8(made);
            I.newFolder.clear();
        }
    }
    ImGui::EndDisabled();
    // its folders, alphabetically (hidden ones left out)
    std::vector<std::string> dirs;
    for (const auto& e : fs::directory_iterator(here, fs::directory_options::skip_permission_denied, ec)) {
        const std::string n = utf8(e.path().filename());
        if (!n.empty() && n[0] != '.' && e.is_directory(ec)) dirs.push_back(n);
    }
    std::sort(dirs.begin(), dirs.end());
    ImGui::BeginChild("##folders", ImVec2(0, -ImGui::GetFrameHeightWithSpacing() * 1.6f), ImGuiChildFlags_Borders);
    if (ec) ImGui::TextColored(ImVec4(1, 0.6f, 0.4f, 1), "This folder cannot be read (%s).", ec.message().c_str());
    for (const auto& n : dirs)
        if (ImGui::Selectable((n + "/").c_str())) I.browseDir = utf8(here / fs::u8path(n));
    if (dirs.empty() && !ec) ImGui::TextDisabled("(no folders here)");
    ImGui::EndChild();
    if (ImGui::Button("Use this folder")) {
        I.dest = I.browseDir;
        I.checkedDest.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel##browser")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}
#endif

#ifndef __ANDROID__
// (desktop) a path box: what is chosen, editable: a path typed or pasted and Enter (or leaving the box after a change)
// uses it, as Browse... would. While it is not being edited it shows what is chosen (or `empty`)
void path_box(const char* id, const std::string& value, std::string& typed, Pick what, float width, const char* empty = "") {
    char buf[2048];
    const ImGuiID iid = ImGui::GetID(id);
    const bool editing = ImGui::GetActiveID() == iid;
    if (!editing) typed = value.empty() ? std::string() : value;
    SDL_strlcpy(buf, typed.c_str(), sizeof buf);
    ImGui::SetNextItemWidth(width);
    const bool enter = ImGui::InputTextWithHint(id, empty, buf, sizeof buf, ImGuiInputTextFlags_EnterReturnsTrue);
    typed = buf;
    const bool left = ImGui::IsItemDeactivatedAfterEdit();
    if (!value.empty() && ImGui::IsItemHovered() && !editing) ImGui::SetTooltip("%s", value.c_str());
    if ((enter || left) && path_text::clean(typed) != value && !path_text::clean(typed).empty()) use_path(what, typed);
}
#endif
void tab_install() {
    install_update();
    I.shownFrame = ImGui::GetFrameCount();
#ifdef __ANDROID__
    if (I.dest.empty()) I.dest = android_files() + "/game";  // (the game's own folder, until another is chosen)
    dest_browser();
#endif
    const bool busy = I.runner.running();
#ifdef __ANDROID__
    help("Extract the game from your own dump of it: a Cemu archive (.wua: already decrypted, no keys needed) or a Wii U "
         "disc image (.wud or .wux: decrypted while it is extracted, with its keys from your own console). For a disc "
         "image, choose the image, its .key file and your common.key together: each is used for what its name says. The "
         "files are copied into the app's folder first (the image is removed again once the game is extracted; the keys "
         "are kept for next time): keep room for the copy.");
    const bool importing = I.import.running.load();
#else
    help("Extract the game from your own dump of it, for the game built from source (wwhd): a Wii U disc image (.wud or "
         ".wux, with its .key file and your console's common key) or a Cemu archive (.wua, no keys needed). The release's "
         "own program does this in its first start instead.");
    constexpr bool importing = false;
#endif

    heading("Game source");
    ImGui::BeginDisabled(busy || importing);
#ifdef __ANDROID__
    ImGui::SetNextItemWidth(-110 * g_k);
    ImGui::InputText("##source", I.source.data(), I.source.size() + 1, ImGuiInputTextFlags_ReadOnly);
    if (!I.source.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", I.source.c_str());
#else
    path_box("##source", I.source, I.typedSource, kPickSource, -110 * g_k, "Type or paste the path, or drop the file here");
#endif
    ImGui::SameLine();
    if (ImGui::Button("Browse...##source")) pick(kPickSource);
    if (!I.info.archive && !I.source.empty()) {
        help("Disc images need two keys from your own console. Without a choice here, the extractor looks for the image's "
             "name with .key and for common.key next to the image.");
        auto keyRow = [&](const char* label, std::string& v, Pick what, const char* id) {
            ImGui::Text("%s", label);
#ifdef __ANDROID__
            ImGui::SetNextItemWidth(-200 * g_k);
            std::string shown = v.empty() ? "(automatic)" : v;
            ImGui::InputText(id, shown.data(), shown.size() + 1, ImGuiInputTextFlags_ReadOnly);
#else
            path_box(id, v, what == kPickDiscKey ? I.typedDiscKey : I.typedCommonKey, what, -200 * g_k, "(automatic)");
#endif
            ImGui::SameLine();
            ImGui::PushID(id);
            if (ImGui::Button("Browse...")) pick(what);
            ImGui::SameLine();
            if (ImGui::Button("Automatic") && !v.empty()) { v.clear(); detect(); }
            ImGui::PopID();
        };
        keyRow("Disc key file", I.discKey, kPickDiscKey, "##disckey");
        keyRow("Wii U common key file", I.commonKey, kPickCommonKey, "##commonkey");
    }
    ImGui::EndDisabled();
#ifndef __ANDROID__
    help("Browse..., or type or paste a path into a box and press Enter, or drop the files onto this window (a .key file "
         "is used as a key: one with \"common\" in its name as the common key; a folder as where to extract to).");
    if (!I.pathProblem.empty()) ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), "%s", I.pathProblem.c_str());
#endif

    heading("Detected game");
    if (I.step == Install::Step::Info || I.step == Install::Step::Meta) {
        ImGui::TextDisabled("Reading the game's information...");
    } else if (!I.detectError.empty()) {
        ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), "Not usable:");
        ImGui::TextWrapped("%s", I.detectError.c_str());
    } else if (!I.titleId.empty()) {
        ImGui::Text("Title:     %s", I.title.empty() ? "Unknown title" : I.title.c_str());
        const install::KnownTitle* k = install::known_title(I.titleId);
        ImGui::Text("Title ID:  %s%s%s%s", install::title_text(I.titleId).c_str(), k ? " (" : "", k ? k->region : "", k ? ")" : "");
        ImGui::Text("Size:      %s in %llu files%s", install::size_text(I.info.bytes).c_str(), (unsigned long long)I.info.files,
                    I.info.archive ? " (Cemu archive)" : " (disc image)");
        if (!I.titleNote.empty()) ImGui::TextColored(ImVec4(1, 0.75f, 0.4f, 1), "%s", I.titleNote.c_str());
    } else {
        ImGui::TextDisabled("Choose a file above.");
    }

    heading("Extract to");
    ImGui::BeginDisabled(busy);
#ifdef __ANDROID__
    ImGui::SetNextItemWidth(-110 * g_k);
    ImGui::InputText("##dest", I.dest.data(), I.dest.size() + 1, ImGuiInputTextFlags_ReadOnly);
    if (!I.dest.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", I.dest.c_str());
#else
    path_box("##dest", I.dest, I.typedDest, kPickDest, -110 * g_k, "Type or paste a folder, or drop it here");
#endif
#ifndef __ANDROID__
    ImGui::SameLine();
    if (ImGui::Button("Browse...##dest")) pick(kPickDest);
#else
    // Android has no folder picker: the launcher's own browser of real folders (dest_browser)
    ImGui::SameLine();
    if (ImGui::Button("Choose...##dest")) {
        std::error_code ec;
        std::filesystem::path at = std::filesystem::u8path(I.dest);
        while (!at.empty() && !std::filesystem::is_directory(at, ec) && at != at.parent_path()) at = at.parent_path();
        I.browseDir = std::filesystem::is_directory(at, ec) ? utf8(at) : android_files();
        I.browse = true;
    }
#endif
    ImGui::EndDisabled();
    if (I.checkedDest != I.dest && !busy) {
        I.checkedDest = I.dest;
        I.destInfo = install::check_destination(I.dest, host::exe_dir());
    }
    const install::Destination& d = I.destInfo;
    const bool sameGame = d.hasGame && !I.titleId.empty() && d.gameTitleId == I.titleId;
    if (!I.dest.empty()) {
        if (!d.valid) ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), "%s", d.problem.c_str());
        else {
            std::string line = !d.exists ? "A new folder will be made." : d.empty ? "The folder is empty." :
                               sameGame ? "This folder already holds this game." :
                               d.hasGame && d.gameTitleId.empty() ? "This folder already holds a game (its version could not be read): extracting replaces its files." :
                               d.hasGame ? "This folder already holds a game (another version): extracting replaces its files." :
                               "The folder is not empty: files with the same names are replaced, nothing else is deleted.";
            if (d.spaceKnown) {
                line += " Free space: " + install::size_text(d.freeBytes);
                if (I.info.bytes) line += d.freeBytes < I.info.bytes ? " (not enough: " + install::size_text(I.info.bytes) + " needed)." : ".";
                else line += ".";
            } else {
                line += " The free space could not be determined.";
            }
            ImGui::TextWrapped("%s", line.c_str());
        }
    }
    ImGui::BeginDisabled(busy);
    ImGui::Checkbox("Configure ZeldaWWHD-VR to use this game", &I.configure);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Sets the launcher's game folder (launcher.gameDir in %s) once the game is extracted and checked.", launcher_path().c_str());

    heading("Extraction progress");
    const auto s = I.runner.snapshot();
#ifdef __ANDROID__
    if (I.import.running) {
        // the picked file copied into the app's folder first (the extraction's first stage on Android)
        const uint64_t done = I.import.done, total = I.import.total;
        char overlay[80];
        if (total) std::snprintf(overlay, sizeof overlay, "%.0f%%  (%s of %s)", double(done) * 100.0 / double(total),
                                 install::size_text(done).c_str(), install::size_text(total).c_str());
        else std::snprintf(overlay, sizeof overlay, "%s", install::size_text(done).c_str());
        ImGui::ProgressBar(total ? float(double(done) / double(total)) : -1.0f * float(ImGui::GetTime()), ImVec2(-1, 0), overlay);
        ImGui::Text("Copying the file into the app's folder (%zu more after it)...", I.importQueue.size());
    } else if (I.step == Install::Step::Info || I.step == Install::Step::Meta) {
        ImGui::ProgressBar(-1.0f * float(ImGui::GetTime()), ImVec2(-1, 0), "Reading the game's information...");
    } else
#endif
    if (I.step == Install::Step::Extracting) {
        const char* phase = s.progress.phase == "verify" ? "Checking the archive (its checksum)..." : "Extracting game files...";
        if (s.progress.total > 0) {
            const float f = float(double(s.progress.done) / double(s.progress.total));
            char overlay[64];
            std::snprintf(overlay, sizeof overlay, "%.0f%%  (%s of %s)", double(f) * 100.0, install::size_text(s.progress.done).c_str(),
                          install::size_text(s.progress.total).c_str());
            ImGui::ProgressBar(f, ImVec2(-1, 0), overlay);
        } else {
            ImGui::ProgressBar(-1.0f * float(ImGui::GetTime()), ImVec2(-1, 0), "Preparing...");  // no total yet: indeterminate
        }
        ImGui::Text("%s", phase);
    } else if (I.step == Install::Step::Done) {
        ImGui::ProgressBar(1.0f, ImVec2(-1, 0), "Done");
    } else {
        ImGui::ProgressBar(0.0f, ImVec2(-1, 0), "");
    }

    const bool ready = !busy && !I.titleId.empty() && I.detectError.empty() && d.valid &&
                       (I.step == Install::Step::Ready || I.step == Install::Step::Done || I.step == Install::Step::Failed ||
                        I.step == Install::Step::Cancelled);
    ImGui::BeginDisabled(!ready);
    if (ImGui::Button("Extract Game", ImVec2(180 * g_k, 0))) {
        if (d.exists && !d.empty) I.confirmOverwrite = true;
        else start_extract();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
#ifdef __ANDROID__
    ImGui::BeginDisabled(!busy && !importing);  // (also the copy into the app's folder)
    if (ImGui::Button("Cancel", ImVec2(120 * g_k, 0))) {
        I.import.cancel = true;
        I.importQueue.clear();
        I.runner.cancel();
    }
    ImGui::EndDisabled();
#else
    ImGui::BeginDisabled(!busy);
    if (ImGui::Button("Cancel", ImVec2(120 * g_k, 0))) I.runner.cancel();
    ImGui::EndDisabled();
#endif
    if (sameGame && !busy) {
        ImGui::SameLine();
        if (ImGui::Button("Use the game already there")) finish(false);
    }

    // status
    ImGui::Separator();
    if (busy) ImGui::Text("Status: %s", I.step == Install::Step::Extracting ? "extracting" : "reading the source");
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.9f, 0.5f, 1));
    for (const auto& line : I.done) ImGui::TextWrapped("%s", line.c_str());
    ImGui::PopStyleColor();
    if (!I.result.empty()) ImGui::TextWrapped("%s", I.result.c_str());
    if (!I.resultError.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.5f, 0.4f, 1));
        ImGui::TextWrapped("%s", I.resultError.c_str());
        ImGui::PopStyleColor();
    }
    if (!busy && I.step == Install::Step::Ready && I.result.empty() && I.resultError.empty()) ImGui::Text("Status: Ready");
    if (I.step == Install::Step::Done || ((I.step == Install::Step::Failed || I.step == Install::Step::Cancelled) && exists(I.dest))) {
#ifndef __ANDROID__  // (Android does not open an app's private folders in a file manager by a file:// link)
        if (ImGui::Button("Open the game folder")) SDL_OpenURL(("file:///" + I.dest).c_str());
        if ((I.step == Install::Step::Failed || I.step == Install::Step::Cancelled) && I.destWasEmpty && exists(I.dest)) {
            ImGui::SameLine();
#else
        if ((I.step == Install::Step::Failed || I.step == Install::Step::Cancelled) && I.destWasEmpty && exists(I.dest)) {
#endif
            if (ImGui::Button("Remove the partly extracted files...")) I.confirmCleanup = true;
        }
    }

    if (I.confirmOverwrite) { ImGui::OpenPopup("Extract into this folder?"); I.confirmOverwrite = false; }
    if (ImGui::BeginPopupModal("Extract into this folder?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextWrapped("%s", I.dest.c_str());
        ImGui::Text("is not empty. Files with the same names as the game's are replaced;\nnothing else in it is deleted.");
        if (ImGui::Button("Extract")) { ImGui::CloseCurrentPopup(); start_extract(); }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (I.confirmCleanup) { ImGui::OpenPopup("Remove the partly extracted files?"); I.confirmCleanup = false; }
    if (ImGui::BeginPopupModal("Remove the partly extracted files?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("This deletes the folder and everything in it:");
        ImGui::TextWrapped("%s", I.dest.c_str());
        ImGui::Text("It was empty (or not there) before this extraction.");
        if (ImGui::Button("Delete it")) {
            std::error_code ec;
            std::filesystem::remove_all(std::filesystem::u8path(I.dest), ec);
            I.resultError = ec ? "It could not be removed: " + ec.message() : "The partly extracted folder was removed.";
            I.checkedDest.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Keep it")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

}  // namespace

// --check [--probe] [--dlss] [--check-save]: what the window would show, as text, without a window (tests, support):
// the settings file and its unusable values, the active runtime, optionally the headset and Detect PC, the game it
// would start; with --check-save the settings are saved again (a round trip through the writer). --start-fresh or
// --keep-settings answers the older-build question first, as its buttons do (tests)
int g_checkAnswer = 0;  // 1 start fresh, 2 keep my settings
int check(bool probe, bool dlss, bool saveToo) {
    load();
    if (g_checkAnswer) {
        std::string backup;
        const bool ok = g_checkAnswer == 1 ? fresh_settings(backup) : keep_old_settings();
        std::printf("%s: %s%s\n", g_checkAnswer == 1 ? "start fresh" : "keep my settings", ok ? "done" : S.error.c_str(),
                    ok && !backup.empty() ? (", set aside " + backup).c_str() : "");
        load();
    }
    std::printf("settings: %s%s\n", settings_path().c_str(), S.error.empty() ? "" : (" (" + S.error + ")").c_str());
    for (const auto& p : S.problems) std::printf("unusable (default kept): %s\n", p.c_str());
    std::printf("runtime: %s%s%s\n", S.runtime.manifest.empty() ? "none set" : S.runtime.name.c_str(),
                S.runtime.manifest.empty() ? "" : " - ", S.runtime.manifest.c_str());
    if (probe) {
        probe_headset(find_game(S.gameExe));
        while (g_probe.running) SDL_Delay(20);
        std::lock_guard<std::mutex> lock(g_probe.mutex);
        std::printf("headset: %s%s (runtime %s; refresh rate choice %s)\n", g_probe.headset ? "found: " : "none: ",
                    g_probe.headset ? g_probe.headsetName.c_str() : g_probe.error.c_str(), g_probe.runtime.c_str(),
                    g_probe.refreshRateExt ? "offered" : "not offered");
    }
    if (probe) {
        apply_detected_refresh();
        std::lock_guard<std::mutex> lock(g_probe.mutex);
        if (!g_probe.refreshMessage.empty()) std::printf("refresh: %s\n", g_probe.refreshMessage.c_str());
    }
    if (dlss) {
        probe_pc(find_game(S.gameExe));
        while (g_pc.running) SDL_Delay(20);
        std::lock_guard<std::mutex> lock(g_pc.mutex);
        S.dlss = read_pc_status(g_pc.line);
        std::printf("dlss: %s%s; DLSS 5 %s\n", g_pc.error.empty() ? "" : ("Detect PC failed: " + g_pc.error + "; ").c_str(),
                    S.dlss.present ? S.dlss.status.c_str() : "not checked",
                    S.dlss.neuralRendering ? "can be turned on"
                    : !own_dlss5_copy(find_game(S.gameExe)).empty() ? "can be turned on (own copy of nvngx_dlssnr.dll)"
                                                                     : "stays off");
    }
    const std::string exe = find_game(S.gameExe);
    // (the older-build question, as the window would ask it: settings.ini's and vr-launcher.ini's builds)
    std::printf("older-build question: %s (settings.ini: %s, vr-launcher.ini: %s)\n", old_settings() ? "asked" : "not asked",
                !exists(settings_path()) ? "none" : settings_build().empty() ? "no build" : settings_build().c_str(),
                !exists(launcher_path()) ? "none" : launcher_build().empty() ? "no build" : launcher_build().c_str());
    if (!S.gameDir.empty()) std::printf("game files: %s\n", S.gameDir.c_str());
    std::printf("game: %s%s\n", exe.empty() ? "not found" : exe.c_str(), exe.empty() ? "" : is_game_itself(exe) ? " (the game)" : " (the release's program)");
    std::printf("vr.enabled=%d vr.menuDistance=%.3f vr.menuPlacement=%d vr.refreshRate=%g vr.frameRate=%s\n", int(S.config.enabled),
                double(S.config.menuDistance), int(S.config.menuPlacement), double(S.config.refreshRate),
                vr::frame_rate_name(S.config.frameRate, int(S.config.refreshRate)).c_str());
    if (saveToo) {
        S.saved.menuDistance = -1;  // force a difference: save() writes the current values
        if (!save()) { std::printf("save failed: %s\n", S.error.c_str()); return 1; }
        std::printf("saved\n");
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------
// the screens (2026-12-08, the owner's design: docs/VR_LAUNCHER.md "Look"; launcher_theme.h): the main menu over the
// title picture (a column of plates under its logo), and the settings window (sections on the left, the chosen one's
// settings on the right). Its X, Esc, Android's back button and a controller's B go back to the main menu.

enum class Screen { Menu, Settings };
struct Section {
    const char* name;
    const char* about;
    void (*draw)();
};
const Section kSections[] = {
    {"General", "The VR runtime, your headset and where the game is.", tab_general},
    {"Camera and comfort", "How you see the world and move through it.", tab_camera},
    {"Menus and HUD", "The menu panel, the handheld GamePad and the wrist HUD.", tab_menus},
    {"Controllers", "Your hands, the buttons, the Wind Waker and the item wheel.", tab_controls},
    {"Graphics", "The headset's picture, upscaling, screen effects and diagnostics.", tab_graphics},
    {"Extract game", "The game's files from your own disc image or Cemu archive.", tab_install},
};
constexpr int kSectionCount = int(sizeof kSections / sizeof kSections[0]);
constexpr int kExtractSection = 5;
struct Ui {
    Screen screen = Screen::Menu;
    int section = 0;        // the settings window's section
    int phonePage = -1;     // a narrow (portrait) window: -1 the section list, else that section on its own
    bool askClose = false;  // the settings closed with unsaved changes: ask what to do with them
    int described = 0;      // the main menu's item whose line shows under it
    lt::Art art;
};
Ui g_ui;

// "Restore all VR defaults": every setting the screens show back to its default; the ones they do not show (the
// owner's list of 2026-12-08) keep their values, and so does Start in VR
void restore_shown_defaults() {
    const vr::Config keep = S.config;
    S.config = vr::Config{};
    vr::Config& c = S.config;
    c.enabled = keep.enabled;
    c.heightOffset = keep.heightOffset; c.eyeForward = keep.eyeForward; c.maxHeadOffset = keep.maxHeadOffset;
    c.shieldFreeRotation = keep.shieldFreeRotation; c.moveDirection = keep.moveDirection;
    c.handsLayer = keep.handsLayer; c.bodyFollowDegrees = keep.bodyFollowDegrees;
    c.telescopeSize = keep.telescopeSize; c.pictoBoxSize = keep.pictoBoxSize;
    c.batonAutoStart = keep.batonAutoStart; c.batonHandReach = keep.batonHandReach;
    c.swingStartSpeed = keep.swingStartSpeed; c.swingEndSpeed = keep.swingEndSpeed; c.swingMinTime = keep.swingMinTime;
    c.swingAcrossDistance = keep.swingAcrossDistance; c.swingDownDistance = keep.swingDownDistance;
    c.swingCooldown = keep.swingCooldown; c.swingFullDegrees = keep.swingFullDegrees;
    c.gripPitchDegrees = keep.gripPitchDegrees; c.swordWristStraight = keep.swordWristStraight;
    c.hammerRollDegrees = keep.hammerRollDegrees; c.hapticStrength = keep.hapticStrength;
    c.trackedSword = keep.trackedSword; c.physicalSword = keep.physicalSword; c.aimLaser = keep.aimLaser;
    c.realArmLength = keep.realArmLength;
    c.bodyStature = keep.bodyStature;  // (measured in the game: not a preference)
    c.headsetOverride = keep.headsetOverride; c.headsetModel = keep.headsetModel;
    S.bindings = vr::Bindings{};
}
void undo_changes() {
    S.config = S.saved; S.bindings = S.savedBindings; S.graphics = S.savedGraphics;
    S.gameExe = S.savedGameExe; S.gameDir = S.savedGameDir;
}
void play(bool vrStart) {
    const std::string exe = find_game(S.gameExe);
    if (exe.empty() || game_running()) return;
    if (!changed() || save()) start_game(exe, S.gameDir, vrStart);
}
// the screens' scale: from the window (a phone's portrait window by its width)
bool narrow_window(ImVec2 win) { return win.x < win.y * 1.05f; }
float screen_scale(ImVec2 win) {
    return narrow_window(win) ? std::clamp(win.x / 560.0f, 0.6f, 4.0f) : std::clamp(std::min(win.x / 1376.0f, win.y / 768.0f), 0.55f, 4.0f);
}
// the title picture over the window, its top left corner kept (the logo is there); without it the plain sea and the
// launcher's own logo plate in the same place. Returns the picture's scale (window pixels per 1376-wide design pixel)
float draw_title(ImDrawList* dl, ImVec2 win, bool soft, float& picHeight) {
    const lt::Art& art = g_ui.art;
    const bool narrow = narrow_window(win);
    const float aspect = art.tex ? float(art.h) / float(art.w) : 768.0f / 1376.0f;
    const float width = narrow ? win.x : std::max(win.x, win.y / aspect);
    const float d = width / 1376.0f;
    picHeight = width * aspect;
    SDL_Texture* t = soft ? art.soft : art.tex;
    if (t) dl->AddImage(lt::tex_id(t), ImVec2(0, 0), ImVec2(width, picHeight));
    else {
        lt::draw_sea(dl, ImVec2(0, 0), ImVec2(width, picHeight));
        if (!soft) {  // the logo plate the picture would carry
            const ImVec2 a(44 * d, 24 * d), b(524 * d, 318 * d);
            lt::draw_plate(dl, a, b, 44 * d, d, lt::Plate::Panel);
            const char* t1 = "VR WAKER";
            const float s1 = 96 * d;
            const ImVec2 z1 = lt::text_size(lt::g_fonts.display, s1, t1);
            lt::text_outlined(dl, lt::g_fonts.display, s1, ImVec2((a.x + b.x - z1.x) / 2, a.y + 40 * d), lt::kSail, t1);
            dl->AddLine(ImVec2(a.x + 80 * d, a.y + 168 * d), ImVec2(b.x - 80 * d, a.y + 168 * d), lt::kGold, 3 * d);
            lt::draw_wheel(dl, ImVec2(a.x + 96 * d, b.y - 20 * d), 70 * d);
            const float s2 = 64 * d;
            const ImVec2 z2 = lt::text_size(lt::g_fonts.display, s2, "HD");
            lt::text_outlined(dl, lt::g_fonts.display, s2, ImVec2(b.x - 60 * d - z2.x, b.y - 40 * d - z2.y), lt::kGold, "HD");
        }
    }
    if (narrow && win.y > picHeight) dl->AddRectFilled(ImVec2(0, picHeight), win, lt::kNavy);
    return d;
}
// a line of small text with a shadow (over the picture)
void note(ImDrawList* dl, ImVec2 p, float size, ImU32 col, const char* text, float wrap = 0) {
    dl->AddText(lt::g_fonts.body, size, ImVec2(p.x + 1, p.y + 2), lt::alpha(lt::kInk, 0.85f), text, nullptr, wrap);
    dl->AddText(lt::g_fonts.body, size, p, col, text, nullptr, wrap);
}

// ---- the main menu: Play in VR (gold), Play flat, Settings, Extract game, a line about the one pointed at
void draw_menu(ImVec2 win) {
    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    float picH = 0;
    const float d = draw_title(bg, win, false, picH);
    const bool narrow = narrow_window(win);
    // the column: under the logo, as wide as it (a narrow window: under the picture, across it)
    float x0, x1, top, u;
    if (narrow) {
        // (as wide as the window, less where the column, its line, the headset checkbox and the credit would not fit)
        u = std::min(win.x / 520.0f, std::max(0.5f, (win.y - picH) / (28 + 78 + 3 * 62 + 3 * 14 + 60 + 48 + 56.0f)));
        x0 = 20 * u, x1 = win.x - 20 * u, top = picH + 28 * u;
    } else {
        x0 = 44 * d, x1 = 524 * d, top = 388 * d;
        const float need = (78 + 3 * 62 + 3 * 14 + 52) * d;  // (the column and its line)
        u = d * std::min(1.0f, std::max(0.6f, (win.y - top - 12 * d) / need));
    }
    const std::string exe = find_game(S.gameExe);
    const bool running = game_running(), canPlay = !running && !exe.empty();
    struct Item { const char* id; const char* label; const char* about; bool primary, enabled; };
    const Item items[] = {
        {"##play", "Play in VR", "Starts the game in your headset. Your settings are saved first.", true, canPlay},
        {"##flat", "Play flat", "Starts the game without VR. Your settings are saved first.", false, canPlay},
        {"##settings", "Settings", "Camera, comfort, controls, graphics and the game's files.", false, true},
        {"##extract", "Extract game", "Extract the game from your own disc image or Cemu archive.", false, true},
    };
    float y = top;
    int pointed = -1;
    for (int i = 0; i < 4; ++i) {
        const Item& it = items[i];
        const float h = (it.primary ? 78 : 62) * u;
        lt::PlateState st;
        const bool pressed = lt::plate_button(it.id, ImVec2(x0, y), ImVec2(x1, y + h), u, it.primary ? lt::Plate::Primary : lt::Plate::Normal,
                                              it.enabled, &st);
        if (st.hovered || st.focused || ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) pointed = i;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (it.primary) {
            lt::draw_wheel(dl, ImVec2(x0 + 18 * u + h * 0.37f, y + h / 2), h * 0.37f);
            const float fs = 36 * u;
            dl->AddText(lt::g_fonts.display, fs, ImVec2(x0 + 30 * u + h * 0.74f, y + (h - fs) / 2 - 2 * u), lt::kNavy, it.label);
            const float cx = x1 - 40 * u, cy = y + h / 2, k = 13 * u;
            dl->AddTriangleFilled(ImVec2(cx - k * 0.8f, cy - k), ImVec2(cx - k * 0.8f, cy + k), ImVec2(cx + k, cy), lt::kNavy);
        } else {
            const float fs = 28 * u;
            lt::text_outlined(dl, lt::g_fonts.display, fs, ImVec2(x0 + 30 * u, y + (h - fs) / 2 - 2 * u),
                              it.enabled ? lt::kSail : lt::alpha(lt::kSail, 0.5f), it.label);
        }
        if (pressed) {
            if (i == 0) play(true);
            else if (i == 1) play(false);
            else {
                g_ui.screen = Screen::Settings;
                g_ui.section = i == 3 ? kExtractSection : g_ui.section;
                g_ui.phonePage = i == 3 ? kExtractSection : -1;
            }
        }
        y += h + 14 * u;
    }
    if (pointed >= 0) g_ui.described = pointed;
    // the line under the column: the item pointed at, else what happened (the game running, a start that failed)
    std::string line = items[g_ui.described].about;
    ImU32 col = lt::kSail;
    if (pointed < 0 && running) line = "The game is running (started from here).";
    else if (pointed < 0 && !g_launch.message.empty()) line = g_launch.message, col = g_launch.error ? lt::kWarn : lt::kSail;
    if (exe.empty() && g_ui.described < 2) line = "The game program was not found: choose it in Settings > General.", col = lt::kWarn;
    const float lineWrap = x1 - x0 + (narrow ? 0 : 120 * u);
    note(ImGui::GetWindowDrawList(), ImVec2(x0 + 4 * u, y + 4 * u), 19 * u, col, line.c_str(), lineWrap);
    // the VR mode's credit (LICENSE-VR.md: GPL-3.0 section 7(b), shown where players see it)
    char credit[512];
    std::snprintf(credit, sizeof credit, "%s. VR mode by VR-WakerHD (https://github.com/VR-WakerHD/): GPL-3.0 (LICENSE-VR.md); "
                  "the original port: MPL-2.0.", build::version());
    const float cs = std::max(11.0f, 13 * u);
    const float wrap = narrow ? win.x - 40 * u : 0;
    const ImVec2 cz = lt::g_fonts.body->CalcTextSizeA(cs, FLT_MAX, wrap, credit);
    note(ImGui::GetWindowDrawList(), ImVec2(narrow ? 20 * u : win.x - cz.x - 18 * u, win.y - cz.y - 10 * u), cs,
         lt::alpha(lt::kSail, 0.9f), credit, wrap);
    // (2026-12-08) Show Launcher in Headset (launcher_xr.h): bottom right, just above the credit, small, on a dark backing.
    // Greyed out on Quest and the Steam Frame (the launcher is already a panel in the headset there: nothing of it is
    // built in, so nothing there draws differently)
    {
        ImGui::PushFont(lt::g_fonts.body, std::max(12.0f, 15 * u));
        // (its state in brackets beside it, "(Shown in the headset)" and the like, taken out 2026-12-17, the owner: "it adds no
        // value". Why it is not shown goes to the launcher's error output: launcher headset: ...)
        const char* label = "Show Launcher in Headset";
        const ImGuiStyle& style = ImGui::GetStyle();
        const float boxW = ImGui::GetFrameHeight() + style.ItemInnerSpacing.x + ImGui::CalcTextSize(label).x;
        const float h = ImGui::GetFrameHeight();
        const float x = win.x - 18 * u - boxW, yb = win.y - cz.y - 18 * u - h;
        // (2026-12-08) Reset Settings (named Reset ini until 2026-12-10): just above the checkbox, small. A first click asks again on the button itself ("Click
        // again to reset", 4 s); the second sets settings.ini and vr-launcher.ini aside (renamed with the time) and starts
        // from this build's defaults, as the old start-up prompt's Start fresh did. Not while a game it started runs
        {
            static uint64_t armedAt = 0, doneAt = 0;
            static std::string doneText;
            const uint64_t nowMs = SDL_GetTicks();
            const bool armed = armedAt && nowMs - armedAt < 4000;
            if (!armed) armedAt = 0;
            const char* label2 = armed ? "Click again to reset" : "Reset Settings";
            const float bw = ImGui::CalcTextSize(label2).x + ImGui::GetStyle().FramePadding.x * 2;
            const float bx = win.x - 18 * u - bw, by = yb - h - 16 * u;
            ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(bx - 8 * u, by - 5 * u), ImVec2(bx + bw + 8 * u, by + h + 5 * u),
                                                      lt::alpha(lt::kNavy, 0.85f), 10 * u);
            ImGui::SetCursorScreenPos(ImVec2(bx, by));
            ImGui::BeginDisabled(game_running());
            if (armed) ImGui::PushStyleColor(ImGuiCol_Button, lt::v4(lt::alpha(lt::kWarn, 0.55f)));
            if (ImGui::Button(label2)) {
                if (!armed) armedAt = nowMs;
                else {
                    armedAt = 0;
                    std::string backup;
                    doneText = fresh_settings(backup) ? "Settings reset (old files kept beside them)" : S.error;
                    doneAt = nowMs;
                }
            }
            if (armed) ImGui::PopStyleColor();
            ImGui::EndDisabled();
            if (doneAt && nowMs - doneAt < 5000 && !doneText.empty()) {
                const ImVec2 z = ImGui::CalcTextSize(doneText.c_str());
                ImGui::GetWindowDrawList()->AddText(ImVec2(bx - 16 * u - z.x, by + (h - z.y) / 2), lt::kSail, doneText.c_str());
            }
        }
        ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(x - 8 * u, yb - 5 * u), ImVec2(x + boxW + 8 * u, yb + h + 5 * u),
                                                  lt::alpha(lt::kNavy, 0.85f), 10 * u);
        ImGui::SetCursorScreenPos(ImVec2(x, yb));
        ImGui::BeginDisabled(!headset_panel::kSupported);
        if (ImGui::Checkbox(label, &g_showInHeadset)) save_show_in_headset();
        ImGui::EndDisabled();
        ImGui::PopFont();
    }
}

// ---- the settings window
void close_settings() {
    if (changed()) g_ui.askClose = true;
    else g_ui.screen = Screen::Menu;
}
// the chosen section's settings, scrolling (a drag on empty space scrolls too: a headset's pointer has no wheel)
void section_body(int section, ImVec2 pos, ImVec2 size, float k) {
    ImGui::SetCursorScreenPos(pos);
    ImGui::BeginChild("section", size, ImGuiChildFlags_None, ImGuiWindowFlags_AlwaysVerticalScrollbar | ImGuiWindowFlags_NoBackground);
    ImGui::PushItemWidth(-std::min(420.0f * k, size.x * 0.45f));
    kSections[section].draw();
    ImGui::PopItemWidth();
    ImGui::Dummy(ImVec2(0, 12 * k));
    const ImGuiIO& io = ImGui::GetIO();
    static bool dragging = false;
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        dragging = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) && !ImGui::IsAnyItemHovered();
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) dragging = false;
    if (dragging && !ImGui::IsAnyItemActive() && io.MouseDelta.y != 0)
        ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() - io.MouseDelta.y, 0.0f, ImGui::GetScrollMaxY()));
    ImGui::EndChild();
}
// Play in VR and Save, and what is saved or not
void settings_footer(ImDrawList* dl, float x0, float x1, float y, float k, bool narrow) {
    const std::string exe = find_game(S.gameExe);
    const bool running = game_running();
    const float h = 62 * k;
    const float playW = narrow ? (x1 - x0) * 0.58f : 300 * k, saveW = narrow ? (x1 - x0) - playW - 16 * k : 182 * k;
    if (lt::plate_button("##setplay", ImVec2(x0, y), ImVec2(x0 + playW, y + h), k, lt::Plate::Primary, !running && !exe.empty())) play(true);
    {
        ImDrawList* w = ImGui::GetWindowDrawList();
        lt::draw_wheel(w, ImVec2(x0 + 14 * k + h * 0.34f, y + h / 2), h * 0.34f);
        const float fs = 28 * k;
        w->AddText(lt::g_fonts.display, fs, ImVec2(x0 + 26 * k + h * 0.68f, y + (h - fs) / 2 - 2 * k), lt::kNavy, "Play in VR");
    }
    const float sx = x0 + playW + 18 * k;
    const bool canSave = changed() && !running;
    if (lt::plate_button("##save", ImVec2(sx, y + 4 * k), ImVec2(sx + saveW, y + h - 4 * k), k, lt::Plate::Normal, canSave)) save();
    {
        const float fs = 26 * k;
        const ImVec2 z = lt::text_size(lt::g_fonts.display, fs, "Save");
        lt::text_outlined(ImGui::GetWindowDrawList(), lt::g_fonts.display, fs, ImVec2(sx + (saveW - z.x) / 2, y + (h - fs) / 2 - 2 * k),
                          canSave ? lt::kSail : lt::alpha(lt::kSail, 0.5f), "Save");
    }
    // what Save does now, and what went wrong
    std::string status;
    ImU32 col = lt::kMuted;
    if (running) status = "The game is running: save after it ends (it rewrites the settings file itself).";
    else if (changed()) status = "Unsaved changes. The game reads them at its next start.", col = lt::kGold;
    else status = S.status.empty() ? "All changes saved." : S.status;
    if (!S.error.empty()) status = S.error, col = lt::kWarn;
    const float tx = narrow ? x0 : sx + saveW + 24 * k, ty = narrow ? y + h + 14 * k : y + 8 * k;
    const float wrap = std::max(120 * k, x1 - tx);
    dl->AddText(lt::g_fonts.body, 17 * k, ImVec2(tx, ty), col, status.c_str(), nullptr, wrap);
    if (!S.problems.empty()) {
        std::string p = "Unusable values in the settings file kept at their defaults: ";
        for (size_t i = 0; i < S.problems.size(); ++i) p += (i ? ", " : "") + S.problems[i];
        dl->AddText(lt::g_fonts.body, 15 * k, ImVec2(tx, ty + 24 * k), lt::kWarn, p.c_str(), nullptr, wrap);
    }
}
// a section in the list on the left (the chosen one gold)
bool section_entry(int i, ImVec2 a, ImVec2 b, float k, bool chosen) {
    if (chosen) {
        const bool pressed = lt::plate_button(kSections[i].name, a, b, k, lt::Plate::Primary);
        const float fs = 24 * k;
        ImGui::GetWindowDrawList()->AddText(lt::g_fonts.display, fs, ImVec2(a.x + 22 * k, a.y + (b.y - a.y - fs) / 2 - 2 * k), lt::kNavy,
                                            kSections[i].name);
        return pressed;
    }
    ImGui::SetCursorScreenPos(a);
    const bool pressed = ImGui::InvisibleButton(kSections[i].name, ImVec2(b.x - a.x, b.y - a.y));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (ImGui::IsItemHovered()) dl->AddRectFilled(a, b, lt::alpha(lt::kNavyHi, 0.55f), 18 * k);
    if (ImGui::IsItemFocused() && GImGui->NavCursorVisible) dl->AddRect(a, b, lt::kLagoon, 18 * k, 3 * k);
    const float fs = 24 * k;
    lt::text_outlined(dl, lt::g_fonts.display, fs, ImVec2(a.x + 22 * k, a.y + (b.y - a.y - fs) / 2 - 2 * k), lt::kSail, kSections[i].name,
                      false);
    return pressed;
}
void draw_settings(ImVec2 win) {
    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    float picH = 0;
    draw_title(bg, win, true, picH);
    if (!g_ui.art.soft) bg->AddRectFilled(ImVec2(0, 0), win, lt::alpha(lt::kInk, 0.25f));
    bg->AddRectFilled(ImVec2(0, 0), win, lt::alpha(lt::kInk, 0.45f));
    const bool narrow = narrow_window(win);
    const float k = screen_scale(win);
    // the window: one large plate
    const float mx = narrow ? 10 * k : std::max(16 * k, win.x * 0.045f), my = narrow ? 10 * k : std::max(16 * k, win.y * 0.06f);
    ImVec2 P0(mx, my), P1(win.x - mx, win.y - my);
    if (!narrow && P1.x - P0.x > 1600 * k) {
        const float cx = win.x / 2;
        P0.x = cx - 800 * k, P1.x = cx + 800 * k;
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    lt::draw_plate(dl, P0, P1, 30 * k, k, lt::Plate::Panel, {}, 0.96f);
    const char* backHint =
#ifdef __ANDROID__
        "Back";
#else
        "Esc";
#endif
    auto close_x = [&](ImVec2 c) {
        if (lt::close_button("##close", c, 26 * k, k)) {
            if (narrow && g_ui.phonePage >= 0) g_ui.phonePage = -1;
            else close_settings();
        }
        const ImVec2 z = lt::text_size(lt::g_fonts.body, 16 * k, backHint);
        dl->AddText(lt::g_fonts.body, 16 * k, ImVec2(c.x - 40 * k - z.x, c.y - z.y / 2), lt::kMuted, backHint);
    };
    const float footerH = narrow ? 130 * k : 92 * k;
    if (!narrow) {
        // the sections, on the left
        const float sx0 = P0.x + 28 * k, sx1 = P0.x + 28 * k + 300 * k;
        lt::text_outlined(dl, lt::g_fonts.display, 40 * k, ImVec2(sx0 + 4 * k, P0.y + 28 * k), lt::kSail, "Settings");
        float y = P0.y + 100 * k;
        for (int i = 0; i < kSectionCount; ++i) {
            if (section_entry(i, ImVec2(sx0, y), ImVec2(sx1, y + 56 * k), k, i == g_ui.section)) g_ui.section = i;
            y += 68 * k;
        }
        ImGui::SetCursorScreenPos(ImVec2(sx0 + 8 * k, P1.y - 60 * k));
        ImGui::PushStyleColor(ImGuiCol_Text, lt::v4(lt::kMuted));
        if (ImGui::Selectable("Restore all VR defaults...", false, 0, ImVec2(sx1 - sx0 - 16 * k, 0)))
            ImGui::OpenPopup("Restore all VR defaults?");
        ImGui::PopStyleColor();
        dl->AddLine(ImVec2(sx1 + 28 * k, P0.y + 40 * k), ImVec2(sx1 + 28 * k, P1.y - 40 * k), lt::kNavyHi, 3 * k);
        // the chosen section, on the right
        const float rx0 = sx1 + 64 * k, rx1 = P1.x - 44 * k;
        const Section& sec = kSections[g_ui.section];
        lt::text_outlined(dl, lt::g_fonts.display, 34 * k, ImVec2(rx0, P0.y + 30 * k), lt::kSail, sec.name);
        dl->AddText(lt::g_fonts.body, 18 * k, ImVec2(rx0, P0.y + 80 * k), lt::kMuted, sec.about);
        close_x(ImVec2(P1.x - 50 * k, P0.y + 50 * k));
        const float bodyTop = P0.y + 118 * k, footerTop = P1.y - footerH;
        section_body(g_ui.section, ImVec2(rx0, bodyTop), ImVec2(rx1 - rx0 + 12 * k, footerTop - bodyTop - 10 * k), k);
        settings_footer(dl, rx0, rx1, footerTop + 6 * k, k, false);
    } else {
        // a portrait window: the list of sections, then a section on its own
        const float x0 = P0.x + 20 * k, x1 = P1.x - 20 * k;
        const int page = g_ui.phonePage;
        const char* title = page < 0 ? "Settings" : kSections[page].name;
        lt::text_outlined(dl, lt::g_fonts.display, 34 * k, ImVec2(x0, P0.y + 28 * k), lt::kSail, title);
        close_x(ImVec2(P1.x - 46 * k, P0.y + 50 * k));
        const float footerTop = P1.y - footerH;
        if (page < 0) {
            float y = P0.y + 100 * k;
            for (int i = 0; i < kSectionCount; ++i) {
                const ImVec2 a(x0, y), b(x1, y + 66 * k);
                if (lt::plate_button(kSections[i].name, a, b, k, lt::Plate::Normal)) g_ui.phonePage = g_ui.section = i;
                lt::text_outlined(dl, lt::g_fonts.display, 26 * k, ImVec2(a.x + 24 * k, a.y + 18 * k), lt::kSail, kSections[i].name);
                y += 80 * k;
            }
            ImGui::SetCursorScreenPos(ImVec2(x0 + 8 * k, y + 6 * k));
            ImGui::PushStyleColor(ImGuiCol_Text, lt::v4(lt::kMuted));
            if (ImGui::Selectable("Restore all VR defaults...", false, 0, ImVec2(x1 - x0 - 16 * k, 0)))
                ImGui::OpenPopup("Restore all VR defaults?");
            ImGui::PopStyleColor();
        } else {
            dl->AddText(lt::g_fonts.body, 18 * k, ImVec2(x0, P0.y + 78 * k), lt::kMuted, kSections[page].about, nullptr, x1 - x0);
            const float bodyTop = P0.y + 128 * k;
            section_body(page, ImVec2(x0, bodyTop), ImVec2(x1 - x0, footerTop - bodyTop - 10 * k), k);
        }
        settings_footer(dl, x0, x1, footerTop + 6 * k, k, true);
    }
    // the window's own question: Restore all (asked here, where it is opened)
    if (ImGui::BeginPopupModal("Restore all VR defaults?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("Every setting shown here goes back to its default, with the button bindings\n"
                               "(saved when you click Save). The game's other settings are not changed.");
        if (ImGui::Button("Restore")) { restore_shown_defaults(); ImGui::CloseCurrentPopup(); }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}
// Esc, Android's back button and a controller's B: one step back (a section on its own to the list, the settings
// to the main menu); not while a question is open or a text is typed
void handle_back() {
    if (ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) || ImGui::GetIO().WantTextInput) return;
    const bool back = ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_AppBack, false) ||
                      (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) && !ImGui::IsAnyItemActive());
    if (!back || g_ui.screen != Screen::Settings) return;
    if (narrow_window(ImGui::GetIO().DisplaySize) && g_ui.phonePage >= 0) g_ui.phonePage = -1;
    else close_settings();
}

int main(int argc, char** argv) {
#if defined(__linux__) && !defined(__ANDROID__)
    // the file picker's GTK helper (linux_file_picker.h): this program started again by the Extract game tab's picker
    if (argc > 1 && !std::strcmp(argv[1], "--pick-file-gtk")) return linux_picker::gtk_helper_main(argc, argv);
#endif
    bool checkMode = false, probe = false, dlss = false, saveToo = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--check")) checkMode = true;
        else if (!std::strcmp(argv[i], "--probe")) probe = true;
        else if (!std::strcmp(argv[i], "--dlss")) dlss = true;
        else if (!std::strcmp(argv[i], "--check-save")) saveToo = true;
        else if (!std::strcmp(argv[i], "--start-fresh")) g_checkAnswer = 1;
        else if (!std::strcmp(argv[i], "--keep-settings")) g_checkAnswer = 2;
        else if (!std::strcmp(argv[i], "--game") && i + 1 < argc) g_argGame = argv[++i];
        else if (!std::strcmp(argv[i], "--save") && i + 1 < argc) g_argSave = argv[++i];
    }
    if (checkMode) return check(probe, dlss, saveToo);
#ifdef __ANDROID__
    // the game's settings folder on Android (runtime/src/main.cpp does the same at its start): host::config_dir() is
    // $XDG_CONFIG_HOME/wwhd, in the app's external files folder
    if (const char* dir = SDL_GetAndroidExternalStoragePath()) {
        if (chdir(dir) != 0) std::fprintf(stderr, "cannot enter %s\n", dir);
        setenv("XDG_CONFIG_HOME", (std::string(dir) + "/config").c_str(), 1);
    }
#endif
    SDL_SetHint(SDL_HINT_APP_NAME, "Wind Waker HD VR");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");  // (Android's back button: one step back, as Esc)
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Wind Waker HD VR", SDL_GetError(), nullptr);
        return 1;
    }
    // the title picture's shape (16:9), up to 1376 wide and within the screen
    int winW = 1376, winH = 768;
    {
        SDL_Rect usable{};
        if (SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable) && usable.w > 0 && usable.h > 0) {
            winW = std::min(winW, int(usable.w * 0.9f));
            winH = std::min(winW * 768 / 1376, int(usable.h * 0.9f));
            winW = std::min(winW, winH * 1376 / 768);
        }
    }
    if (const char* e = SDL_getenv("WWHD_LAUNCHER_SIZE")) std::sscanf(e, "%dx%d", &winW, &winH);  // (test aid: e.g. 430x900)
    SDL_Window* window = SDL_CreateWindow("Wind Waker HD - VR launcher", winW, winH, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window) SDL_SetWindowMinimumSize(window, 640, 400);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, nullptr) : nullptr;
    if (!renderer) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Wind Waker HD VR", SDL_GetError(), nullptr);
        return 1;
    }
    SDL_SetRenderVSync(renderer, 1);
    g_window = window;  // (the Extract Game tab's file and folder pickers belong to it)
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;  // Tab and the arrow keys move between controls
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;   // a controller too
    // (2026-12-08, the launcher's look: launcher_theme.h) its own fonts and colours; sizes follow the window each frame
    lt::load_fonts();
    lt::apply_style(1.0f);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);
    load();
    // the title picture: the launcher's own copy (launcher_art.h, compiled in with the fonts; nothing read from outside)
    if (!launcher_art::kHasTitle ||
        !lt::load_art(renderer, g_ui.art, launcher_art::kTitlePng, sizeof launcher_art::kTitlePng, "built in"))
        std::fprintf(stderr, "launcher: no title picture built in; the plain sea\n");
    // test aids (captures, docs/VR_LAUNCHER.md "Extract Game"): WWHD_LAUNCHER_TAB=install opens on that tab;
    // WWHD_LAUNCHER_SOURCE / WWHD_LAUNCHER_DEST preset its file and folder (WWHD_LAUNCHER_EXTRACT=1 then extracts once
    // it is ready); WWHD_LAUNCHER_SHOT=file.bmp saves the window once the tab has nothing running (then 30 more frames)
    // and quits. With WWHD_USER_DIR for a separate settings folder
    const char* testTab = SDL_getenv("WWHD_LAUNCHER_TAB");
    const char* testShot = SDL_getenv("WWHD_LAUNCHER_SHOT");
    bool testExtract = false;
    if (const char* e = SDL_getenv("WWHD_LAUNCHER_DEST")) I.dest = e;
    if (const char* e = SDL_getenv("WWHD_LAUNCHER_SOURCE")) {
        I.source = e;
        detect();
        testExtract = SDL_getenv("WWHD_LAUNCHER_EXTRACT") != nullptr;
    }
    int testFrames = 0;

    bool quit = false, confirmQuit = false;
    // (docs/VR_LAUNCHER.md, "Settings from an older build") asked once when the launcher opens
    // (2026-12-08, the owner: "the prompt to reset settings doesn't look good anymore, so lets just make a small Reset ini
    // button") the old build's settings are no longer asked about at the start: the main menu's Reset Settings button
    // starts fresh when wanted (the same fresh_settings: both files set aside with the time, not deleted)
    bool askOldSettings = false;
    (void)old_settings;
    const std::string oldBuild = settings_build();
    while (!quit) {
        // (2026-12-20, GitHub issue #5, a Steam Frame player's log: this launcher at 40-68 % of a core for the whole
        // session beside the game, its window drawn every frame behind the game's) while a game it started runs, it
        // sleeps until an event comes or 250 ms pass (the game's end shown within a quarter second); the event is left
        // in the queue for the loop below. Its window and the headset panel (off while a game runs) unchanged
        if (game_running()) SDL_WaitEventTimeout(nullptr, 250);
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            ImGui_ImplSDL3_ProcessEvent(&e);
#ifndef __ANDROID__
            if (e.type == SDL_EVENT_DROP_FILE) install_dropped(e.drop.data, ImGui::GetFrameCount());  // (Extract game)
#endif
            if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                if (changed()) confirmQuit = true;
                else quit = true;
            }
        }
        apply_detected_refresh();
        // (Show Launcher in Headset) the panel on while the checkbox is set and no game (nor a headset check) runs; its
        // controller is the mouse while it points at the panel
        {
            headset_panel::Panel& hp = headset_panel::panel();
            const bool want = headset_panel::kSupported && g_showInHeadset && !game_running() && !g_probe.running.load();
            if (want && !hp.running()) hp.start();
            else if (!want && hp.running()) hp.stop();
            static bool downWas = false, backHeld = false;
            ImGuiIO& io = ImGui::GetIO();
            if (backHeld) { io.AddKeyEvent(ImGuiKey_Escape, false); backHeld = false; }
            if (hp.running()) {
                const headset_panel::Pointer pt = hp.take_pointer();
                if (pt.over) io.AddMousePosEvent(pt.u * io.DisplaySize.x, pt.v * io.DisplaySize.y);
                if (pt.down != downWas && (pt.over || !pt.down)) { io.AddMouseButtonEvent(0, pt.down); downWas = pt.down; }
                if (pt.scroll != 0) io.AddMouseWheelEvent(0, pt.scroll);
                if (pt.back) { io.AddKeyEvent(ImGuiKey_Escape, true); backHeld = true; }
                io.MouseDrawCursor = pt.over;  // (the cursor drawn into the picture the panel shows)
            } else {
                io.MouseDrawCursor = false;
                downWas = false;
            }
        }
        // the screens' scale from the window (last frame's size: fonts are sized before the frame starts)
        {
            const ImVec2 ds = ImGui::GetIO().DisplaySize;
            g_k = ds.x > 0 && ds.y > 0 ? screen_scale(ds) : 1.0f;
            lt::apply_style(g_k);
            ImGui::GetStyle().FontSizeBase = 19.0f * g_k;
            ImGui::GetStyle().FontScaleDpi = 1.0f;
        }
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("launcher", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                              ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoBringToFrontOnFocus);
        // (test aid) WWHD_LAUNCHER_TAB=install opens Extract game; =settings<n> the settings at section n (0 General)
        if (testTab && ImGui::GetFrameCount() < 3) {
            if (!std::strcmp(testTab, "install")) {
                g_ui.screen = Screen::Settings;
                g_ui.section = g_ui.phonePage = kExtractSection;
            } else if (!std::strncmp(testTab, "settings", 8)) {
                g_ui.screen = Screen::Settings;
                g_ui.section = std::clamp(std::atoi(testTab + 8), 0, kSectionCount - 1);
                g_ui.phonePage = testTab[8] ? g_ui.section : -1;
            }
        }
        if (testExtract && I.step == Install::Step::Ready) { testExtract = false; start_extract(); }
        if (g_ui.screen == Screen::Menu) draw_menu(vp->WorkSize);
        else draw_settings(vp->WorkSize);
        handle_back();
        ImGui::End();

        if (askOldSettings) { ImGui::OpenPopup("Settings from an older build"); askOldSettings = false; }
        if (ImGui::BeginPopupModal("Settings from an older build", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Your settings were last saved by %s; this is %s.",
                        oldBuild.empty() ? "an older build" : oldBuild.c_str(), build::version());
            ImGui::TextUnformatted("Settings saved by an older build keep that build's defaults, so changes to the\n"
                                   "defaults since then (fixes, new options) do not reach you, and the launcher may\n"
                                   "still start an older game program it remembers.\n\n"
                                   "Start fresh with this build's defaults? This clears settings.ini and\n"
                                   "vr-launcher.ini (the remembered game program). Your game folder stays set. The\n"
                                   "files are not deleted: each is kept next to the new one as\n"
                                   "<name>.bak-<date>-<time>.");
            if (ImGui::Button("Start fresh (recommended)")) {
                std::string backup;
                fresh_settings(backup);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Keep my settings")) {
                keep_old_settings();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        if (g_ui.askClose) { ImGui::OpenPopup("Save your changes?"); g_ui.askClose = false; }
        if (ImGui::BeginPopupModal("Save your changes?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("You changed settings without saving them.");
            if (ImGui::Button("Save")) { if (save()) g_ui.screen = Screen::Menu; ImGui::CloseCurrentPopup(); }
            ImGui::SameLine();
            if (ImGui::Button("Discard")) { undo_changes(); g_ui.screen = Screen::Menu; ImGui::CloseCurrentPopup(); }
            ImGui::SameLine();
            if (ImGui::Button("Keep editing")) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        if (confirmQuit) { ImGui::OpenPopup("Unsaved changes"); confirmQuit = false; }
        if (ImGui::BeginPopupModal("Unsaved changes", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("Save the changes before closing?");
            if (ImGui::Button("Save")) { if (save()) quit = true; ImGui::CloseCurrentPopup(); }
            ImGui::SameLine();
            if (ImGui::Button("Discard")) quit = true;
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        ImGui::Render();
        // the backend scales clip rects, not vertices: draw in window coordinates on a high-density (scaled) display
        const ImGuiIO& io = ImGui::GetIO();
        SDL_SetRenderScale(renderer, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
        SDL_SetRenderDrawColor(renderer, 6, 18, 31, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        // (Show Launcher in Headset) this frame's picture to the panel (read back from the renderer, as RGBA)
        if (headset_panel::panel().running()) {
            if (SDL_Surface* shot = SDL_RenderReadPixels(renderer, nullptr)) {
                if (SDL_Surface* rgba = SDL_ConvertSurface(shot, SDL_PIXELFORMAT_RGBA32)) {
                    if (rgba->pitch == rgba->w * 4) headset_panel::panel().submit(rgba->pixels, rgba->w, rgba->h);
                    SDL_DestroySurface(rgba);
                }
                SDL_DestroySurface(shot);
            }
        }
        if (testShot && !I.runner.running() && !testExtract && ++testFrames > 30) {
            if (SDL_Surface* shot = SDL_RenderReadPixels(renderer, nullptr)) {
                SDL_SaveBMP(shot, testShot);
                SDL_DestroySurface(shot);
            }
            quit = true;
        }
        SDL_RenderPresent(renderer);
    }
    headset_panel::panel().stop();
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    // a game started from here keeps running (its own process)
    if (g_launch.process) SDL_DestroyProcess(g_launch.process);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
