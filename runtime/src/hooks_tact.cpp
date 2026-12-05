// Conducting on the boat in VR first person: which way Link faces (tools/recomp/hooks_tact.txt; docs/VR_WIND_WAKER.md).
//
// On land his body is turned your way before his step (vr_game.cpp link_executing). On the boat the game faces him again
// in that step, the boat's facing less 90 degrees (f_023E2DC4 in the wait, TactWait; 0243ACC4 in the play, TactPlay), so he
// stood sideways and his arms reached round to the controllers (a player's log, 2026-11-29: "Link should face 85; he faces
// -5", every second of every song on the boat). Here that value is replaced as it is stored, by the way your body faces.
// Third person, the boat's other views and the game outside VR keep the game's.
#include "runtime.h"

#ifdef WWHD_VR
#include "vr/vr_game.h"
#endif

namespace {
// `facing` (a register's s16, sign extended) for Link, replaced while he conducts on the boat in first person
void face(uint32_t link, uint32_t& facing) {
#ifdef WWHD_VR
    int16_t to = 0;
    if (vr::game::boat_tact_facing(link, to)) facing = uint32_t(int32_t(to));
#else
    (void)link; (void)facing;
#endif
}
}  // namespace

extern "C" void site_023E2DFC(Cpu* c) { face(c->r[31], c->r[11]); }
extern "C" void site_0243ACCC(Cpu* c) { face(c->r[31], c->r[6]); }
