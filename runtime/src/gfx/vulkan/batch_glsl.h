// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// A vertex shader's batched variant (issue #1, docs/VR_PERFORMANCE.md "Batched same-state runs"): its translated GLSL,
// rewritten so that one instanced draw draws a run of the guest's draws that differ only in the addresses of some of
// its uniform blocks (the grass: one draw per tuft, each with its own matrix block). Like the multiview variant
// (multiview_glsl.h) it changes declarations only:
//   - each batched block `uniformBlockVS<i> { vec4 uf_blockVS<i>[n]; }` becomes an array of the run's pieces, one per
//     instance, and its name a macro indexing it by gl_InstanceIndex
//     (`#define uf_blockVS1 uf_blockVS1_in[gl_InstanceIndex].v`);
//   - the support block `ufBlock` (registers and the guest blocks' entries the translator remapped into it) likewise,
//     when its entries come from a batched block: its members a struct, the block an array of it, each member's name
//     a macro (`#define uf_remappedVS ufBlock_in[gl_InstanceIndex].uf_remappedVS`);
//   - the guest's instance ID reads 0, as it did in each of the run's draws (one instance each).
// Every use in the code stays as the translator wrote it, so each instance computes exactly what its draw did.
#pragma once
#include <cstdint>
#include <string>

namespace gfxvk::vk::batch {

// upper bound on the instances (pieces) of one draw of a variant; the device's uniform range may lower it
constexpr uint32_t kMaxPieces = 256;

// Input: which blocks are per piece. Output (filled by rewrite): the array length and each block's per-piece stride.
struct Variant {
    uint32_t blocks = 0;          // in: bit i set = guest vertex uniform block i differs per piece
    bool support = false;         // in: the support block differs per piece too
    uint32_t supportBytes = 0;    // in: that block's size in bytes (std140, multiple of 16) = its per-piece stride
    uint32_t pieces = 0;          // out: element count given to every per-piece array
    uint32_t vec4s[16] = {};      // out: per-piece stride of each per-piece guest block, in vec4s
};

// Rewrites `glsl` into `out`. maxRange is the device's maxUniformBufferRange (all pieces of one block must fit in one
// binding). Returns false, with a reason in *why when given, if the source does not have the expected layout.
bool rewrite(const std::string& glsl, Variant& variant, uint32_t maxRange, std::string& out, std::string* why = nullptr);

// ---- piece-indexed runs (gfx/draw_batch.h Pieces: the weather's and particles' quads joined into one draw, each
// quad with its own pixel-shader uniform blocks). The vertex shader's variant passes the piece each vertex belongs to
// (its vertex number over the run's vertices per piece: each piece's vertices follow the one before's) to the pixel
// shader as a flat varying `ww_piece` at a location neither uses; the pixel shader's variant makes each per-piece
// block an array of the run's pieces indexed by it (`#define uf_blockPS2 uf_blockPS2_in[ww_piece].v`), each piece
// the block's register size (std140 vec4s). Every use in the code stays as the translator wrote it
struct PieceVariant {
    uint32_t blocks = 0;        // bit i: the stage's uniform buffer i is per piece
    uint32_t vec4s[16] = {};    // each per-piece block's size in vec4s (a piece's stride)
    uint32_t capacity = 0;      // the array size every per-piece block is given
    // the support block (ufBlock) per piece: the shader reads a per-piece block's entries remapped into it (the
    // translator's remapped uniform mode); an array of supportPieces, each the block's std140 size
    bool support = false;
    uint32_t supportPieces = 0;
};
// the first location after every `layout(location = N)` in both shaders: the piece's varying
uint32_t piece_location(const std::string& vs, const std::string& ps);
// the vertex shader's: its own per-piece blocks (layout) indexed by its vertex's piece, and (pixel: the pixel shader has
// per-piece blocks) the piece passed on at `location`
bool rewrite_pieces_vertex(const std::string& glsl, uint32_t verticesPerPiece, PieceVariant& layout, bool pixel,
                           uint32_t location, std::string& out, std::string* why = nullptr);
bool rewrite_pieces_pixel(const std::string& glsl, PieceVariant& variant, uint32_t location, std::string& out,
                          std::string* why = nullptr);

}  // namespace gfxvk::vk::batch
