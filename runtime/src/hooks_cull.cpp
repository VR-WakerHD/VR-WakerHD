// The actors' culling with the shadow map off (tools/recomp/hooks_cull.txt; docs/VR_PERFORMANCE.md, "Disable shadow map").
//
// fopAcM_cullingCheck (025D6CE8) tests an actor's box against the camera's view (02838274: in it, drawn). Outside it, the
// actor is drawn anyway if one of the sun's shadow cascades holds it: a function the shadow view keeps (here 02799920,
// logged by d06d153 in a Quest 3S player's log: "function 02799920 (the cascades' count 3)") returns a bit for each
// cascade holding the box, and none means culled. That second chance is for the shadow an unseen actor casts into view.
// With the shadow map off (vr.sunShadows, a Quest's default) no shadow is drawn, so those actors were animated, calculated
// and drawn for nothing. The camera's view is the headset's (both eyes and a margin: vr.h projection), so nothing seen
// is culled. Asked from the culling check only (its two call sites); shadows on: unchanged
#include "runtime.h"
#include "gfx/renderer.h"
#include "gfx/vulkan/mobile_gpu.h"  // WWHD_MOBILE_GPU_PATHS
#if defined(WWHD_VR) && defined(WWHD_MOBILE_GPU_PATHS)
#include "guest_addr.h"
#include "platform/quest_theater.h"
#include "vr/vr_game.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#endif

// Actors too small to see (2026-12-19; docs/VR_PERFORMANCE.md, "Too small to see"): on a Quest 3 or 3S and a Steam Frame
// only (the owner: "gate it to quest 3 and steam frame"), an actor the check found in view is culled after all when its box is seen under kSmallest (its radius over its distance: about 2
// pixels at 1260 over 102 degrees). In normal play only; on a Quest only with the draw distance below 100 % (its default
// is 70 %), on a Steam Frame at any (its default is 100 %). Culled as the draw distance culls. Only actors with a box of their own (cull type 14: fopAc_ac_c +0x2DB,
// the box +0x34C..+0x360, its matrix +0x348, as the check reads them). WWHD_VR_CULL_SMALL=0: none; =1: on
// another device with this code too, by the Quest's rule
#if defined(WWHD_VR) && defined(WWHD_MOBILE_GPU_PATHS)
namespace {
enum class SmallCull { Off, Quest, Frame };
SmallCull small_cull_device() {
    const char* e = std::getenv("WWHD_VR_CULL_SMALL");
    if (e && *e == '0') return SmallCull::Off;
#if defined(WWHD_STEAM_FRAME_NATIVE)
    return SmallCull::Frame;
#else
#ifdef __ANDROID__
    if (quest_theater::steam_frame()) return SmallCull::Frame;
    char model[PROP_VALUE_MAX]{};
    __system_property_get("ro.product.model", model);
    if (!std::strncmp(model, "Quest 3", 7) || !std::strncmp(model, "Meta Quest 3", 12)) return SmallCull::Quest;
#endif
    return e && *e == '1' ? SmallCull::Quest : SmallCull::Off;
#endif
}
}  // namespace
#endif
bool cull_too_small(uint32_t actor) {
#if defined(WWHD_VR) && defined(WWHD_MOBILE_GPU_PATHS)
    constexpr float kSmallest = 0.004f;
    static const SmallCull device = small_cull_device();
    if (device == SmallCull::Off || !actor) return false;
    static uint64_t frame = ~0ull;  // (the settings read once a frame; the game's thread only)
    static bool applies = false;
    static uint64_t frames = 0, checked = 0, culled = 0;
    if (const uint64_t now = render::frame_count(); now != frame) {
        frame = now;
        applies = device == SmallCull::Frame ? vr::game::normal_play_view() : vr::game::draw_distance() < 1.0f;
        ++frames;
        static auto since = std::chrono::steady_clock::now();
        if (std::chrono::steady_clock::now() - since >= std::chrono::seconds(10)) {
            if (checked)
                LOG("[vr] too small to see (10 s): %.1f of %.1f actors in view a frame not drawn", double(culled) / double(frames),
                    double(checked) / double(frames));
            since = std::chrono::steady_clock::now();
            frames = checked = culled = 0;
        }
    }
    if (!applies || ld8(actor + 0x2DB) != 14) return false;
    const uint32_t m = ld32(actor + 0x348);
    if (m < 0x10000000u || m >= 0x50000000u) return false;
    float centre[3], half2 = 0;
    for (int i = 0; i < 3; ++i) {
        const float lo = float(ldf32(actor + 0x34C + i * 4)), hi = float(ldf32(actor + 0x358 + i * 4));
        centre[i] = (lo + hi) * 0.5f;
        half2 += (hi - lo) * (hi - lo) * 0.25f;
    }
    float world[3], scale2 = 0;  // (the matrix's longest axis: never smaller than the box is)
    for (int r = 0; r < 3; ++r) world[r] = float(ldf32(m + r * 16 + 12));
    for (int a = 0; a < 3; ++a) {
        float len2 = 0;
        for (int r = 0; r < 3; ++r) {
            const float v = float(ldf32(m + r * 16 + a * 4));
            world[r] += v * centre[a];
            len2 += v * v;
        }
        scale2 = std::max(scale2, len2);
    }
    const uint32_t view = GD(0x104B45F8);  // (j3dSys's view matrix, as the check uses)
    float d2 = 0;
    for (int r = 0; r < 3; ++r) {
        float v = float(ldf32(view + r * 16 + 12));
        for (int a = 0; a < 3; ++a) v += float(ldf32(view + r * 16 + a * 4)) * world[a];
        d2 += v * v;
    }
    const float r2 = half2 * scale2;
    ++checked;
    if (!(r2 > 0) || !std::isfinite(r2) || !std::isfinite(d2) || r2 >= d2 * kSmallest * kSmallest) return false;
    ++culled;
    return true;
#else
    (void)actor;
    return false;
#endif
}

extern "C" void f_02799920_orig(Cpu*);
extern "C" void hook_02799920(Cpu* c) {
    // (025D6EC4: the shadow view's function called directly; 025D6F10: through its vtable)
    if ((c->lr == 0x025D6EC4u || c->lr == 0x025D6F10u) && render::sun_shadows_off()) {
        c->r[3] = 0;  // in no cascade
        return;
    }
    f_02799920_orig(c);
}
