// Read-only view of SCENE-ingame_ui and hdInputManager from the HD decomp.
// Called on the guest thread at GX2SwapScanBuffers, never from a GPU completion handler.
#include "display_modes.h"
#include "auto_pip.h"
#include "runtime.h"
#include "guest_addr.h"
#include "../aspect.h"
#include <cstdlib>
#include <cstring>

namespace gfx {
namespace {
bool object(uint32_t p, uint32_t size) {
    return (p & 3) == 0 && p >= mem::kMem2Start && p <= mem::kMem2End - size;
}
}
void display_read_gamepad_ui() {
    if (!display_gamepad_state_needed()) return;
    GamePadUiState state;
    {
        const uint32_t scene = ld32(GD(0x101F8344));
        const uint32_t input = ld32(GD(0x101F5088));
        if (object(scene, 0x24c) && object(input, 0x270)) {
            // hdStateMachine +8 is the current state object; its +8 is the descriptor.
            // With no current object, +4 is the pending descriptor (02006478).
            const uint32_t current = ld32(scene + 0x18);
            const uint32_t descriptor = object(current, 12) ? ld32(current + 8) : ld32(scene + 0x14);
            const uint32_t controller = ld32(input + 0x1d0);
            state.available = gamepad_scene_kind(descriptor) != GamePadSceneKind::Unknown && controller <= 3;
            state.off_tv = controller == 2;
            state.switching = gamepad_switch_state(descriptor);
            const uint32_t routing = ld32(GD(0x101F8348));
            // MENU-menu_main::openWindow (0268EC88) selects one of the three bag windows;
            // finishSaveWindow (02692A50) and requestOutAll (026942E0) restore sentinel 3.
            const uint32_t items = ld32(scene + 0x17c);
            const bool bag = object(items, 0x58) && ld32(items + 0x54) < 3;
            state.menu = gamepad_menu_state(descriptor, routing, controller, bag);
            state.touch_menu = gamepad_touch_menu_state(descriptor, routing, controller, bag);
            // dComIfGp_setMetronomeOn/Off (play +5BD1): daPy_lk_c::procTactWait_init (023E92A0)
            // sets it while Link conducts with the Wind Waker; the song's end, a cancel and
            // dProcTalk_init clear it. The play object is the function-local static behind
            // dComIfGp_get (025200D4); before its first use the bytes are still zero.
            const uint32_t metronome = ld8(GD(0x1046F0B0) + GI(0x5BD1));
            state.baton = gamepad_baton_state(descriptor, metronome != 0, controller);
            state.songs = controller == 1 && gamepad_song_state(descriptor);
            state.menu_scene = controller == 1 && gamepad_scene_kind(descriptor) == GamePadSceneKind::Menu && !state.songs;
            // (2026-12-08, the owner's log: the save screen's layouts drawn to the GamePad picture, "[aspect] layout ...
            // first drawn to the GamePad picture", which the tablet already shows; the TV menus put over it hid the save
            // screen) no menu scene puts the TV menus over the tablet's screen, but for the save screen: the owner's
            // test, the game paused by the tablet's touch and the GamePad picture, drawn all along, without the save
            // prompt (scenes 1049ED08 opening and 1049ED34 open, routing 2): the prompt taken to be on the TV picture,
            // so the tablet shows the TV menus there (its X closes them). The layouts after each scene change are
            // logged with the picture each went to (aspect.cpp), to confirm it
            state.tablet_menu = controller == 1 && (descriptor == GD(0x1049ED08) || descriptor == GD(0x1049ED34));
            // the treasure chart open on the map screen: the scene's coordinator (+218), its map screen (+28, the type
            // at +4 100FB8B8) and the chosen chart's index there (+AC; mods/map_hud.cpp reads the same, read only)
            int chart = -1;
            {
                const uint32_t coord = object(scene, 0x21C) ? ld32(scene + 0x218) : 0;
                const uint32_t map = object(coord, 0x2C) ? ld32(coord + 0x28) : 0;
                if (object(map, 0xB0) && ld32(map + 4) == GD(0x100FB8B8)) chart = int32_t(ld32(map + 0xAC));
            }
            // (2026-12-08, the owner's log: "chart 0" in every scene, the title's and play's too: +AC is the map screen's
            // chosen chart, 0 when none is shown, so the tablet started with the empty TV layer and its X, a black
            // screen) a chart opens from the map screen, a GamePad menu, and shows on the GamePad picture the tablet
            // already shows: the TV menus are never put over it for a chart either. The index is still logged
            state.chart = false;
            // (2026-12-08) every change of the game's UI scene, screen routing, controller and open chart: where the
            // game puts its screens (the tablet's overlay, VR's handheld GamePad), one line each change
            {
                static uint32_t was[4] = {~0u, ~0u, ~0u, ~0u};
                const uint32_t now[4] = {descriptor, routing, controller, uint32_t(chart)};
                if (std::memcmp(was, now, sizeof now)) {
                    if (was[0] != descriptor) aspect::note_ui_scene_change(descriptor);  // (the layouts after it logged)
                    std::memcpy(was, now, sizeof now);
                    const GamePadSceneKind k = gamepad_scene_kind(descriptor);
                    LOG("[display] game UI: scene %08X (%s) routing %u controller %u chart %d; menu %d (the tablet shows the "
                        "%s)", descriptor, k == GamePadSceneKind::Menu ? "menu" : k == GamePadSceneKind::Baton
                        ? "Wind Waker" : k == GamePadSceneKind::Switch ? "switch" : k == GamePadSceneKind::Other ? "other"
                        : "unknown", routing, controller, chart, int(state.menu),
                        state.tablet_menu ? "GamePad picture; the save screen is open" : "GamePad picture");
                }
            }
            // Opt-in evidence for scripted menu/cutscene captures; no image measurements.
            static const bool trace = getenv("WWHD_TEST_GAMEPAD_UI_TRACE") != nullptr;
            if (trace) {
                static uint32_t previous = ~0u, previousRouting = ~0u, previousController = ~0u;
                static bool previousMenu = false, previousBaton = false, previousTouchMenu = false;
                if (descriptor != previous || routing != previousRouting || controller != previousController || state.menu != previousMenu ||
                    state.baton != previousBaton || state.touch_menu != previousTouchMenu) {
                    LOG("[display] GamePad UI: state=%08X routing=%u controller=%u menu=%d baton=%d off-tv=%d switching=%d touch-menu=%d bag=%d",
                        descriptor, routing, controller, state.menu, state.baton, state.off_tv, state.switching, state.touch_menu, bag);
                    previous = descriptor; previousRouting = routing; previousController = controller; previousMenu = state.menu;
                    previousBaton = state.baton; previousTouchMenu = state.touch_menu;
                }
            }
        }
    }
    display_gamepad_ui(state);
}
} // namespace gfx
