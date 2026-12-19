// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// "Show Launcher in Headset" (docs/VR_LAUNCHER.md; the owner's ask of 2026-12-08: "draw it on a quad and just project it
// with controller inputs"). While it is on and no game runs, the launcher opens its own OpenXR session and shows its
// window's picture on one flat panel (a quad layer) in front of you; a controller points at it as a mouse (the trigger
// clicks, the thumbstick scrolls, B is Esc, a thumbstick click puts the panel in front of you again). It never draws
// in 3D. The picture goes to the headset through Vulkan (XR_KHR_vulkan_enable2: Windows and Linux alike, Wayland too),
// copied from the launcher's own frame. When a game starts, the session ends first (start_game: stop()), so the headset
// is the game's alone; it opens again once the game has closed.
//
// Desktop builds only (Windows, Linux x86-64): on Quest and the Steam Frame the launcher is already a panel in the
// headset, and this file is not compiled there (kHeadsetPanelSupported false: the checkbox greyed out).
#pragma once

#if !defined(__ANDROID__) && !defined(WWHD_STEAM_FRAME_NATIVE) && !defined(__aarch64__)
#define WWHD_LAUNCHER_HEADSET_PANEL 1
#endif

#ifdef WWHD_LAUNCHER_HEADSET_PANEL
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#endif

#include <chrono>
#include <cstdio>
#include <string>

namespace headset_panel {

#ifdef WWHD_LAUNCHER_HEADSET_PANEL
constexpr bool kSupported = true;

// what the controller did on the panel since the last read (the main thread feeds it to ImGui as the mouse)
struct Pointer {
    bool over = false;     // the ray meets the panel
    float u = 0, v = 0;    // where on it, 0..1 from its top left
    bool down = false;     // the trigger held
    float scroll = 0;      // thumbstick up (+) / down (-) since the last read
    bool back = false;     // B pressed since the last read
};

namespace detail {
struct V3 { float x = 0, y = 0, z = 0; };
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
inline float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 rotate(const XrQuaternionf& q, V3 v) {  // q * v * q^-1
    const V3 u{q.x, q.y, q.z};
    const float s = q.w;
    const V3 c{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    const V3 cc{u.y * c.z - u.z * c.y, u.z * c.x - u.x * c.z, u.x * c.y - u.y * c.x};
    return v + c * (2 * s) + cc * 2;
}
inline XrQuaternionf conj(const XrQuaternionf& q) { return {-q.x, -q.y, -q.z, q.w}; }
inline V3 v3(const XrVector3f& p) { return {p.x, p.y, p.z}; }
}  // namespace detail

class Panel {
public:
    ~Panel() { stop(); }
    bool running() const { return thread_.joinable(); }
    // start the session thread (nothing while it runs); the window's picture follows with submit()
    void start() {
        if (thread_.joinable()) return;
        quit_ = false;
        set_status("Starting the headset...");
        thread_ = std::thread([this] { run(); });
    }
    // end the session and let go of the headset (waits for it: before a game starts, the headset must be free)
    void stop() {
        if (!thread_.joinable()) return;
        quit_ = true;
        thread_.join();
        set_status("");
    }
    // the launcher's frame (RGBA8, w x h): the panel shows it from its next frame
    void submit(const void* rgba, int w, int h) {
        if (!running() || w <= 0 || h <= 0) return;
        std::lock_guard<std::mutex> lock(frameMutex_);
        frame_.assign(static_cast<const uint8_t*>(rgba), static_cast<const uint8_t*>(rgba) + size_t(w) * h * 4);
        frameW_ = w, frameH_ = h;
        ++frameGen_;
    }
    Pointer take_pointer() {
        std::lock_guard<std::mutex> lock(pointerMutex_);
        Pointer p = pointer_;
        pointer_.scroll = 0;
        pointer_.back = false;
        return p;
    }
    std::string status() const {
        std::lock_guard<std::mutex> lock(statusMutex_);
        return status_;
    }
    bool showing() const { return showing_.load(); }

private:
    void set_status(const std::string& s) {
        std::lock_guard<std::mutex> lock(statusMutex_);
        status_ = s;
    }
    // ---- the session thread: instance, Vulkan device, session, swapchain, actions; then frames until quit_
    void run() {
        Session s;
        if (!s.open(*this)) {
            s.close();
            // (the message stays; tried again when the checkbox is set again or a game has closed)
            while (!quit_) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            return;
        }
        while (!quit_ && s.frame(*this)) {}
        s.close();
        showing_ = false;
    }

    struct Session;
    friend struct Session;

    std::thread thread_;
    std::atomic<bool> quit_{false}, showing_{false};
    mutable std::mutex frameMutex_, pointerMutex_, statusMutex_;
    std::vector<uint8_t> frame_;
    int frameW_ = 0, frameH_ = 0;
    uint64_t frameGen_ = 0;
    Pointer pointer_;
    std::string status_;

    // ---------------------------------------------------------------------------------------------
    struct Session {
        // loaders
        void* xrLib = nullptr;
        void* vkLib = nullptr;
        PFN_xrGetInstanceProcAddr gipa = nullptr;
        PFN_vkGetInstanceProcAddr vkGipa = nullptr;
        // OpenXR
        XrInstance instance = XR_NULL_HANDLE;
        XrSystemId system = XR_NULL_SYSTEM_ID;
        XrSession session = XR_NULL_HANDLE;
        XrSpace local = XR_NULL_HANDLE, view = XR_NULL_HANDLE, aim[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
        XrActionSet set = XR_NULL_HANDLE;
        XrAction aimAction = XR_NULL_HANDLE, selectAction = XR_NULL_HANDLE, scrollAction = XR_NULL_HANDLE,
                 backAction = XR_NULL_HANDLE, recentreAction = XR_NULL_HANDLE;
        XrPath hands[2] = {XR_NULL_PATH, XR_NULL_PATH};
        XrSwapchain swapchain = XR_NULL_HANDLE;
        int64_t format = 0;
        bool bgra = false;
        int swapW = 0, swapH = 0;
        std::vector<VkImage> images;
        bool released = false;   // an image released at least once (the quad can be shown)
        bool running = false;    // between xrBeginSession and xrEndSession
        bool placed = false;
        XrPosef quadPose{{0, 0, 0, 1}, {0, 0, -1.4f}};
        float quadW = 1.6f, quadH = 0.9f;
        uint64_t shownGen = 0;
        int pointerHand = 1;
        bool selectWas[2] = {false, false}, backWas = false, recentreWas = false;
        // Vulkan
        VkInstance vki = VK_NULL_HANDLE;
        VkPhysicalDevice phys = VK_NULL_HANDLE;
        VkDevice dev = VK_NULL_HANDLE;
        VkQueue queue = VK_NULL_HANDLE;
        uint32_t family = 0;
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceMemory stagingMem = VK_NULL_HANDLE;
        VkDeviceSize stagingSize = 0;
        void* stagingMap = nullptr;
#define WWHD_VK_FN(name) PFN_##name name = nullptr;
        WWHD_VK_FN(vkGetDeviceProcAddr) WWHD_VK_FN(vkDestroyInstance) WWHD_VK_FN(vkGetPhysicalDeviceQueueFamilyProperties)
        WWHD_VK_FN(vkGetPhysicalDeviceMemoryProperties) WWHD_VK_FN(vkGetDeviceQueue) WWHD_VK_FN(vkDestroyDevice)
        WWHD_VK_FN(vkCreateCommandPool) WWHD_VK_FN(vkDestroyCommandPool) WWHD_VK_FN(vkAllocateCommandBuffers)
        WWHD_VK_FN(vkCreateFence) WWHD_VK_FN(vkDestroyFence) WWHD_VK_FN(vkWaitForFences) WWHD_VK_FN(vkResetFences)
        WWHD_VK_FN(vkCreateBuffer) WWHD_VK_FN(vkDestroyBuffer) WWHD_VK_FN(vkGetBufferMemoryRequirements)
        WWHD_VK_FN(vkAllocateMemory) WWHD_VK_FN(vkFreeMemory) WWHD_VK_FN(vkBindBufferMemory) WWHD_VK_FN(vkMapMemory)
        WWHD_VK_FN(vkUnmapMemory) WWHD_VK_FN(vkBeginCommandBuffer) WWHD_VK_FN(vkEndCommandBuffer)
        WWHD_VK_FN(vkResetCommandBuffer) WWHD_VK_FN(vkCmdPipelineBarrier) WWHD_VK_FN(vkCmdCopyBufferToImage)
        WWHD_VK_FN(vkQueueSubmit) WWHD_VK_FN(vkDeviceWaitIdle)
#undef WWHD_VK_FN

        template <class F>
        bool xr(const char* name, F& f) {
            return gipa && XR_SUCCEEDED(gipa(instance, name, reinterpret_cast<PFN_xrVoidFunction*>(&f))) && f;
        }
        template <class F>
        void xrfn(const char* name, F& f) { xr(name, f); }
        bool fail(Panel& p, const std::string& what) {
            p.set_status("Not shown in the headset: " + what);
            std::fprintf(stderr, "launcher headset: %s\n", what.c_str());
            return false;
        }
        XrPath path(const char* s) {
            PFN_xrStringToPath f = nullptr;
            XrPath out = XR_NULL_PATH;
            if (xr("xrStringToPath", f)) f(instance, s, &out);
            return out;
        }

        bool open(Panel& p) {
            // the loaders
#ifdef _WIN32
            xrLib = LoadLibraryW(L"openxr_loader.dll");
            vkLib = LoadLibraryW(L"vulkan-1.dll");
            if (xrLib) gipa = reinterpret_cast<PFN_xrGetInstanceProcAddr>(GetProcAddress(static_cast<HMODULE>(xrLib), "xrGetInstanceProcAddr"));
            if (vkLib) vkGipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(static_cast<HMODULE>(vkLib), "vkGetInstanceProcAddr"));
#else
            xrLib = dlopen("libopenxr_loader.so.1", RTLD_NOW | RTLD_LOCAL);
            if (!xrLib) xrLib = dlopen("libopenxr_loader.so", RTLD_NOW | RTLD_LOCAL);
            vkLib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
            if (xrLib) gipa = reinterpret_cast<PFN_xrGetInstanceProcAddr>(dlsym(xrLib, "xrGetInstanceProcAddr"));
            if (vkLib) vkGipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(vkLib, "vkGetInstanceProcAddr"));
#endif
            if (!gipa) return fail(p, "the OpenXR loader was not found");
            if (!vkGipa) return fail(p, "Vulkan was not found");
            // the instance, with Vulkan
            PFN_xrCreateInstance createInstance = nullptr;
            gipa(XR_NULL_HANDLE, "xrCreateInstance", reinterpret_cast<PFN_xrVoidFunction*>(&createInstance));
            const char* ext[] = {XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME};
            XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
            std::snprintf(ci.applicationInfo.applicationName, sizeof ci.applicationInfo.applicationName, "WWHD VR launcher");
            ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
            ci.enabledExtensionCount = 1;
            ci.enabledExtensionNames = ext;
            if (!createInstance || XR_FAILED(createInstance(&ci, &instance))) return fail(p, "no OpenXR runtime with Vulkan (start SteamVR or your runtime)");
            PFN_xrGetSystem getSystem = nullptr;
            XrSystemGetInfo sg{XR_TYPE_SYSTEM_GET_INFO};
            sg.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
            if (!xr("xrGetSystem", getSystem) || XR_FAILED(getSystem(instance, &sg, &system))) return fail(p, "no headset found");
            // Vulkan through the runtime (its required instance and device)
            PFN_xrGetVulkanGraphicsRequirements2KHR req = nullptr;
            PFN_xrCreateVulkanInstanceKHR createVkInstance = nullptr;
            PFN_xrGetVulkanGraphicsDevice2KHR getDevice = nullptr;
            PFN_xrCreateVulkanDeviceKHR createVkDevice = nullptr;
            if (!xr("xrGetVulkanGraphicsRequirements2KHR", req) || !xr("xrCreateVulkanInstanceKHR", createVkInstance) ||
                !xr("xrGetVulkanGraphicsDevice2KHR", getDevice) || !xr("xrCreateVulkanDeviceKHR", createVkDevice))
                return fail(p, "the runtime has no Vulkan support");
            XrGraphicsRequirementsVulkan2KHR gr{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
            req(instance, system, &gr);
            VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
            app.pApplicationName = "WWHD VR launcher";
            app.apiVersion = VK_API_VERSION_1_1;
            VkInstanceCreateInfo vci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
            vci.pApplicationInfo = &app;
            XrVulkanInstanceCreateInfoKHR xvi{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
            xvi.systemId = system;
            xvi.pfnGetInstanceProcAddr = vkGipa;
            xvi.vulkanCreateInfo = &vci;
            VkResult vr = VK_SUCCESS;
            if (XR_FAILED(createVkInstance(instance, &xvi, &vki, &vr)) || vr != VK_SUCCESS || !vki) return fail(p, "Vulkan could not start");
#define WWHD_VK_LOAD(name) name = reinterpret_cast<PFN_##name>(vkGipa(vki, #name));
            WWHD_VK_LOAD(vkGetDeviceProcAddr) WWHD_VK_LOAD(vkDestroyInstance) WWHD_VK_LOAD(vkGetPhysicalDeviceQueueFamilyProperties)
            WWHD_VK_LOAD(vkGetPhysicalDeviceMemoryProperties)
            XrVulkanGraphicsDeviceGetInfoKHR gdi{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
            gdi.systemId = system;
            gdi.vulkanInstance = vki;
            if (XR_FAILED(getDevice(instance, &gdi, &phys)) || !phys) return fail(p, "no Vulkan device for the headset");
            uint32_t nf = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(phys, &nf, nullptr);
            std::vector<VkQueueFamilyProperties> fams(nf);
            vkGetPhysicalDeviceQueueFamilyProperties(phys, &nf, fams.data());
            family = UINT32_MAX;
            for (uint32_t i = 0; i < nf; ++i)
                if (fams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { family = i; break; }
            if (family == UINT32_MAX) return fail(p, "no Vulkan graphics queue");
            const float prio = 1.0f;
            VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            qi.queueFamilyIndex = family;
            qi.queueCount = 1;
            qi.pQueuePriorities = &prio;
            VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
            dci.queueCreateInfoCount = 1;
            dci.pQueueCreateInfos = &qi;
            XrVulkanDeviceCreateInfoKHR xdi{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
            xdi.systemId = system;
            xdi.pfnGetInstanceProcAddr = vkGipa;
            xdi.vulkanPhysicalDevice = phys;
            xdi.vulkanCreateInfo = &dci;
            if (XR_FAILED(createVkDevice(instance, &xdi, &dev, &vr)) || vr != VK_SUCCESS || !dev) return fail(p, "the Vulkan device could not start");
#define WWHD_VKD_LOAD(name) name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(dev, #name));
            WWHD_VKD_LOAD(vkGetDeviceQueue) WWHD_VKD_LOAD(vkDestroyDevice) WWHD_VKD_LOAD(vkCreateCommandPool)
            WWHD_VKD_LOAD(vkDestroyCommandPool) WWHD_VKD_LOAD(vkAllocateCommandBuffers) WWHD_VKD_LOAD(vkCreateFence)
            WWHD_VKD_LOAD(vkDestroyFence) WWHD_VKD_LOAD(vkWaitForFences) WWHD_VKD_LOAD(vkResetFences)
            WWHD_VKD_LOAD(vkCreateBuffer) WWHD_VKD_LOAD(vkDestroyBuffer) WWHD_VKD_LOAD(vkGetBufferMemoryRequirements)
            WWHD_VKD_LOAD(vkAllocateMemory) WWHD_VKD_LOAD(vkFreeMemory) WWHD_VKD_LOAD(vkBindBufferMemory)
            WWHD_VKD_LOAD(vkMapMemory) WWHD_VKD_LOAD(vkUnmapMemory) WWHD_VKD_LOAD(vkBeginCommandBuffer)
            WWHD_VKD_LOAD(vkEndCommandBuffer) WWHD_VKD_LOAD(vkResetCommandBuffer) WWHD_VKD_LOAD(vkCmdPipelineBarrier)
            WWHD_VKD_LOAD(vkCmdCopyBufferToImage) WWHD_VKD_LOAD(vkQueueSubmit) WWHD_VKD_LOAD(vkDeviceWaitIdle)
#undef WWHD_VKD_LOAD
#undef WWHD_VK_LOAD
            vkGetDeviceQueue(dev, family, 0, &queue);
            VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            pci.queueFamilyIndex = family;
            if (vkCreateCommandPool(dev, &pci, nullptr, &pool) != VK_SUCCESS) return fail(p, "Vulkan: no command pool");
            VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cai.commandPool = pool;
            cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cai.commandBufferCount = 1;
            if (vkAllocateCommandBuffers(dev, &cai, &cmd) != VK_SUCCESS) return fail(p, "Vulkan: no command buffer");
            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (vkCreateFence(dev, &fci, nullptr, &fence) != VK_SUCCESS) return fail(p, "Vulkan: no fence");
            // the session
            PFN_xrCreateSession createSession = nullptr;
            XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
            binding.instance = vki;
            binding.physicalDevice = phys;
            binding.device = dev;
            binding.queueFamilyIndex = family;
            binding.queueIndex = 0;
            XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
            sci.next = &binding;
            sci.systemId = system;
            if (!xr("xrCreateSession", createSession) || XR_FAILED(createSession(instance, &sci, &session)))
                return fail(p, "the headset's session could not start (is another VR program running?)");
            PFN_xrCreateReferenceSpace createSpace = nullptr;
            xr("xrCreateReferenceSpace", createSpace);
            XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
            rs.poseInReferenceSpace.orientation.w = 1;
            rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
            if (!createSpace || XR_FAILED(createSpace(session, &rs, &local))) return fail(p, "no tracking space");
            rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
            createSpace(session, &rs, &view);
            make_actions();
            p.set_status("Waiting for the headset...");
            return true;
        }

        // the controller: an aim pose per hand, the trigger (click), the thumbstick (scroll), B (back), a stick click
        void make_actions() {
            PFN_xrCreateActionSet createSet = nullptr;
            PFN_xrCreateAction createAction = nullptr;
            PFN_xrSuggestInteractionProfileBindings suggest = nullptr;
            PFN_xrAttachSessionActionSets attach = nullptr;
            PFN_xrCreateActionSpace createActionSpace = nullptr;
            if (!xr("xrCreateActionSet", createSet) || !xr("xrCreateAction", createAction) ||
                !xr("xrSuggestInteractionProfileBindings", suggest) || !xr("xrAttachSessionActionSets", attach) ||
                !xr("xrCreateActionSpace", createActionSpace))
                return;
            hands[0] = path("/user/hand/left");
            hands[1] = path("/user/hand/right");
            XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
            std::strcpy(si.actionSetName, "launcher");
            std::strcpy(si.localizedActionSetName, "Launcher");
            if (XR_FAILED(createSet(instance, &si, &set))) return;
            auto action = [&](XrAction& a, const char* name, const char* label, XrActionType type) {
                XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
                std::strcpy(ai.actionName, name);
                std::strcpy(ai.localizedActionName, label);
                ai.actionType = type;
                ai.countSubactionPaths = 2;
                ai.subactionPaths = hands;
                createAction(set, &ai, &a);
            };
            action(aimAction, "aim", "Point", XR_ACTION_TYPE_POSE_INPUT);
            action(selectAction, "select", "Click", XR_ACTION_TYPE_BOOLEAN_INPUT);
            action(scrollAction, "scroll", "Scroll", XR_ACTION_TYPE_VECTOR2F_INPUT);
            action(backAction, "back", "Back", XR_ACTION_TYPE_BOOLEAN_INPUT);
            action(recentreAction, "recentre", "Recentre", XR_ACTION_TYPE_BOOLEAN_INPUT);
            struct B { XrAction a; const char* p; };
            auto profile = [&](const char* name, std::initializer_list<B> bs) {
                std::vector<XrActionSuggestedBinding> v;
                for (const B& b : bs)
                    if (b.a) v.push_back({b.a, path(b.p)});
                XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
                sb.interactionProfile = path(name);
                sb.countSuggestedBindings = uint32_t(v.size());
                sb.suggestedBindings = v.data();
                suggest(instance, &sb);  // (a profile the runtime does not know is refused alone)
            };
            profile("/interaction_profiles/khr/simple_controller",
                    {{aimAction, "/user/hand/left/input/aim/pose"}, {aimAction, "/user/hand/right/input/aim/pose"},
                     {selectAction, "/user/hand/left/input/select/click"}, {selectAction, "/user/hand/right/input/select/click"},
                     {backAction, "/user/hand/right/input/menu/click"}});
            profile("/interaction_profiles/oculus/touch_controller",
                    {{aimAction, "/user/hand/left/input/aim/pose"}, {aimAction, "/user/hand/right/input/aim/pose"},
                     {selectAction, "/user/hand/left/input/trigger/value"}, {selectAction, "/user/hand/right/input/trigger/value"},
                     {scrollAction, "/user/hand/left/input/thumbstick"}, {scrollAction, "/user/hand/right/input/thumbstick"},
                     {backAction, "/user/hand/right/input/b/click"},
                     {recentreAction, "/user/hand/left/input/thumbstick/click"}, {recentreAction, "/user/hand/right/input/thumbstick/click"}});
            profile("/interaction_profiles/valve/index_controller",
                    {{aimAction, "/user/hand/left/input/aim/pose"}, {aimAction, "/user/hand/right/input/aim/pose"},
                     {selectAction, "/user/hand/left/input/trigger/click"}, {selectAction, "/user/hand/right/input/trigger/click"},
                     {scrollAction, "/user/hand/left/input/thumbstick"}, {scrollAction, "/user/hand/right/input/thumbstick"},
                     {backAction, "/user/hand/right/input/b/click"},
                     {recentreAction, "/user/hand/left/input/thumbstick/click"}, {recentreAction, "/user/hand/right/input/thumbstick/click"}});
            profile("/interaction_profiles/htc/vive_controller",
                    {{aimAction, "/user/hand/left/input/aim/pose"}, {aimAction, "/user/hand/right/input/aim/pose"},
                     {selectAction, "/user/hand/left/input/trigger/click"}, {selectAction, "/user/hand/right/input/trigger/click"},
                     {scrollAction, "/user/hand/left/input/trackpad"}, {scrollAction, "/user/hand/right/input/trackpad"},
                     {backAction, "/user/hand/right/input/menu/click"},
                     {recentreAction, "/user/hand/left/input/trackpad/click"}, {recentreAction, "/user/hand/right/input/trackpad/click"}});
            profile("/interaction_profiles/microsoft/motion_controller",
                    {{aimAction, "/user/hand/left/input/aim/pose"}, {aimAction, "/user/hand/right/input/aim/pose"},
                     {selectAction, "/user/hand/left/input/trigger/value"}, {selectAction, "/user/hand/right/input/trigger/value"},
                     {scrollAction, "/user/hand/left/input/thumbstick"}, {scrollAction, "/user/hand/right/input/thumbstick"},
                     {backAction, "/user/hand/right/input/menu/click"},
                     {recentreAction, "/user/hand/left/input/thumbstick/click"}, {recentreAction, "/user/hand/right/input/thumbstick/click"}});
            XrSessionActionSetsAttachInfo at{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
            at.countActionSets = 1;
            at.actionSets = &set;
            attach(session, &at);
            for (int h = 0; h < 2; ++h) {
                XrActionSpaceCreateInfo asi{XR_TYPE_ACTION_SPACE_CREATE_INFO};
                asi.action = aimAction;
                asi.subactionPath = hands[h];
                asi.poseInActionSpace.orientation.w = 1;
                createActionSpace(session, &asi, &aim[h]);
            }
        }

        bool make_swapchain(Panel& p, int w, int h) {
            PFN_xrDestroySwapchain destroy = nullptr;
            if (swapchain && xr("xrDestroySwapchain", destroy)) destroy(swapchain);
            swapchain = XR_NULL_HANDLE;
            images.clear();
            released = false;
            if (!format) {
                PFN_xrEnumerateSwapchainFormats enumerate = nullptr;
                uint32_t n = 0;
                if (!xr("xrEnumerateSwapchainFormats", enumerate) || XR_FAILED(enumerate(session, 0, &n, nullptr))) return false;
                std::vector<int64_t> f(n);
                enumerate(session, n, &n, f.data());
                for (int64_t want : {int64_t(VK_FORMAT_R8G8B8A8_SRGB), int64_t(VK_FORMAT_B8G8R8A8_SRGB), int64_t(VK_FORMAT_R8G8B8A8_UNORM),
                                     int64_t(VK_FORMAT_B8G8R8A8_UNORM)}) {
                    for (int64_t have : f)
                        if (have == want) { format = want; break; }
                    if (format) break;
                }
                if (!format) return fail(p, "the headset offers no 8-bit colour format");
                bgra = format == VK_FORMAT_B8G8R8A8_SRGB || format == VK_FORMAT_B8G8R8A8_UNORM;
            }
            PFN_xrCreateSwapchain create = nullptr;
            PFN_xrEnumerateSwapchainImages enumerateImages = nullptr;
            XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
            sc.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
            sc.format = format;
            sc.sampleCount = 1;
            sc.width = uint32_t(w);
            sc.height = uint32_t(h);
            sc.faceCount = 1;
            sc.arraySize = 1;
            sc.mipCount = 1;
            if (!xr("xrCreateSwapchain", create) || XR_FAILED(create(session, &sc, &swapchain))) return fail(p, "the panel's images could not be made");
            uint32_t n = 0;
            xr("xrEnumerateSwapchainImages", enumerateImages);
            enumerateImages(swapchain, 0, &n, nullptr);
            std::vector<XrSwapchainImageVulkan2KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
            enumerateImages(swapchain, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
            for (const auto& i : imgs) images.push_back(i.image);
            swapW = w, swapH = h;
            quadH = quadW * float(h) / float(w);
            // the staging buffer, host visible
            const VkDeviceSize need = VkDeviceSize(w) * h * 4;
            if (need > stagingSize) {
                if (stagingMap) vkUnmapMemory(dev, stagingMem);
                if (staging) vkDestroyBuffer(dev, staging, nullptr);
                if (stagingMem) vkFreeMemory(dev, stagingMem, nullptr);
                stagingMap = nullptr, staging = VK_NULL_HANDLE, stagingMem = VK_NULL_HANDLE, stagingSize = 0;
                VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                bi.size = need;
                bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
                if (vkCreateBuffer(dev, &bi, nullptr, &staging) != VK_SUCCESS) return false;
                VkMemoryRequirements mr;
                vkGetBufferMemoryRequirements(dev, staging, &mr);
                VkPhysicalDeviceMemoryProperties mp;
                vkGetPhysicalDeviceMemoryProperties(phys, &mp);
                uint32_t type = UINT32_MAX;
                for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
                    if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                                                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                                                               (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                        type = i;
                        break;
                    }
                if (type == UINT32_MAX) return false;
                VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                ai.allocationSize = mr.size;
                ai.memoryTypeIndex = type;
                if (vkAllocateMemory(dev, &ai, nullptr, &stagingMem) != VK_SUCCESS) return false;
                vkBindBufferMemory(dev, staging, stagingMem, 0);
                vkMapMemory(dev, stagingMem, 0, need, 0, &stagingMap);
                stagingSize = need;
            }
            return true;
        }

        // the launcher's newest frame into the next swapchain image
        void upload(Panel& p) {
            std::vector<uint8_t> px;
            int w = 0, h = 0;
            {
                std::lock_guard<std::mutex> lock(p.frameMutex_);
                if (p.frameGen_ == shownGen || p.frame_.empty()) return;
                shownGen = p.frameGen_;
                px = p.frame_;
                w = p.frameW_, h = p.frameH_;
            }
            if ((w != swapW || h != swapH) && !make_swapchain(p, w, h)) return;
            if (!swapchain || !stagingMap) return;
            uint8_t* dst = static_cast<uint8_t*>(stagingMap);
            if (bgra) {
                for (size_t i = 0; i < px.size(); i += 4) {
                    dst[i] = px[i + 2], dst[i + 1] = px[i + 1], dst[i + 2] = px[i], dst[i + 3] = 255;
                }
            } else {
                std::memcpy(dst, px.data(), px.size());
                for (size_t i = 3; i < px.size(); i += 4) dst[i] = 255;
            }
            PFN_xrAcquireSwapchainImage acquire = nullptr;
            PFN_xrWaitSwapchainImage wait = nullptr;
            PFN_xrReleaseSwapchainImage release = nullptr;
            if (!xr("xrAcquireSwapchainImage", acquire) || !xr("xrWaitSwapchainImage", wait) || !xr("xrReleaseSwapchainImage", release)) return;
            uint32_t index = 0;
            XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            if (XR_FAILED(acquire(swapchain, &ai, &index))) return;
            XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            wi.timeout = XR_INFINITE_DURATION;
            wait(swapchain, &wi);
            VkImage image = images[index];
            vkResetCommandBuffer(cmd, 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(cmd, &bi);
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {uint32_t(w), uint32_t(h), 1};
            vkCmdCopyBufferToImage(cmd, staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            // (a colour swapchain image is handed back in COLOR_ATTACHMENT_OPTIMAL: the runtime's expectation)
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr,
                                 1, &b);
            vkEndCommandBuffer(cmd);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cmd;
            vkResetFences(dev, 1, &fence);
            vkQueueSubmit(queue, 1, &si, fence);
            vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX);
            XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            release(swapchain, &ri);
            released = true;
        }

        // the panel 1.4 m in front of the head, level, facing it
        void place(XrTime t) {
            PFN_xrLocateSpace locate = nullptr;
            if (!xr("xrLocateSpace", locate) || !view) return;
            XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
            if (XR_FAILED(locate(view, local, t, &loc)) || !(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) ||
                !(loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
                return;
            const detail::V3 fwd = detail::rotate(loc.pose.orientation, {0, 0, -1});
            const float yaw = std::atan2(-fwd.x, -fwd.z);
            const XrQuaternionf q{0, std::sin(yaw / 2), 0, std::cos(yaw / 2)};
            const detail::V3 ahead = detail::rotate(q, {0, 0, -1.4f});
            quadPose.orientation = q;
            quadPose.position = {loc.pose.position.x + ahead.x, loc.pose.position.y - 0.05f, loc.pose.position.z + ahead.z};
            placed = true;
        }

        // the controllers: where the pointing hand's ray meets the panel, the trigger, the stick, B
        void read_input(Panel& p, XrTime t) {
            if (!set) return;
            PFN_xrSyncActions sync = nullptr;
            PFN_xrGetActionStateBoolean getBool = nullptr;
            PFN_xrGetActionStateVector2f getVec = nullptr;
            PFN_xrLocateSpace locate = nullptr;
            if (!xr("xrSyncActions", sync) || !xr("xrGetActionStateBoolean", getBool) || !xr("xrGetActionStateVector2f", getVec) ||
                !xr("xrLocateSpace", locate))
                return;
            XrActiveActionSet active{set, XR_NULL_PATH};
            XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
            si.countActiveActionSets = 1;
            si.activeActionSets = &active;
            if (XR_FAILED(sync(session, &si))) return;
            auto boolean = [&](XrAction a, int h) {
                XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
                gi.action = a;
                gi.subactionPath = h >= 0 ? hands[h] : XR_NULL_PATH;
                XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
                return a && XR_SUCCEEDED(getBool(session, &gi, &st)) && st.isActive && st.currentState;
            };
            bool sel[2];
            for (int h = 0; h < 2; ++h) {
                sel[h] = boolean(selectAction, h);
                if (sel[h] && !selectWas[h]) pointerHand = h;  // (the hand that clicks points)
            }
            const bool back = boolean(backAction, -1), recentre = boolean(recentreAction, -1);
            if (recentre && !recentreWas) place(t);
            float scroll = 0;
            {
                XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
                gi.action = scrollAction;
                gi.subactionPath = hands[pointerHand];
                XrActionStateVector2f st{XR_TYPE_ACTION_STATE_VECTOR2F};
                if (scrollAction && XR_SUCCEEDED(getVec(session, &gi, &st)) && st.isActive && std::fabs(st.currentState.y) > 0.25f)
                    scroll = st.currentState.y;
            }
            Pointer out;
            XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
            if (aim[pointerHand] && XR_SUCCEEDED(locate(aim[pointerHand], local, t, &loc)) &&
                (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) && (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
                const detail::V3 o = detail::v3(loc.pose.position), d = detail::rotate(loc.pose.orientation, {0, 0, -1});
                const detail::V3 c = detail::v3(quadPose.position), n = detail::rotate(quadPose.orientation, {0, 0, 1});
                const float den = detail::dot(d, n);
                if (std::fabs(den) > 1e-4f) {
                    const float k = detail::dot(c - o, n) / den;
                    if (k > 0) {
                        const detail::V3 hit = o + d * k;
                        const detail::V3 l = detail::rotate(detail::conj(quadPose.orientation), hit - c);
                        out.u = l.x / quadW + 0.5f;
                        out.v = 0.5f - l.y / quadH;
                        out.over = out.u >= 0 && out.u <= 1 && out.v >= 0 && out.v <= 1;
                    }
                }
            }
            out.down = sel[pointerHand];
            {
                std::lock_guard<std::mutex> lock(p.pointerMutex_);
                const float carried = p.pointer_.scroll;
                const bool backCarried = p.pointer_.back;
                p.pointer_ = out;
                p.pointer_.scroll = carried + scroll * 0.25f;
                p.pointer_.back = backCarried || (back && !backWas);
            }
            selectWas[0] = sel[0], selectWas[1] = sel[1];
            backWas = back, recentreWas = recentre;
        }

        // events, one frame; false: the session ended
        bool frame(Panel& p) {
            PFN_xrPollEvent poll = nullptr;
            xr("xrPollEvent", poll);
            XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
            while (poll && poll(instance, &ev) == XR_SUCCESS) {
                if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                    const auto& sc = *reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
                    if (sc.state == XR_SESSION_STATE_READY) {
                        PFN_xrBeginSession begin = nullptr;
                        XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                        bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                        if (xr("xrBeginSession", begin) && XR_SUCCEEDED(begin(session, &bi))) {
                            running = true;
                            p.set_status("Shown in the headset");
                        }
                    } else if (sc.state == XR_SESSION_STATE_STOPPING) {
                        PFN_xrEndSession end = nullptr;
                        if (xr("xrEndSession", end)) end(session);
                        running = false;
                        p.showing_ = false;
                    } else if (sc.state == XR_SESSION_STATE_EXITING || sc.state == XR_SESSION_STATE_LOSS_PENDING) {
                        p.set_status("Not shown in the headset: the runtime closed the session");
                        std::fprintf(stderr, "launcher headset: the runtime closed the session\n");
                        return false;
                    }
                } else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
                    placed = false;  // (recentred: the panel in front again)
                } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
                    return false;
                }
                ev = {XR_TYPE_EVENT_DATA_BUFFER};
            }
            if (!running) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                return true;
            }
            PFN_xrWaitFrame waitFrame = nullptr;
            PFN_xrBeginFrame beginFrame = nullptr;
            PFN_xrEndFrame endFrame = nullptr;
            if (!xr("xrWaitFrame", waitFrame) || !xr("xrBeginFrame", beginFrame) || !xr("xrEndFrame", endFrame)) return false;
            XrFrameState fs{XR_TYPE_FRAME_STATE};
            XrFrameWaitInfo fw{XR_TYPE_FRAME_WAIT_INFO};
            if (XR_FAILED(waitFrame(session, &fw, &fs))) return false;
            XrFrameBeginInfo fb{XR_TYPE_FRAME_BEGIN_INFO};
            if (XR_FAILED(beginFrame(session, &fb))) return false;
            if (!placed) place(fs.predictedDisplayTime);
            read_input(p, fs.predictedDisplayTime);
            if (fs.shouldRender) upload(p);
            XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
            const XrCompositionLayerBaseHeader* layers[1] = {reinterpret_cast<XrCompositionLayerBaseHeader*>(&quad)};
            XrFrameEndInfo fe{XR_TYPE_FRAME_END_INFO};
            fe.displayTime = fs.predictedDisplayTime;
            fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            if (fs.shouldRender && released && placed) {
                quad.space = local;
                quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                quad.subImage.swapchain = swapchain;
                quad.subImage.imageRect = {{0, 0}, {swapW, swapH}};
                quad.pose = quadPose;
                quad.size = {quadW, quadH};
                fe.layerCount = 1;
                fe.layers = layers;
                p.showing_ = true;
            }
            endFrame(session, &fe);
            return true;
        }

        void close() {
            if (dev && vkDeviceWaitIdle) vkDeviceWaitIdle(dev);
            PFN_xrDestroySwapchain destroySwapchain = nullptr;
            PFN_xrDestroySpace destroySpace = nullptr;
            PFN_xrDestroyActionSet destroySet = nullptr;
            PFN_xrEndSession endSession = nullptr;
            PFN_xrDestroySession destroySession = nullptr;
            PFN_xrDestroyInstance destroyInstance = nullptr;
            if (session && running && xr("xrEndSession", endSession)) endSession(session);
            running = false;
            if (swapchain && xr("xrDestroySwapchain", destroySwapchain)) destroySwapchain(swapchain);
            if (xr("xrDestroySpace", destroySpace)) {
                for (XrSpace s : {local, view, aim[0], aim[1]})
                    if (s) destroySpace(s);
            }
            if (set && xr("xrDestroyActionSet", destroySet)) destroySet(set);
            if (session && xr("xrDestroySession", destroySession)) destroySession(session);
            if (dev) {
                if (stagingMap) vkUnmapMemory(dev, stagingMem);
                if (staging) vkDestroyBuffer(dev, staging, nullptr);
                if (stagingMem) vkFreeMemory(dev, stagingMem, nullptr);
                if (fence) vkDestroyFence(dev, fence, nullptr);
                if (pool) vkDestroyCommandPool(dev, pool, nullptr);
                vkDestroyDevice(dev, nullptr);
            }
            if (vki && vkDestroyInstance) vkDestroyInstance(vki, nullptr);
            if (instance && gipa) {
                gipa(instance, "xrDestroyInstance", reinterpret_cast<PFN_xrVoidFunction*>(&destroyInstance));
                if (destroyInstance) destroyInstance(instance);
            }
            *this = Session{};  // (the libraries stay loaded: unloading a runtime's loader mid-process is not safe)
        }
    };
};
#else
constexpr bool kSupported = false;
struct Pointer { bool over = false; float u = 0, v = 0; bool down = false; float scroll = 0; bool back = false; };
class Panel {
public:
    bool running() const { return false; }
    void start() {}
    void stop() {}
    void submit(const void*, int, int) {}
    Pointer take_pointer() { return {}; }
    std::string status() const { return {}; }
    bool showing() const { return false; }
};
#endif

inline Panel& panel() {
    static Panel p;
    return p;
}

}  // namespace headset_panel
