// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// VR's copy of a treasure chart on the handheld GamePad (2026-12-09, the owner: "a copied overlay on to our tablet with
// the X button to close", "it should always be the full treasure map", "only draw treasure charts ... we just want the
// charts", "for all charts"). The HD game draws a chart as TreMap_00 (the sea map menu's left panel, about 130 pixels
// across): its paper (P_TreMapBase_00), four drawing layers (P_DummyTreMap_00..03) given the chart's sea square's
// pictures by the MapPattern animation (frame = square - 1: r<square, 2 hex digits>_col_0..3), and its treasure mark
// (P_TreasureMark_00 with P_TreasureMarkColor_00) where the game places it. This composes the same chart from the same
// pictures of the game's 2D pack (mods/game_layouts.h, read on the player's machine), large and sharp, the chart alone
// on a plain ground, for the device's screen (vulkan/vr_handheld_draw.cpp). Game memory is only read.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "aspect.h"

namespace vr::chart_copy {

// (game thread) the sea map menu's selected chart (its map screen +0xAC), -1 when there is none to read
int selected_chart();
// (game thread) the chart's entry in the game's chart table (findChart 02687A64: the scene's coordinator +0x218, its
// table +0x17C of +0x174 entries, the entry whose byte 2 is index + 1): its sea square (byte 0, 1..49) and kind (byte 3)
bool chart_square(int index, int& square, int& kind);
// (game thread) start composing the chart of that square with the live parts the game drew (aspect::chart_live) on a
// worker thread; the picture replaces the last one when done. False when the square is out of range
bool compose(int index, int square, const aspect::ChartLive& live);

// the composed picture: RGBA, display-encoded (sRGB) values, rows top-down, the screen's shape (16:9)
constexpr uint32_t kWidth = 1536, kHeight = 864;
struct Picture { std::vector<uint8_t> rgba; uint64_t generation = 0, request = 0; };  // request: the compose() it answers
// the live parts of the chart the game drew (aspect::ChartLive): the treasure mark's place in the chart's 200 x 200 units
// (centre 0, +y up), whether it is shown, and the drawing layers' alpha factor (1: as the layout has them)
struct Live { float markX = 0, markY = 0; bool mark = false; float layers = 1; };
// (pure, any thread; vr_chart_compose.cpp) the chart of `square` (1..49) into rgba (kWidth x kHeight): the paper, the four
// drawing layers of the square, the treasure mark; the parts drawn counted, the ones not drawn named in `errors`
int compose_picture(int square, const Live& live, std::vector<uint8_t>& rgba, std::string& errors);
// (render thread) the latest picture when newer than `have`: copied into out. False otherwise
bool latest(Picture& out, uint64_t have);
// the generation of the last picture finished (0: none yet)
uint64_t ready_generation();
// the newest compose() asked for (a picture answering an older one is not the chart now open)
uint64_t requested();

}  // namespace vr::chart_copy
