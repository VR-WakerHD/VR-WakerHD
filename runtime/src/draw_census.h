// SPDX-License-Identifier: MPL-2.0
// (diagnostics, 2026-11-25, the owner: "why are the draws per frame so high?") what the game's draws per frame are, by
// the draw list being painted when each is issued. j3d_draw_guard.cpp brackets every J3DDrawBuffer walk (drawHead,
// drawTail) with OP_DRAW_CENSUS (the list's slot in the game's draw lists, g_dComIfG_gameInfo + 0x5D40..0x5E3F, or
// another buffer); the render thread (gx2_core.cpp execute_op) counts each OP_DRAW / OP_DRAW_INDEXED against the list
// open then (outside any list: the sea, effects, 2D, the weather's quads), and every 10 s logs the draws per frame,
// largest first: "[draws] (10 s) ...". Counted as the game issues them, before the renderer joins any (the Vulkan
// figure "eye 0's draws per frame" is after). The marker changes nothing drawn: every run of draws goes on across it.
#pragma once
#include <cstdint>

namespace draw_census {

// the marker's word: kList | slot offset (from g_dComIfG_gameInfo), kOther (another J3D buffer), 0 (the list ended)
constexpr uint32_t kList = 0x10000, kOther = 0x1FFFF;
// the game's thread: the marker's word for a J3DDrawBuffer about to be walked
uint32_t list_word(uint32_t buffer);
// the render thread, in the order the ops are executed
void marker(uint32_t word);
void draw(bool weather);
void swap();
// the game's thread (2026-11-25, the first census: 1,100 to 1,930 a frame outside the game's lists in the slow spots):
// a list's walk begins / ends (j3d_draw_guard.cpp), a draw or display list call the game makes (GX2Draw*,
// GX2CallDisplayList: `lr` its return address, `sp` the caller's stack, for the three callers above it), a swap. Those
// outside any list are counted by their callers; every 10 s "[draws] (10 s) outside the lists, by caller: ..."
// (off unless WWHD_DRAW_CALLERS=1: its lock and stack walk at every draw cost the game thread time)
void guest_list(bool open);
// (any thread) every draw and display list call the game has made so far (always counted: one increment), for the
// load Auto Mode watches at half the rate (interp.cpp auto_rate_after_step)
uint64_t game_calls();
void guest_draw(bool displayList, uint32_t lr, uint32_t sp);
void guest_swap();
// (tests) a slot's name, e.g. "the islands and rooms (BG, opaque)"; nullptr for one not named
const char* slot_name(uint32_t offset);

}  // namespace draw_census
