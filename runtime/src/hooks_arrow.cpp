// The effect on a fire, ice or light arrow in VR first person (tools/recomp/hooks_arrow.txt; docs/VR_AIMING.md,
// "Fire, ice and light arrows"). The flame's model (02056EB8), its sparks and its light (020570BC) all come from the
// matrix the arrow keeps of itself at +0x7CC, the game's arrow at Link's hand; VR draws the arrow along the bow. On land
// and on the boat alike: both bows use the same arrow and the same effect.
#include "runtime.h"

#ifdef WWHD_VR
#include "vr/vr_game.h"
#endif

extern "C" void site_02053D60(Cpu* c) {
#ifdef WWHD_VR
    vr::game::arrow_glow_base(c->r[31]);
#else
    (void)c;
#endif
}
extern "C" void site_02054118(Cpu* c) {
#ifdef WWHD_VR
    vr::game::arrow_glow_shot(c->r[30]);
#else
    (void)c;
#endif
}
extern "C" void site_02056F48(Cpu* c) {
#ifdef WWHD_VR
    vr::game::arrow_glow_placed(c->r[31], c->r[3]);
#else
    (void)c;
#endif
}

// daArrow_c::ShieldReflect (02053B18): a light arrow reflected off the Mirror Shield goes at Ganondorf in VR first
// person, by the game's own locked-on way, locked on or not (vr::game::reflect_to_ganon). r29: the arrow, r27: Link,
// [r1+24]: Ganondorf as the game found him (02053B6C; the branches before these sites pass only when he was found)
static bool g_reflectToGanon = false;
// 02053B94: LockonTruth's answer (r3) about to be tested
extern "C" void site_02053B94(Cpu* c) {
#ifdef WWHD_VR
    g_reflectToGanon = vr::game::reflect_to_ganon(c->r[29], ld32(c->r[1] + 24));
    if (g_reflectToGanon) c->r[3] = 1;
#else
    (void)c;
#endif
}
// 02053BA8: the lock-on actor (r3) about to be compared with him
extern "C" void site_02053BA8(Cpu* c) {
#ifdef WWHD_VR
    if (g_reflectToGanon) c->r[3] = ld32(c->r[1] + 24);
#else
    (void)c;
#endif
}
// 02053C54: where both ways meet, the heading in r30 and the pitch in r31 about to make the arrow's speed
extern "C" void site_02053C54(Cpu* c) {
#ifdef WWHD_VR
    if (g_reflectToGanon)
        c->r[30] = vr::game::reflect_yaw(c->r[29], c->r[27], ld32(c->r[1] + 24), uint16_t(c->r[30]));
    g_reflectToGanon = false;
#else
    (void)c;
#endif
}
