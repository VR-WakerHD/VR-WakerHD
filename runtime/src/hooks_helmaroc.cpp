// The Helmaroc King's weak spot and VR's hammer (tools/recomp/hooks_helmaroc.txt; docs/VR_SKULL_HAMMER.md).
//
// With his mask broken (+0xA08 4 or more) his damage code (02066A38) asks one sphere only, +0x151C (radius 80, on one bone
// of his head); the large one round his head (+0x13F0, radius 120), which the mask's phase asks, then takes hits that do
// nothing. In VR a swing from his side lands on that one (2026-11-29, a tester: only attacks from the front landed). Here,
// in VR, the question goes to the large sphere when the weak spot was not hit and Link's hammer hit that one. What follows
// is the game's own: the damage, his wait after a hit, the recoil. Other weapons, the mask's phase and the game outside VR
// are as they were. WWHD_VR_HELMAROC_ASSIST=0: the game's own question.
#include "runtime.h"

#ifdef WWHD_VR
#include "vr/vr.h"
#include <cstdlib>
#endif

namespace {
constexpr uint32_t kHeadSphere = 0x13F0, kWeakSphere = 0x151C, kTgPrm = 0x1C, kTgHitObj = 0x20, kAtType = 0x10,
                   kHitPos = 0xCC, kHammerAt = 0x00010000;
bool hammer_on_head(uint32_t boss) {
#ifdef WWHD_VR
    static const bool on = [] { const char* e = std::getenv("WWHD_VR_HELMAROC_ASSIST"); return !(e && *e == '0'); }();
    if (!on || !vr::active() || !boss) return false;
    if (ld32(boss + kWeakSphere + kTgPrm) & 1) return false;  // (the weak spot itself: the game's way)
    if (!(ld32(boss + kHeadSphere + kTgPrm) & 1)) return false;
    const uint32_t at = ld32(boss + kHeadSphere + kTgHitObj);
    return at && (ld32(at + kAtType) & kHammerAt) != 0;
#else
    (void)boss;
    return false;
#endif
}
}  // namespace

// before the call that asks whether the weak spot was hit (r3: it; r31: he)
extern "C" void site_02066D04(Cpu* c) {
    if (hammer_on_head(c->r[31])) c->r[3] = c->r[31] + kHeadSphere;
}
// before the call that asks what hit it
extern "C" void site_02066D18(Cpu* c) {
    if (!hammer_on_head(c->r[31])) return;
    c->r[3] = c->r[31] + kHeadSphere;
    static int lines = 0;
    if (lines < 40 && ++lines)
        LOG("[vr] Helmaroc King: the hammer on his head counts as the weak spot's hit (health %d)", int(int8_t(ld8(c->r[31] + 0x3A1))));
}
// before the hit's place is kept (r0: where it is)
extern "C" void site_02066D24(Cpu* c) {
    if (hammer_on_head(c->r[31])) c->r[0] = c->r[31] + kHeadSphere + kHitPos;
}
