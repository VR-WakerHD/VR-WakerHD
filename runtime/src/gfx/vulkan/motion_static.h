// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// Whether a draw stood still in the world since the previous frame (docs/VR_FRAME_SYNTHESIS.md, "Only what moves"): its
// vertex data then differs by the camera's move alone, and the frame synthesis export gives its pixels that motion from
// the scene depth (vr::framesynth::camera_fill), so the motion pass need not draw it again.
//
// The vertex shaders take model-to-view matrices (three rows of four, row-major, p_view = M p). For a still object
// M_prev = D M_cur with one D for the whole frame: the current view's space to the previous one's. implied_move finds the
// D of the draw's first changed matrix and wants every other changed byte explained by the same D: another such matrix, or
// a view-space point or direction (lights). Anything else (an animated joint, a scrolling texture's matrix, a mesh that
// changed, a layout not known here) is not still, and the draw stays in the pass. Whether D is the camera's is asked at the
// frame's end, when the frame's camera is known (is_camera). Pure logic (motion_static_test).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "motion_store.h"

namespace motion {

struct Move {
    double r[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // row-major
    double t[3] = {0, 0, 0};
    double farOff = 0;  // (not "far": a windows.h macro) the matrix's distance from the camera: how exact t can be (32-bit floats, a world of 3e5 units)
};

// how a draw's data changed
enum class Change : uint8_t { None, Camera, Unknown };

namespace still {
// the game sets its view from an eye and a point 100 units ahead in 32-bit world coordinates (steps of 0.03 at 3e5
// units), so its view turns up to a few 1e-4 radians off the head's; 1.2e-3 is half a pixel at the picture's centre
constexpr double kTurn = 1.2e-3;
// a shift in game units (a unit: about 1 cm; 32-bit world coordinates step by 0.03 at 3e5 units, a matrix's place sums a
// few of them), and a share of `farOff`
constexpr double kShift = 0.12, kShiftFar = 1.5e-6;

inline bool load(const uint8_t* at, float* v, int n) {
    std::memcpy(v, at, size_t(n) * 4);
    for (int i = 0; i < n; ++i)
        if (!std::isfinite(v[i]) || std::fabs(v[i]) > 1e9f) return false;
    return true;
}
// D = P C^-1 for two 3x4 matrices; false where C is singular or D is not a rotation and a shift
inline bool solve(const float* p, const float* c, Move& d) {
    const double a = c[0], b = c[1], e = c[2], f = c[4], g = c[5], h = c[6], i = c[8], j = c[9], k = c[10];
    const double det = a * (g * k - h * j) - b * (f * k - h * i) + e * (f * j - g * i);
    double size = 0;
    for (int n : {0, 1, 2, 4, 5, 6, 8, 9, 10}) size = std::max(size, std::fabs(double(c[n])));
    if (!(size > 1e-6) || !(std::fabs(det) > 1e-4 * size * size * size)) return false;
    const double inv[9] = {(g * k - h * j) / det, (e * j - b * k) / det, (b * h - e * g) / det,
                           (h * i - f * k) / det, (a * k - e * i) / det, (e * f - a * h) / det,
                           (f * j - g * i) / det, (b * i - a * j) / det, (a * g - b * f) / det};
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 3; ++col) {
            d.r[row * 3 + col] = 0;
            for (int n = 0; n < 3; ++n) d.r[row * 3 + col] += double(p[row * 4 + n]) * inv[n * 3 + col];
        }
    for (int x = 0; x < 3; ++x)
        for (int y = x; y < 3; ++y) {
            double dot = 0;
            for (int n = 0; n < 3; ++n) dot += d.r[x * 3 + n] * d.r[y * 3 + n];
            if (std::fabs(dot - (x == y)) > 2e-3) return false;
        }
    // (a head turns well under 25 degrees in a frame; a mirror's trace is at most 1)
    if (!(d.r[0] + d.r[4] + d.r[8] > 1 + 2 * 0.9)) return false;
    d.farOff = std::sqrt(double(c[3]) * c[3] + double(c[7]) * c[7] + double(c[11]) * c[11]);
    for (int row = 0; row < 3; ++row)
        d.t[row] = double(p[row * 4 + 3]) - (d.r[row * 3] * c[3] + d.r[row * 3 + 1] * c[7] + d.r[row * 3 + 2] * c[11]);
    return true;
}
inline bool same(const Move& a, const Move& b) {
    double turn = 0, shift = 0;
    for (int i = 0; i < 9; ++i) turn = std::max(turn, std::fabs(a.r[i] - b.r[i]));
    for (int i = 0; i < 3; ++i) shift = std::max(shift, std::fabs(a.t[i] - b.t[i]));
    return turn < kTurn && shift < kShift + kShiftFar * std::max(a.farOff, b.farOff);
}
// a view-space point (w 1 or anything unchanged) or direction, stored as one row
inline bool vector_moved(const float* p, const float* c, const Move& d) {
    if (std::memcmp(&p[3], &c[3], 4)) return false;
    double point = 0, dir = 0, len = 0;
    for (int row = 0; row < 3; ++row) {
        const double v = d.r[row * 3] * c[0] + d.r[row * 3 + 1] * c[1] + d.r[row * 3 + 2] * c[2];
        dir = std::max(dir, std::fabs(double(p[row]) - v));
        point = std::max(point, std::fabs(double(p[row]) - v - d.t[row]));
        len = std::max(len, std::fabs(double(c[row])));
    }
    return dir < kTurn * std::max(len, 1e-3) || point < kShift + (kTurn + kShiftFar) * len;
}
// a normal matrix: three rows whose rotation part turns with D and whose fourth column did not change
inline bool normals_turned(const float* p, const float* c, const Move& d) {
    double off = 0, size = 0;
    for (int row = 0; row < 3; ++row) {
        if (std::memcmp(&p[row * 4 + 3], &c[row * 4 + 3], 4)) return false;
        for (int col = 0; col < 3; ++col) {
            const double v = d.r[row * 3] * c[col] + d.r[row * 3 + 1] * c[4 + col] + d.r[row * 3 + 2] * c[8 + col];
            off = std::max(off, std::fabs(double(p[row * 4 + col]) - v));
            size = std::max(size, std::fabs(double(c[row * 4 + col])));
        }
    }
    return size > 1e-6 && off < kTurn * size;
}
}  // namespace still

// one uniform block's bytes, both frames': every changed 16-byte row explained by `d` (found here where `found` is false)
inline bool block_moved(const uint8_t* prev, const uint8_t* cur, size_t size, Move& d, bool& found) {
    const size_t rows = size / 16;
    if (std::memcmp(prev + rows * 16, cur + rows * 16, size - rows * 16)) return false;
    size_t done = 0;  // the rows before it are explained
    for (size_t i = 0; i < rows; ++i) {
        if (i < done || !std::memcmp(prev + i * 16, cur + i * 16, 16)) continue;
        // the matrix may begin up to two rows before its first changed one (a row a turn leaves as it is)
        bool ok = false;
        for (size_t back = 0; back < 3 && !ok; ++back) {
            if (i < done + back || i - back + 3 > rows) continue;
            float p[12], c[12];
            if (!still::load(prev + (i - back) * 16, p, 12) || !still::load(cur + (i - back) * 16, c, 12)) continue;
            Move m;
            if (still::solve(p, c, m)) {
                // (a normal matrix has no place: it cannot give the shift, only follow)
                const bool placed = p[3] != c[3] || p[7] != c[7] || p[11] != c[11];
                if (!found && placed) d = m, found = ok = true;
                else if (found) ok = still::same(m, d) || still::normals_turned(p, c, d);
            } else if (found) {
                ok = still::normals_turned(p, c, d);
            }
            if (ok) done = i - back + 3;
        }
        float p[4], c[4];
        if (!ok && found && still::load(prev + i * 16, p, 4) && still::load(cur + i * 16, c, 4) && still::vector_moved(p, c, d))
            ok = true, done = i + 1;
        if (!ok) return false;
    }
    return true;
}

// a draw's vertex data of both frames
inline Change implied_move(const DrawData& prev, const DrawData& cur, Move& d) {
    if (prev.pieces.size() != cur.pieces.size()) return Change::Unknown;
    bool found = false, changed = false;
    // (the uniform blocks before the support block: the matrices are in them, and what is in a row on its own needs D)
    for (const Part part : {Part::VertexBuffer, Part::VertexBlock, Part::VertexSupport})
        for (const DrawData::Piece& c : cur.pieces) {
            if (c.part != part) continue;
            const DrawData::Piece* p = prev.find(c.part, c.slot);
            if (!p || p->size != c.size || p->referred() != c.referred()) return Change::Unknown;
            if (c.referred()) {
                if (p->guestAddr != c.guestAddr) return Change::Unknown;
                continue;
            }
            const uint8_t* pb = prev.bytes.data() + p->offset;
            const uint8_t* cb = cur.bytes.data() + c.offset;
            if (!std::memcmp(pb, cb, c.size)) continue;
            if (part == Part::VertexBuffer || !block_moved(pb, cb, c.size, d, found)) return Change::Unknown;
            changed = true;
        }
    return !changed ? Change::None : found ? Change::Camera : Change::Unknown;
}

inline bool is_camera(const Move& draw, const Move& camera) { return still::same(draw, camera); }

}  // namespace motion
