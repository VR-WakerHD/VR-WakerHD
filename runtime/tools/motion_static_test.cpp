// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// motion_static.h: still objects told from moving ones, with the game's own 32-bit view matrices far from the world's origin.
#include "gfx/vulkan/motion_static.h"
#include "vr/vr_math.h"
#include <cstdio>
#include <random>
#include <vector>
using namespace vr;
static int bad = 0, checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++bad; std::printf("FAIL %d: %s\n", __LINE__, #x); } } while (0)
struct M34 { float m[12]; };
// the game's look-at: 32-bit, from an eye and a centre 100 units ahead
static M34 view(const Pose& head) {
    const LookAt l = look_at(head, 100.0f);
    const Vec3 f = normalize(l.center - l.eye), s = normalize(cross(f, l.up)), u = cross(s, f);
    return {{s.x, s.y, s.z, -dot(s, l.eye), u.x, u.y, u.z, -dot(u, l.eye), -f.x, -f.y, -f.z, dot(f, l.eye)}};
}
static M34 mul(const M34& a, const M34& b) {
    M34 o;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 4; ++c)
            o.m[r * 4 + c] = a.m[r * 4] * b.m[c] + a.m[r * 4 + 1] * b.m[4 + c] + a.m[r * 4 + 2] * b.m[8 + c] + (c == 3 ? a.m[r * 4 + 3] : 0);
    return o;
}
static M34 world(Quat q, Vec3 at, float s) {
    const Vec3 x = rotate(q, {s, 0, 0}), y = rotate(q, {0, s, 0}), z = rotate(q, {0, 0, s});
    return {{x.x, y.x, z.x, at.x, x.y, y.y, z.y, at.y, x.z, y.z, z.z, at.z}};
}
static motion::Move camera(const Pose& cur, const Pose& prev) {
    motion::Move d;
    const Quat back = conjugate(normalize(prev.orientation)), turn = normalize(back * normalize(cur.orientation));
    const Vec3 x = rotate(turn, {1, 0, 0}), y = rotate(turn, {0, 1, 0}), z = rotate(turn, {0, 0, 1});
    const Vec3 t = rotate(back, cur.position - prev.position);
    const double r[9] = {x.x, y.x, z.x, x.y, y.y, z.y, x.z, y.z, z.z};
    std::copy(r, r + 9, d.r);
    d.t[0] = t.x, d.t[1] = t.y, d.t[2] = t.z;
    return d;
}
static Quat ypr(float y, float p, float r) {
    return normalize(Quat{0, std::sin(y / 2), 0, std::cos(y / 2)} * Quat{std::sin(p / 2), 0, 0, std::cos(p / 2)} *
                     Quat{0, 0, std::sin(r / 2), std::cos(r / 2)});
}
static motion::DrawData draw(const std::vector<float>& rows, uint32_t mesh = 0x10000000) {
    motion::DrawData d;
    d.add_ref(motion::Part::VertexBuffer, 0, mesh, 4096);
    d.add(motion::Part::VertexBlock, 1, rows.data(), uint32_t(rows.size() * 4));
    return d;
}
int main() {
    std::mt19937 g(3);
    std::uniform_real_distribution<float> U(-1, 1);
    const float deg = 3.14159265f / 180;
    int n = 0, still = 0, origin = 0, originStill = 0, moving = 0, missed = 0, wrong = 0;
    for (int k = 0; k < 60000; ++k) {
        const float yaw = U(g) * 3, pitch = U(g) * 0.6f;
        Pose prev, cur;
        prev.orientation = ypr(yaw, pitch, U(g) * 0.1f);
        cur.orientation = normalize(prev.orientation * ypr(U(g) * 5 * deg, U(g) * 4 * deg, U(g) * deg));
        prev.position = {-203101.0f + U(g) * 5000, 430.0f + U(g) * 100, 316218.0f + U(g) * 5000};
        cur.position = prev.position + Vec3{U(g) * 15, U(g) * 3, U(g) * 15};
        const motion::Move cam = camera(cur, prev);
        const M34 vp = view(prev), vc = view(cur);
        const float proj[16] = {1.2f, 0, 0.2f, 0, 0, 1.1f, 0.1f, 0, 0, 0, -1.0001f, -3, 0, 0, -1, 0};
        auto block = [&](const M34& v, const std::vector<M34>& w, Vec3 light) {
            std::vector<float> b(proj, proj + 16);
            for (const M34& m : w) { const M34 mv = mul(v, m); b.insert(b.end(), mv.m, mv.m + 12); }
            const M34 nrm = mul(v, w[0]);  // a normal matrix: no place
            for (int r = 0; r < 3; ++r) { b.insert(b.end(), nrm.m + r * 4, nrm.m + r * 4 + 3); b.push_back(0); }
            for (int r = 0; r < 3; ++r) b.push_back(v.m[r * 4] * light.x + v.m[r * 4 + 1] * light.y + v.m[r * 4 + 2] * light.z);
            b.push_back(1);
            return b;
        };
        const Vec3 at = cur.position + Vec3{U(g) * 4000, U(g) * 300, U(g) * 4000};
        const Quat q = ypr(U(g) * 3, U(g), U(g));
        const M34 w = world(q, at, 0.5f + (U(g) + 1)), id = world({}, {}, 1);
        const Vec3 light = normalize(Vec3{0.3f, 0.8f, 0.2f});
        motion::Move d;
        ++n;
        still += motion::implied_move(draw(block(vp, {w}, light)), draw(block(vc, {w}, light)), d) == motion::Change::Camera &&
                 motion::is_camera(d, cam);
        // an island's mesh in world coordinates: its matrix is the view itself, 3.7e5 units from the origin
        ++origin;
        originStill += motion::implied_move(draw(block(vp, {id}, light)), draw(block(vc, {id}, light)), d) == motion::Change::Camera &&
                       motion::is_camera(d, cam);
        // moved half a unit or more, or turned half a degree or more, in the frame
        const bool turned = k & 1;
        const Vec3 dir = normalize(Vec3{U(g), U(g), U(g) + 0.01f});
        const M34 w0 = turned ? world(normalize(q * ypr(0.5f * deg + (U(g) + 1) * 3 * deg, 0, 0)), at, 1)
                              : world(q, at + dir * (1.0f + (U(g) + 1) * 10), 1);
        ++moving;
        const M34 w1 = world(q, at, 1);
        missed += motion::implied_move(draw(block(vp, {w0}, light)), draw(block(vc, {w1}, light)), d) == motion::Change::Camera &&
                  motion::is_camera(d, cam);
        // one joint of two moves
        wrong += motion::implied_move(draw(block(vp, {w, w0}, light)), draw(block(vc, {w, w1}, light)), d) == motion::Change::Camera;
    }
    std::printf("still objects found still: %d of %d; islands: %d of %d; moving taken for still: %d of %d; a moving joint missed: %d\n",
                still, n, originStill, origin, missed, moving, wrong);
    CHECK(still > n * 0.98);
    CHECK(originStill > origin * 0.95);
    CHECK(missed == 0);
    CHECK(wrong == 0);
    // a changed row nobody knows, another mesh, a mesh that changed
    Pose a, b;
    b.orientation = ypr(2 * deg, 0, 0);
    b.position = {1, 0, 0};
    const M34 w = world({}, {0, 0, -300}, 1), pa = mul(view(a), w), pb = mul(view(b), w);
    std::vector<float> ra(pa.m, pa.m + 12), rb(pb.m, pb.m + 12);
    motion::Move d;
    CHECK(motion::implied_move(draw(ra), draw(rb), d) == motion::Change::Camera && motion::is_camera(d, camera(b, a)));
    CHECK(!motion::is_camera(d, motion::Move{}));
    CHECK(motion::implied_move(draw(ra), draw(ra), d) == motion::Change::None);
    CHECK(motion::implied_move(draw(ra), draw(rb, 0x20000000), d) == motion::Change::Unknown);
    ra.insert(ra.end(), {0.1f, 0.5f, 0, 0}), rb.insert(rb.end(), {0.2f, 0.5f, 0, 0});
    CHECK(motion::implied_move(draw(ra), draw(rb), d) == motion::Change::Unknown);
    std::printf("%d checks, %d failed\n", checks, bad);
    return bad != 0;
}
