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
