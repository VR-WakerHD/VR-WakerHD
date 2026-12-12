// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// Batched same-state runs (issue #1, docs/VR_PERFORMANCE.md "Batched same-state runs"): what gx2 hands the renderer
// for a run of draws that differ only in the addresses of some vertex-shader uniform blocks (the grass draws one tuft
// a draw, each with its own matrix block). gx2 holds such a run (gx2_core.cpp, held_*) and gives it to the renderer as
// one draw with `instances` = its pieces and draw_batch::current() set; the renderer draws it as one instanced draw
// (gfx/vulkan/draw.cpp, batch_*) and sets consumed(), or leaves consumed() false without drawing anything, and gx2
// then draws the pieces one by one as before. Render thread only.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace draw_batch {

constexpr uint32_t kMaxPieces = 1024;  // a held run is given to the renderer at this many (it draws chunks)
struct Batch {
    uint32_t count = 0;         // pieces (the run's draws)
    uint32_t blocks = 0;        // bit i: vertex-shader uniform block i's address differs between the pieces
    uint32_t addrs[kMaxPieces][16];  // each piece's vertex-shader uniform block addresses (register word 0 of each)
};
// the run the renderer's draw is for; null for an ordinary draw
extern thread_local const Batch* t_current;
inline const Batch*& current() { return t_current; }
// the renderer drew current() (set by the renderer; cleared by gx2 before each run)
extern thread_local bool t_consumed;
inline bool& consumed() { return t_consumed; }
// the renderer: may a draw with these registers start a held run (its pieces are drawn on this thread, in order,
// from these registers)? Null: no renderer batches
using CanHold = bool (*)(const uint32_t* regs);
extern CanHold g_canHold;
inline CanHold& can_hold() { return g_canHold; }
// the run switches (WWHD_VK_BATCH_RUNS, WWHD_VK_INDEX_RUNS): "0" turns one off, any other value on; unset: on, except
// in the decomp fast build (its draws are native packets; no translated draws to join there)
inline bool switch_on(const char* name) {
    const char* e = std::getenv(name);
    if (e && *e) return std::strcmp(e, "0") != 0;
#if defined(WWHD_DECOMP_FAST)
    return false;
#else
    return true;
#endif
}

// ---- piece-indexed runs (2026-12-03, docs/VR_PERFORMANCE.md "Weather quads"): a run of the weather's or the game's
// particles' quads gx2 joined into one draw (gx2_core.cpp weather_flush: each quad's vertices one after another,
// verticesPerPiece apart) whose pixel-shader uniform blocks differ from quad to quad (the particles' colour block, PS
// block 2: ~966 of ~978 particle draws a frame drawn one by one, the owner's log). gx2 copies each per-piece block's
// pieces one after another (each `stride` bytes, the register's size rounded to 16) into a scratch ring, `capacity`
// strides, and points the block's registers at them; the renderer draws it with the shaders' piece variants
// (vk::batch::rewrite_pieces_*) and sets consumed(), or leaves consumed() false without drawing, and gx2 draws the
// quads one by one with their own blocks as before. Render thread only
struct Pieces {
    uint32_t count = 0;             // pieces (quads) in the draw
    uint32_t verticesPerPiece = 0;  // each piece's vertices in the joined buffer
    uint32_t blocks = 0;            // bit i: pixel-shader uniform block i is per piece
    uint32_t stride[16] = {};       // each per-piece block's piece stride (bytes, a multiple of 16)
    // (and the vertex shader's: the particles' own vertex block 4, E7FC, changes with each quad as their colour does)
    uint32_t vsBlocks = 0;          // bit i: vertex-shader uniform block i is per piece
    uint32_t vsStride[16] = {};
    uint32_t capacity = 0;          // pieces each per-piece block's registers hold (its size: capacity * stride)
};
// the pieces a draw may hold for blocks of this largest stride: within 16 KiB (every device's smallest uniform range)
inline uint32_t pieces_capacity(uint32_t largestStride) {
    if (!largestStride) return 0;
    const uint32_t n = 16384 / largestStride;
    return n < 256 ? n : 256;
}
// the piece-indexed run the renderer's draw is for; null for an ordinary draw (consumed() as for a held run)
inline const Pieces*& pieces() {
    static thread_local const Pieces* p = nullptr;
    return p;
}

}  // namespace draw_batch
