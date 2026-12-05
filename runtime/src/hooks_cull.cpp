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

extern "C" void f_02799920_orig(Cpu*);
extern "C" void hook_02799920(Cpu* c) {
    // (025D6EC4: the shadow view's function called directly; 025D6F10: through its vtable)
    if ((c->lr == 0x025D6EC4u || c->lr == 0x025D6F10u) && render::sun_shadows_off()) {
        c->r[3] = 0;  // in no cascade
        return;
    }
    f_02799920_orig(c);
}
