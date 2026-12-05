// The Mirror Shield's light in VR first person (tools/recomp/hooks_mirror.txt; docs/VR_HELD_ITEMS.md).
//
// The game takes everything of the light from the shield model's base matrix, which it sets at Link's right hand (he is
// left-handed): whether the light meets its face (checkLightHit 0240584C), the capsule that lights statues and enemies
// (02409F38), the reflection's effect (02405B44), the shield's glow model (Link +0x43B4, its base copied from it) and the
// ray drawn (023D84E0). VR moved only the drawn joints to the player's shield hand, so playing right-handed the light left
// from the sword (a player's report, 2026-11-30). Here the base matrix is set where the shield is held, as soon as the
// game's own calculation of the shield is done with it: its joints, and VR's measuring of them, stay as they were.
#include "runtime.h"

#ifdef WWHD_VR
#include "vr/vr_game.h"
#endif

// 02405600, where setItemModel's three ways of placing the shield meet (with the body in action 0xD8, in the hand, on the back).
// It stood at 024055EC, which only the shield on the back passes: in the hand the light still left from the sword hand.
extern "C" void site_02405600(Cpu* c) {
#ifdef WWHD_VR
    vr::game::shield_light_base(c->r[29]);
#else
    (void)c;
#endif
}
