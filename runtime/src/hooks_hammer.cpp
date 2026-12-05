// The Skull Hammer's front strike and the floor (tools/recomp/hooks_hammer.txt; docs/VR_SKULL_HAMMER.md).
//
// The game looks for the ground below the hammer's face (Link +0x3E4, mSwordTopPos) from 300 above Link, and again, for the
// strike's sound and dust, from 100 above the face. VR writes the tracked face there, and an arm goes deeper than the game's
// animation: 122.6 under the floor (Earth Temple, 2026-11-30) the second search began under the floor, found nothing, and
// the game asked what that nothing is and stopped itself (d_bg_s.cpp:1274, "0 <= bg_index && bg_index < 256").
#include "runtime.h"

#ifdef WWHD_VR
#include "vr/vr_game.h"
#endif

extern "C" void f_025200D4(Cpu*);  // dComIfG_getGameInfo
extern "C" void f_02008974(Cpu*);  // cBgS::GroundCross(bgS, gndChk): the height in f1

namespace {
constexpr uint32_t kFace = 0x3E4, kPos = 0x314, kGndChk = 0xB14, kGndPoly = 0xB28, kGndPos = 0xB38, kBgS = 0x12A0;
constexpr double kAbove = 300.0, kNone = -1.0e9;
constexpr float kUnder = 50.0f;  // the face this far under the floor at most: a strike (it must be under), and within the 100
// the ground below the face, searched as the strike's first search is (Link's own ground check, +0xB14)
double ground_below_face(Cpu* c, uint32_t link) {
    const Cpu saved = *c;
    st32(link + kGndPos, ld32(link + kFace));
    stf32(link + kGndPos + 4, float(ldf32(link + kPos + 4) + kAbove));
    st32(link + kGndPos + 8, ld32(link + kFace + 8));
    f_025200D4(c);
    c->r[3] += kBgS;
    c->r[4] = link + kGndChk;
    f_02008974(c);
    const double y = c->f[1].ps0;
    *c = saved;
    return y;
}
}  // namespace

// VR: the face no deeper under the floor than kUnder (the hits are the attack's capsules: not changed)
extern "C" void site_0243CB7C(Cpu* c) {
#ifdef WWHD_VR
    const uint32_t link = c->r[30];
    if (!vr::game::hammer_tracked(link)) return;
    const double ground = ground_below_face(c, link);
    if (ground != kNone && ldf32(link + kFace + 4) < ground - kUnder) stf32(link + kFace + 4, float(ground - kUnder));
#else
    (void)c;
#endif
}

// the strike's ground not found: the one below the face from above Link, or none (the game then makes no dust)
extern "C" void site_0243C1AC(Cpu* c) {
    const uint32_t link = c->r[30], poly = c->r[29];
    if (!poly || ld16(poly + 2) < 256) return;
    const double ground = ground_below_face(c, link);
    if (ground == kNone || ld16(link + kGndPoly + 2) >= 256) {
        c->r[29] = 0;
        return;
    }
    c->r[29] = link + kGndPoly;
    st32(c->r[25], ld32(link + kFace));
    stf32(c->r[25] + 4, float(ground));
    st32(c->r[25] + 8, ld32(link + kFace + 8));
}
