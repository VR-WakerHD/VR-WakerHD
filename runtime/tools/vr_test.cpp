// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// VR calculations without a headset (runtime/src/vr/*.h): OpenXR <-> game conversion, projections,
// configuration parsing, bindings, locomotion, arm IK reach, swing detection and the swept blade.
#include "interp_pacing.h"
#include "vr/vr_arm.h"
#include "vr/vr_runtime_slow.h"
#include "vr/vr_baton.h"
#include "vr/vr_tracking.h"
#include "vr/vr_ui.h"
#include "vr/vr_wrist_hud.h"
#include "vr/vr_laser.h"
#include "vr/vr_test_env.h"
#include "vr/vr_bow.h"
#include "vr/vr_sword.h"
#include "vr/vr_bindings.h"
#include "vr/vr_upscale.h"
#include "vr/vr_framesynth.h"
#include "vr/vr_camera.h"
#include "vr/vr_head.h"
#include "vr/vr_config.h"
#include "vr/vr_body_estimate.h"
#include "vr/vr_ik.h"
#include "vr/vr_locomotion.h"
#include "vr/vr_math.h"
#include "vr/vr_settings_file.h"
#include <filesystem>
#include "vr/vr_swing.h"
#include "vr/vr_sword_motion.h"
#include "vr/vr_head_keep.h"
#include "vr/vr_item_wheel.h"
#include "vr/vr_sail_view.h"
#include "vr/vr_bud_view.h"
#include "vr/vr_handheld.h"
#include "vr/vr_god_hands.h"
#include "vr/vr_handheld_skin.h"
#include "vpad_touch.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <utility>

using namespace vr;

static int failures = 0;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); \
            failures++;                                                  \
        }                                                                \
    } while (0)

static bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }
static bool near(Vec3 a, Vec3 b, float eps = 1e-4f) { return length(a - b) <= eps; }

static void test_conversion() {
    // forward in OpenXR (-Z) is the game heading's direction; heading 0 faces +Z
    WorldMapping m;
    m.unitsPerMetre = 100;
    CHECK(near(to_game_dir(m, {0, 0, -1}), {0, 0, 1}));
    CHECK(near(to_game_dir(m, {1, 0, 0}), heading_right(0)));
    CHECK(near(to_game_dir(m, {0, 1, 0}), {0, 1, 0}));
    m.heading = kPi / 2;  // facing +X
    CHECK(near(to_game_dir(m, {0, 0, -1}), {1, 0, 0}));
    CHECK(near(to_game_dir(m, {1, 0, 0}), heading_right(kPi / 2)));
    // points: anchor + scaled offset from the calibrated origin
    m.anchor = {500, 100, -300};
    m.origin = {0.2f, 1.6f, 0.1f};
    CHECK(near(to_game_point(m, m.origin), m.anchor));
    CHECK(near(to_game_point(m, m.origin + Vec3{0, 0, -1}), m.anchor + Vec3{100, 0, 0}, 1e-3f));
    CHECK(near(to_game_point(m, m.origin + Vec3{0, 0.5f, 0}), m.anchor + Vec3{0, 50, 0}, 1e-3f));
    const Vec3 p{0.7f, 1.1f, -0.4f};
    CHECK(near(to_xr_point(m, to_game_point(m, p)), p, 1e-4f));
    // orientation: a head turned 90 degrees left in OpenXR looks to the game heading + 90 degrees
    m.heading = 0;
    const Quat left = yaw_quat(kPi / 2);
    CHECK(near(rotate(to_game_orientation(m, left), {0, 0, -1}), heading_dir(kPi / 2)));
    CHECK(near(yaw_of(left), kPi / 2));
    CHECK(near(yaw_of(remove_yaw(left * axis_angle({1, 0, 0}, 0.3f))), 0, 1e-4f));
    // look rotation: the inverse of look_at's directions, for any orientation
    CHECK(angle_between(look_rotation({0, 0, -1}, {0, 1, 0}), Quat{}) < 1e-3f);
    for (const Quat q : {axis_angle({0, 1, 0}, 2.5f), axis_angle(normalize(Vec3{1, 2, -0.5f}), -1.1f),
                         axis_angle({1, 0, 0}, 3.1f), axis_angle({0, 0, 1}, 1.6f)}) {
        const Quat r = look_rotation(rotate(q, {0, 0, -1}), rotate(q, {0, 1, 0}));
        CHECK(angle_between(r, q) < 1e-3f);
    }
    // look-at the game camera takes
    const LookAt la = look_at(Pose{{}, {1, 2, 3}}, 100);
    CHECK(near(la.eye, {1, 2, 3}) && near(la.center, {1, 2, -97}) && near(la.up, {0, 1, 0}));
    // pose composition and inverse
    const Pose a{axis_angle({0, 1, 0}, 0.4f), {1, 2, 3}}, b{axis_angle({1, 0, 0}, -0.2f), {0.5f, 0, -1}};
    const Pose ab = compose(a, b);
    CHECK(near(transform(ab, {0.3f, 0.2f, 0.1f}), transform(a, transform(b, {0.3f, 0.2f, 0.1f}))));
    CHECK(near(transform(compose(inverse(a), a), {4, 5, 6}), {4, 5, 6}));
}

static void test_angles() {
    CHECK(radians_to_s16(0) == 0);
    CHECK(radians_to_s16(kPi / 2) == 0x4000);
    CHECK(radians_to_s16(-kPi / 2) == int16_t(0xC000));
    CHECK(radians_to_s16(3 * kPi / 2) == int16_t(0xC000));  // wraps
    CHECK(near(s16_to_radians(0x2000), kPi / 4));
    CHECK(near(wrap_radians(3 * kPi), kPi, 1e-4f) || near(wrap_radians(3 * kPi), -kPi, 1e-4f));
    CHECK(near(game_heading(heading_dir(1.0f)), 1.0f));
}

static void test_projection() {
    // a typical asymmetric eye: the edges of its field of view land on the edges of the picture
    const Fov f{-0.95f, 0.75f, 0.85f, -0.9f};
    const ProjectionXY p = projection_xy(f);
    const float z = -2.0f;
    CHECK(near(ndc_x(p, {std::tan(f.right) * -z, 0, z}), 1.0f));
    CHECK(near(ndc_x(p, {std::tan(f.left) * -z, 0, z}), -1.0f));
    CHECK(near(ndc_y(p, {0, std::tan(f.up) * -z, z}), 1.0f));
    CHECK(near(ndc_y(p, {0, std::tan(f.down) * -z, z}), -1.0f));
    // symmetric: no shift column
    const ProjectionXY s = projection_xy(Fov{-0.8f, 0.8f, 0.7f, -0.7f});
    CHECK(near(s.p2, 0) && near(s.p6, 0));
    // union of the two eyes, and the game's fovy / aspect for it
    const Fov l{-0.95f, 0.75f, 0.85f, -0.9f}, r{-0.75f, 0.95f, 0.85f, -0.9f};
    const Fov u = symmetric_union(l, r);
    CHECK(near(u.left, -0.95f) && near(u.right, 0.95f) && near(u.up, 0.9f) && near(u.down, -0.9f));
    CHECK(near(fovy_degrees(u), 2 * 0.9f * 180 / kPi, 1e-3f));
    CHECK(near(fov_aspect(u), std::tan(0.95f) / std::tan(0.9f)));
    // each eye submitted as its own field of view: the part of the symmetric image that shows it, exactly
    for (const Fov& eye : {l, r}) {
        const FovCrop c = fov_crop(u, eye, 3400, 3468);
        CHECK(c.width > 0 && c.width < 3400 && c.height > 0 && c.height < 3468);  // (up 0.85 of the union's 0.9)
        CHECK(c.fov.left <= eye.left + 1e-6f && c.fov.right >= eye.right - 1e-6f);   // covers it (outward rounding)
        CHECK(c.fov.up >= eye.up - 1e-6f && c.fov.down <= eye.down + 1e-6f);
        CHECK(near(c.fov.left, eye.left, 1e-3f) && near(c.fov.right, eye.right, 1e-3f));  // within a pixel
        CHECK(near(c.fov.up, eye.up, 1e-3f) && near(c.fov.down, eye.down, 1e-3f));
        CHECK(c.y + c.height == 3468);  // down -0.9: the union's bottom
        // the reported field of view is that of the pixels: tangents linear across the image
        const float t0 = std::tan(u.left), t1 = std::tan(u.right);
        CHECK(near(std::tan(c.fov.left), t0 + (t1 - t0) * float(c.x) / 3400.0f, 1e-5f));
        CHECK(near(std::tan(c.fov.right), t0 + (t1 - t0) * float(c.x + c.width) / 3400.0f, 1e-5f));
    }
    CHECK(fov_crop(u, l, 3400, 3468).x == 0 && fov_crop(u, r, 3400, 3468).x + fov_crop(u, r, 3400, 3468).width == 3400);
    // the same field of view: the whole image
    const FovCrop whole = fov_crop(u, u, 100, 80);
    CHECK(whole.x == 0 && whole.y == 0 && whole.width == 100 && whole.height == 80);
    // the margin (vr::fov_margin): drawn wider on every side, each eye submitted with the margin beyond its own field of
    // view, so there is picture past the lens's edges (no edge of the eye's crop at the image's edge any more)
    const float m = 5.0f * kPi / 180.0f;
    const Fov wide = widen(u, m);
    CHECK(near(wide.left, u.left - m) && near(wide.right, u.right + m) && near(wide.up, u.up + m) && near(wide.down, u.down - m));
    for (const Fov& eye : {l, r}) {
        const FovCrop plain = fov_crop(wide, eye, 3400, 3468), margin = fov_crop(wide, widen(eye, m), 3400, 3468);
        CHECK(plain.x > 0 && plain.x + plain.width < 3400 && plain.y + plain.height < 3468);  // the eye's own: inside
        CHECK(margin.width > plain.width && margin.height > plain.height);
        CHECK(near(margin.fov.left, eye.left - m, 1e-3f) && near(margin.fov.down, eye.down - m, 1e-3f));
    }
    CHECK(widen(Fov{-1.5f, 1.5f, 1.5f, -1.5f}, 1.0f).right < 1.5708f);  // (never 90 degrees or more)
}

// the shield mirrored onto the other hand: flipped on the axis that is neither its face (across the body: the crest
// turned to the body) nor its up (upside down)
static void test_shield_flip() {
    CHECK(mirror_flip_axis(0, 1) == 2 && mirror_flip_axis(2, 1) == 0 && mirror_flip_axis(1, 2) == 0);
    CHECK(mirror_flip_axis(1, 1) != 1);  // a degenerate up: still not the face
    // the up axis: the one most along world +Y, never the face
    CHECK(up_axis(Quat{}, 0) == 1 && up_axis(Quat{}, 1) != 1);
    CHECK(up_axis(axis_angle({1, 0, 0}, kPi / 2), 0) == 2);  // its z turned up
}

// the shield in the off hand turned by its controller (docs/VR_HELD_ITEMS.md, "The shield's orientation")
static void test_shield_orientation() {
    // its axes from the game's poses: face the most outward, top the most up of the others, with their signs; a few
    // odd poses (an attack's swing of the hand) do not change them
    ShieldAxes a = shield_axes({0.1f, -25.0f, 3.0f}, {2.0f, 4.0f, 27.0f});
    CHECK(a.valid() && a.face == 1 && a.faceSign < 0 && a.top == 2 && a.topSign > 0 && a.side() == 0);
    a = shield_axes(Vec3{0.1f, -25.0f, 3.0f} + Vec3{0.9f, 0.1f, -0.9f} * 3, Vec3{2.0f, 4.0f, 27.0f} + Vec3{0, 1, -1} * 3);
    CHECK(a.face == 1 && a.faceSign < 0 && a.top == 2 && a.topSign > 0);
    a = shield_axes({0, 0, 5}, {0, 5, 0});  // its top competing with its face: the face first
    CHECK(a.face == 2 && a.top == 1);
    // a rotation with the face and top where asked, for every axis choice and sign
    for (int face = 0; face < 3; ++face)
        for (int top = 0; top < 3; ++top) {
            if (face == top) continue;
            for (float fs : {-1.0f, 1.0f})
                for (float ts : {-1.0f, 1.0f}) {
                    ShieldAxes s;
                    s.face = face; s.top = top; s.faceSign = fs; s.topSign = ts;
                    const Vec3 f = normalize(Vec3{0.3f, -0.2f, 0.9f}), t = normalize(Vec3{0.1f, 1.0f, 0.3f});
                    const Quat q = shield_rotation(s, f, t);
                    auto e = [](int i, float sign) { return Vec3{i == 0 ? sign : 0, i == 1 ? sign : 0, i == 2 ? sign : 0}; };
                    CHECK(near(length(Vec3{q.x, q.y, q.z}) * length(Vec3{q.x, q.y, q.z}) + q.w * q.w, 1.0f, 1e-3f));
                    CHECK(near(rotate(q, e(face, fs)), f, 1e-3f));
                    const Vec3 tPerp = normalize(t - f * dot(t, f));
                    CHECK(near(rotate(q, e(top, ts)), tPerp, 1e-3f));
                    // the hand behind the face mirrored: only its component across the face changes
                    const Vec3 local{0.4f, -1.5f, 2.5f}, m = mirror_across_face(local, s);
                    for (int i = 0; i < 3; ++i) {
                        const float l = i == 0 ? local.x : i == 1 ? local.y : local.z, mi = i == 0 ? m.x : i == 1 ? m.y : m.z;
                        CHECK(near(mi, i == s.side() ? -l : l));
                    }
                }
        }
    // the left hand held level, fist forward: the face out to the left (away from the body), the top up; in the
    // right hand out to the right
    WorldMapping map;
    map.unitsPerMetre = 100;
    ShieldAxes s;
    s.face = 1; s.faceSign = -1; s.top = 2; s.topSign = 1;
    {
        const Quat q = shield_rotation(s, to_game_dir(map, shield_face_in_grip(0)), to_game_dir(map, shield_top_in_grip()));
        CHECK(near(rotate(q, {0, -1, 0}), heading_right(0) * -1.0f, 1e-3f));
        CHECK(near(rotate(q, {0, 0, 1}), {0, 1, 0}, 1e-3f));
        CHECK(near(rotate(q, {0, -1, 0}) * -1.0f,
                   to_game_dir(map, shield_face_in_grip(1)), 1e-3f));
    }
    // deterministic for a pose and continuous through every wrist turn: a full roll of the wrist, held level, pointed
    // straight up and straight down, and turned over past vertical. Each small turn of the controller turns the shield
    // as much and no more (a flip is a jump), and its face stays out of the back of the hand, its top up through the fist
    auto shield_for = [&](Quat grip) {
        return shield_rotation(s, to_game_dir(map, rotate(grip, shield_face_in_grip(0))),
                               to_game_dir(map, rotate(grip, shield_top_in_grip())));
    };
    for (const Quat base : {Quat{}, axis_angle({1, 0, 0}, kPi / 2), axis_angle({1, 0, 0}, -kPi / 2),
                            axis_angle({0, 1, 0}, 2.0f) * axis_angle({1, 0, 0}, 1.2f)})
        for (const Vec3 axis : {Vec3{0, 0, -1}, Vec3{1, 0, 0}, Vec3{0, 1, 0}}) {
            Quat prev = shield_for(base);
            const float stepAngle = 2 * kPi / 180;
            for (int i = 1; i <= 360; ++i) {
                const Quat grip = normalize(base * axis_angle(axis, stepAngle * float(i)));
                const Quat q = shield_for(grip);
                CHECK(angle_between(q, prev) < stepAngle + 1e-3f);
                CHECK(near(rotate(q, {0, -1, 0}), to_game_dir(map, rotate(grip, {-1, 0, 0})), 1e-3f));
                CHECK(near(rotate(q, {0, 0, 1}), to_game_dir(map, rotate(grip, {0, 1, 0})), 1e-3f));
                prev = q;
            }
        }
}

// conducting with the Wind Waker (vr_baton.h, docs/VR_WIND_WAKER.md)
static void test_baton() {
    {  // faster beats (2026-11-29): minimum-jerk moves of the wand's hand, 30 reads a second
        auto play = [](std::vector<Vec3> to) {  // (x, y, seconds)
            Baton b;
            BatonInput in;
            in.conducting = in.haveHead = in.swapHands = in.tracked[0] = in.tracked[1] = true;
            in.noteHand = 1;
            in.dt = 1.0f / 30.0f;
            in.head = {0, 1.6f, 0};
            const Vec3 c{0.2f, 1.2f, -0.4f};
            in.hand[0] = {-0.2f, 1.2f, -0.3f};
            in.hand[1] = c;
            for (int i = 0; i < 31; ++i) b.update(in);
            std::string notes;
            BatonDir last = BatonDir::None;
            Vec3 at{};
            for (const Vec3& p : to) {
                const int n = std::max(1, int(p.z * 30.0f + 0.5f));
                for (int i = 1; i <= n; ++i) {
                    const float t = float(i) / float(n), m = t * t * t * (10 - 15 * t + 6 * t * t);
                    in.hand[1] = c + Vec3{at.x + (p.x - at.x) * m, at.y + (p.y - at.y) * m, 0};
                    const BatonDir d = b.update(in).dir[1];
                    if (d != last) notes += std::string(baton_dir_name(d)) + " ";
                    last = d;
                }
                at = p;
            }
            return notes;
        };
        CHECK(play({{0, -0.3f, 0.3f}, {0.06f, -0.18f, 0.1f}, {0.38f, 0.02f, 0.25f}}) == "down right ");  // round to the side
        CHECK(play({{0, -0.3f, 0.3f}, {-0.06f, -0.18f, 0.1f}, {-0.38f, 0.02f, 0.25f}}) == "down left ");
        CHECK(play({{0, 0.5f, 0.3f}, {0, 0, 0.35f}, {0, 0, 0.5f}}) == "up - ");  // back to the middle
        CHECK(play({{0, 0.5f, 0.3f}, {0, -0.35f, 0.35f}}) == "up - down ");
        CHECK(play({{0.2f, 0, 0.15f}, {-0.06f, 0, 0.2f}, {-0.06f, 0, 0.5f}}).find("left") == std::string::npos);
        for (int side = 0; side < 2; ++side) {  // the beat's bands: in half as far as out, either hand
            const float in = side ? -1.0f : 1.0f, c = side ? 0.2f : -0.2f;
            auto at = [&](float u) {
                BatonBeatZones z;
                return z.update(true, {c + in * u, 0, 0}, true, {}, 0, 0.12f, side);
            };
            CHECK(at(0.06f) == BatonDir::None && at(0.08f) == (side ? BatonDir::Left : BatonDir::Right));
            CHECK(at(-0.13f) == BatonDir::None && at(-0.15f) == (side ? BatonDir::Right : BatonDir::Left));
        }
    }
    using D = BatonDir;
    // one source's direction: none in the dead zone, each of the four, an exact diagonal to the side, hysteresis
    {
        BatonFilter f;
        CHECK(f.update(0.3f, 0.2f, 0.5f, 0.35f) == D::None);  // drift
        CHECK(f.update(0, 0.6f, 0.5f, 0.35f) == D::Up);
        CHECK(f.update(0, 0.4f, 0.5f, 0.35f) == D::Up);      // eased back, still beyond its exit: held
        CHECK(f.update(0, 0.3f, 0.5f, 0.35f) == D::None);    // released
        CHECK(f.update(0, -0.7f, 0.5f, 0.35f) == D::Down);
        f.dir = D::None;
        CHECK(f.update(-0.8f, 0, 0.5f, 0.35f) == D::Left);
        f.dir = D::None;
        CHECK(f.update(0.8f, 0, 0.5f, 0.35f) == D::Right);
        f.dir = D::None;
        CHECK(f.update(0.6f, 0.6f, 0.5f, 0.35f) == D::Right);   // an exact diagonal: to the side, always
        f.dir = D::None;
        CHECK(f.update(-0.6f, -0.6f, 0.5f, 0.35f) == D::Left);
        // along a diagonal a held direction stays until the other axis is clearly larger
        f.dir = D::None;
        CHECK(f.update(0, 0.8f, 0.5f, 0.35f) == D::Up);
        CHECK(f.update(0.7f, 0.65f, 0.5f, 0.35f) == D::Up);     // the side a little larger: still up
        CHECK(f.update(0.9f, 0.6f, 0.5f, 0.35f) == D::Right);   // a quarter larger: turned
        CHECK(f.update(-0.8f, 0, 0.5f, 0.35f) == D::Left);      // straight across to the other side
        CHECK(f.update(NAN, 0, 0.5f, 0.35f) == D::None);
        float x = 9, y = 9;
        baton_stick(D::Up, x, y);
        CHECK(x == 0 && y == 1);
        baton_stick(D::Left, x, y);
        CHECK(x == -1 && y == 0);
        baton_stick(D::None, x, y);
        CHECK(x == 0 && y == 0);
    }
    // a hand: held out from where it settled when conducting began, in the head's heading of that moment
    {
        const float dt = 0.1f, r = 0.12f;
        BatonHand h;
        // H(pos): one read 0.1 s after the last; settle(pos): still there long enough for its centre
        auto H = [&](Vec3 p, float yaw = 0, bool recentre = false) { return h.update(true, p, yaw, r, recentre, dt); };
        auto settle = [&](BatonHand& hand, Vec3 p, float yaw) {
            for (int i = 0; i < 5; ++i) CHECK(hand.update(true, p, yaw, r, false, dt) == D::None);
            CHECK(hand.centred());
        };
        const Vec3 c{0.2f, 1.1f, -0.3f};
        // still moving (coming forward from the item wheel): no centre, no direction, however far it goes
        CHECK(H(c + Vec3{0, 0.3f, 0}) == D::None);
        for (int i = 1; i <= 6; ++i) CHECK(H(c + Vec3{0, 0.3f - 0.05f * float(i), 0}) == D::None && !h.centred());
        settle(h, c, 0);  // at rest: centred where it rests
        CHECK(H(c + Vec3{0.01f, -0.02f, 0.015f}) == D::None);  // jitter
        CHECK(H(c + Vec3{0, 0.05f, 0}) == D::None);
        CHECK(H(c + Vec3{0, 0.13f, 0}) == D::Up);
        CHECK(H(c + Vec3{0, 0.11f, 0}) == D::Up);   // within its radius, beyond its exit (90 %)
        CHECK(H(c + Vec3{0, 0.05f, 0}) == D::None); // back: neutral
        CHECK(H(c + Vec3{0, 0.14f, 0}) == D::Up);   // the same direction again
        CHECK(H(c + Vec3{0, 0.02f, 0}) == D::None);
        CHECK(H(c + Vec3{0, -0.15f, 0}) == D::Down);
        CHECK(H(c + Vec3{-0.02f, 0, 0}) == D::None);
        CHECK(H(c + Vec3{-0.15f, 0, 0}) == D::Left);
        CHECK(H(c) == D::None);
        CHECK(H(c + Vec3{0.15f, 0, 0}) == D::Right);
        // the neutral circle and its four quadrants: a diagonal reach counts once it leaves the circle, though
        // neither axis alone reaches the radius (down and to the right had given nothing)
        CHECK(H(c) == D::None);
        CHECK(H(c + Vec3{0.05f, -0.09f, 0}) == D::None);   // 10.3 cm out: inside the circle (its centre follows the rest)
        CHECK(H(c + Vec3{0.07f, -0.11f, 0}) == D::Down);   // 13 cm out, mostly down
        CHECK(H(c) == D::None);
        CHECK(H(c + Vec3{0.11f, -0.07f, 0}) == D::Right);  // 13 cm out, mostly to the right
        CHECK(H(c + Vec3{0.11f, -0.12f, 0}) == D::Right);  // past the diagonal, not clearly: still right
        CHECK(H(c + Vec3{0.08f, -0.13f, 0}) == D::Down);   // clearly down now
        CHECK(H(c + Vec3{-0.09f, -0.09f, 0}) == D::Down);  // round to the lower left diagonal: the held axis keeps it
        CHECK(H(c) == D::None);
        CHECK(H(c + Vec3{-0.10f, -0.09f, 0}) == D::Left);  // from neutral: the larger axis
        CHECK(H(c) == D::None);
        CHECK(H(c + Vec3{0.15f, 0, 0}) == D::Right);
        CHECK(H(c + Vec3{0.15f, 0, -0.2f}) == D::Right);       // forward and back: no direction
        CHECK(H(c + Vec3{0.15f, 0, -0.2f}, 1.2f) == D::Right); // the head turned since: what the hand means is the same
        // reads within one frame (no time between them) neither settle nor unsettle it
        CHECK(h.update(true, c + Vec3{0.15f, 0, -0.2f}, 0, r, false, 0) == D::Right);
        // tracking lost: nothing; tracked again far from the centre: it settles there first, no note
        CHECK(h.update(false, c, 0, r, false, dt) == D::None && !h.centred());
        CHECK(H(c + Vec3{0, 0.3f, 0}) == D::None);
        settle(h, c + Vec3{0, 0.3f, 0}, 0);
        CHECK(H(c + Vec3{0, 0.32f, 0}) == D::None);  // from the new centre
        CHECK(H(c + Vec3{0, 0.3f + 0.13f, 0}) == D::Up);
        // a jump of the pose (a tracking glitch): settled again where it landed, no note
        CHECK(H(c + Vec3{0.5f, 0.9f, 0}) == D::None && !h.centred());
        settle(h, c + Vec3{0.5f, 0.9f, 0}, 0);
        CHECK(H(c + Vec3{0.5f, 0.9f + 0.13f, 0}) == D::Up);
        // a recentre: settled again
        CHECK(H(c + Vec3{0.5f, 0.9f + 0.13f, 0}, 0, true) == D::None && !h.centred());
        // the beat's hand: left or right only
        BatonHand b;
        settle(b, c, 0);
        CHECK(b.update(true, c + Vec3{0, 0.15f, 0}, 0, r, false, dt, true) == D::None);
        CHECK(b.update(true, c + Vec3{0.1f, 0.2f, 0}, 0, r, false, dt, true) == D::None);  // not yet out to the side
        CHECK(b.update(true, c + Vec3{0.14f, 0.2f, 0}, 0, r, false, dt, true) == D::Right); // up does not hold it back
        // a centre taken facing left (yaw +90 degrees, forward -X): its right is -Z, its left +Z
        BatonHand t;
        settle(t, c, kPi / 2);
        CHECK(t.update(true, c + Vec3{0, 0, -0.15f}, kPi / 2, r, false, dt) == D::Right);
        CHECK(t.update(true, c, 0, r, false, dt) == D::None);
        CHECK(t.update(true, c + Vec3{0, 0, 0.15f}, 0, r, false, dt) == D::Left);  // a later head heading changes nothing
    }
    // the notes from the right hand (the wand's, BatonInput::noteHand 1), the beat from the left; its zone mirrored:
    // the right note out at 3 cm, the left at 3 too
    {
        Baton b;
        BatonInput in;
        in.dt = 0.1f;
        in.noteHand = 1;
        const Vec3 lc{-0.2f, 1.1f, -0.3f}, rc{0.2f, 1.1f, -0.3f};
        in.haveHead = true;
        in.head = Vec3{0, 1.5f, -0.1f};  // (the beat hand's bands: BatonBeatZones)
        in.tracked[0] = in.tracked[1] = true;
        in.hand[0] = lc;
        in.hand[1] = rc;
        in.conducting = true;
        BatonOutput o;
        for (int i = 0; i < 6; ++i) o = b.update(in);
        CHECK(o.dir[0] == D::None && o.dir[1] == D::None);
        in.hand[1] = rc + Vec3{0.12f, 0, 0};
        o = b.update(in);
        CHECK(o.dir[0] == D::Right && o.dir[1] == D::None);  // a note, not the beat
        in.hand[1] = rc;
        for (int i = 0; i < 4; ++i) o = b.update(in);  // (a note is held kFlickHold at least)
        CHECK(o.dir[0] == D::None);
        in.hand[1] = rc + Vec3{-0.07f, 0, 0};  // 7 cm inward: not yet (10.2)
        o = b.update(in);
        CHECK(o.dir[0] == D::None);
        in.hand[1] = rc + Vec3{-0.12f, 0, 0};
        o = b.update(in);
        CHECK(o.dir[0] == D::Left);
        in.hand[1] = rc + Vec3{0, -0.12f, 0};
        o = b.update(in);
        CHECK(o.dir[0] == D::Down);
        in.hand[1] = rc;
        for (int i = 0; i < 4; ++i) o = b.update(in);  // (a note is held kFlickHold at least)
        in.hand[0] = lc + Vec3{-0.16f, 0, 0};  // the left hand out past its middle band: the beat (3/4)
        o = b.update(in);
        CHECK(o.dir[1] == D::Left && o.dir[0] == D::None);
    }
    // the middle follows the resting hand: a hand that drifts 6 cm while no direction is held still comes back to the
    // middle where it now rests, and a flick from there gives its direction (BatonHand::kFollow)
    {
        BatonHand t;
        const Vec3 c0{0.2f, 1.1f, -0.3f};
        const float dt = 0.1f;
        for (int i = 0; i < 6; ++i) t.update(true, c0, 0, 0.09f, false, dt);
        CHECK(t.centred());
        for (int i = 1; i <= 30; ++i) t.update(true, c0 + Vec3{0.002f * float(i), 0, 0}, 0, 0.09f, false, dt);  // drifts 6 cm
        const Vec3 rest = c0 + Vec3{0.06f, 0, 0};
        for (int i = 0; i < 40; ++i) t.update(true, rest, 0, 0.09f, false, dt);
        CHECK(length(t.offset()) < 0.01f);  // the middle where it rests now
        CHECK(t.update(true, rest + Vec3{0, 0.12f, 0}, 0, 0.09f, false, dt) == D::Up);
        CHECK(t.update(true, rest + Vec3{0.01f, 0.01f, 0}, 0, 0.09f, false, dt) == D::None);  // back near it: the middle
    }
    // the wand hand's middle held (BatonInput::middle): no direction from it, wherever it is; let go, its direction again
    {
        Baton b;
        BatonInput in;
        in.dt = 0.1f;
        in.noteHand = 1;
        const Vec3 lc{-0.2f, 1.1f, -0.3f}, rc{0.2f, 1.1f, -0.3f};
        in.haveHead = true;
        in.head = Vec3{0, 1.5f, -0.1f};  // (the beat hand's bands: BatonBeatZones)
        in.tracked[0] = in.tracked[1] = true;
        in.hand[0] = lc;
        in.hand[1] = rc;
        in.conducting = true;
        BatonOutput o;
        for (int i = 0; i < 6; ++i) o = b.update(in);
        in.hand[1] = rc + Vec3{0.15f, 0, 0};
        o = b.update(in);
        CHECK(o.dir[0] == D::Right);
        in.middle[1] = true;
        o = b.update(in);
        CHECK(o.dir[0] == D::None && o.handDir[0] == D::None);
        in.middle[1] = false;
        o = b.update(in);
        CHECK(o.dir[0] == D::Right);
    }
    // a direction held with the hand still for BatonHand::kRestTime: the middle is taken there (the hand had rested
    // 18-30 cm below a middle taken with the wand raised, "down" held for good); a move on from there gives directions
    {
        BatonHand t;
        const Vec3 c0{0.2f, 1.1f, -0.3f};
        const float dt = 0.1f;
        for (int i = 0; i < 6; ++i) t.update(true, c0, 0, 0.09f, false, dt);
        CHECK(t.centred());
        const Vec3 low = c0 + Vec3{0, -0.2f, 0};
        CHECK(t.update(true, c0 + Vec3{0, -0.1f, 0}, 0, 0.09f, false, dt) == D::Down);
        CHECK(t.update(true, low, 0, 0.09f, false, dt) == D::Down);
        for (int i = 0; i < 5; ++i) CHECK(t.update(true, low, 0, 0.09f, false, dt) == D::Down);  // half a second: still down
        for (int i = 0; i < 25; ++i) CHECK(t.update(true, low, 0, 0.09f, false, dt) == D::Down);  // 3 s: still down (a
        // note held two beats, a big pose held)
        D last = D::Down;
        for (int i = 0; i < 12 && t.rests() == 0; ++i) last = t.update(true, low, 0, 0.09f, false, dt);
        CHECK(last == D::None && t.rests() == 1);  // 4 s still: the middle is here now
        CHECK(t.update(true, low + Vec3{0.12f, 0, 0}, 0, 0.09f, false, dt) == D::Right);
    }
    // the wand's strokes (BatonHand, flicks on): 8 cm of continuous movement any way gives that way, a wrist's flick or
    // a whole arm's move alike; 6 cm gives nothing; coming straight back gives the middle, never the opposite note,
    // unless it goes on past the middle's zone; back and to one side gives that side
    {
        BatonHand t;
        const Vec3 c0{0.2f, 1.1f, -0.3f};
        const float dt = 0.011f;  // (90 reads a second)
        auto go = [&](BatonHand& h, Vec3 from, Vec3 to, int n) {
            D d = D::None;
            for (int i = 1; i <= n; ++i) d = h.update(true, from + (to - from) * (float(i) / float(n)), 0, 0.102f, false, dt, false, {}, true);
            return d;
        };
        auto stay = [&](BatonHand& h, Vec3 at, int n) {
            D d = D::None;
            for (int i = 0; i < n; ++i) d = h.update(true, at, 0, 0.102f, false, dt, false, {}, true);
            return d;
        };
        stay(t, c0, 40);
        CHECK(t.centred());
        // 6 cm up: nothing; on to 9 cm: up, held while the hand stays there
        CHECK(go(t, c0, c0 + Vec3{0, 0.06f, 0}, 12) == D::None);
        CHECK(go(t, c0 + Vec3{0, 0.06f, 0}, c0 + Vec3{0, 0.09f, 0}, 6) == D::Up);
        CHECK(stay(t, c0 + Vec3{0, 0.09f, 0}, 60) == D::Up);
        // straight back down from a held Up (2026-12-05, Wind God's Aria's Up, Up, Down): down once it has gone a
        // stroke's 8 cm, though it stops at the middle
        bool sawDown = false;
        for (int i = 1; i <= 18; ++i) {
            const D d = t.update(true, c0 + Vec3{0, 0.09f - 0.005f * float(i), 0}, 0, 0.102f, false, dt, false, {}, true);
            sawDown = sawDown || d == D::Down;
        }
        CHECK(sawDown && stay(t, c0, 40) == D::Down);
        // and straight back up from that Down, 9 cm: the middle, not up (a way back from a Down is unchanged: Earth God's
        // Lyric's Down, Down, Middle)
        go(t, c0, c0 + Vec3{0, 0.09f, 0}, 18);
        CHECK(stay(t, c0 + Vec3{0, 0.09f, 0}, 40) == D::None);
        go(t, c0 + Vec3{0, 0.09f, 0}, c0, 18);
        stay(t, c0, 40);
        // a quick 9 cm flick in towards the body: left; out: right
        CHECK(go(t, c0, c0 + Vec3{-0.09f, 0, 0}, 4) == D::Left);
        stay(t, c0 + Vec3{-0.09f, 0, 0}, 30);
        go(t, c0 + Vec3{-0.09f, 0, 0}, c0, 4);
        CHECK(stay(t, c0, 40) == D::None);
        CHECK(go(t, c0, c0 + Vec3{0.09f, 0, 0}, 4) == D::Right);
        stay(t, c0 + Vec3{0.09f, 0, 0}, 30);
        go(t, c0 + Vec3{0.09f, 0, 0}, c0, 4);
        CHECK(stay(t, c0, 40) == D::None);
        // up 10 cm, then over to the left and down a little (up to left): left
        CHECK(go(t, c0, c0 + Vec3{0, 0.10f, 0}, 10) == D::Up);
        CHECK(go(t, c0 + Vec3{0, 0.10f, 0}, c0 + Vec3{-0.10f, 0.03f, 0}, 12) == D::Left);
        // up then straight down through the middle and 11 cm past it: down
        BatonHand u;
        stay(u, c0, 40);
        CHECK(go(u, c0, c0 + Vec3{0, 0.12f, 0}, 10) == D::Up);
        CHECK(go(u, c0 + Vec3{0, 0.12f, 0}, c0 + Vec3{0, -0.11f, 0}, 18) == D::Down);  // (past the 10.2 cm zone)
        // a slow move: 9 cm right at 0.1 m/s (0.9 s): right
        BatonHand q;
        stay(q, c0, 40);
        CHECK(go(q, c0, c0 + Vec3{0.09f, 0, 0}, 82) == D::Right);
        // slower still, 9 cm up at 0.06 m/s with a 0.1 s pause half-way: up
        BatonHand g;
        stay(g, c0, 40);
        go(g, c0, c0 + Vec3{0, 0.045f, 0}, 68);
        stay(g, c0 + Vec3{0, 0.045f, 0}, 9);
        CHECK(go(g, c0 + Vec3{0, 0.045f, 0}, c0 + Vec3{0, 0.09f, 0}, 68) == D::Up);
        // a creep (0.02 m/s, under the stroke's 0.05) of 9 cm: nothing
        BatonHand k;
        stay(k, c0, 40);
        CHECK(go(k, c0, c0 + Vec3{0.09f, 0, 0}, 410) == D::None && k.flicks() == 0);
    }
    // long arm motions (Wind Waker Test 5): whole-arm moves of 50 cm give their directions, a raise that sets off
    // sideways is up, a pose held 2 s stays, and the arm brought back roughly (13 cm off) to the middle is the middle
    {
        const float dt = 0.011f;
        const Vec3 c0{0.2f, 1.1f, -0.3f};
        auto settle = [&](BatonHand& h) { for (int i = 0; i < 40; ++i) h.update(true, c0, 0, 0.102f, false, dt, false, {}, true); };
        auto move = [&](BatonHand& h, Vec3 from, Vec3 to, int n) {
            D d = D::None;
            for (int i = 1; i <= n; ++i) d = h.update(true, from + (to - from) * (float(i) / float(n)), 0, 0.102f, false, dt, false, {}, true);
            return d;
        };
        auto hold = [&](BatonHand& h, Vec3 at, int n) {
            D d = D::None;
            for (int i = 0; i < n; ++i) d = h.update(true, at, 0, 0.102f, false, dt, false, {}, true);
            return d;
        };
        BatonHand a;
        settle(a);
        CHECK(a.centred());
        // the arm sets off outward fast (a flick right), then rises all the way: 10 cm out, then 50 cm up
        const Vec3 side = c0 + Vec3{0.10f, 0.02f, 0};
        const Vec3 top = c0 + Vec3{0.12f, 0.50f, 0};
        D d = move(a, c0, side, 6);
        d = move(a, side, top, 25);
        CHECK(d == D::Up);
        CHECK(hold(a, top, 180) == D::Up && a.rests() == 0);  // held 2 s: still up, the middle not moved
        // back down to about the middle, 13 cm off it, and held: the middle
        const Vec3 nearMid = c0 + Vec3{0.10f, -0.08f, 0};
        move(a, top, nearMid, 25);
        CHECK(hold(a, nearMid, 40) == D::None);
        CHECK(a.radius() > 0.12f);  // (the zone has grown with the moves)
        // up again all the way, then a swing straight back down that stops at the middle: Down (2026-12-05, Wind God's
        // Aria at the fast beat: the swing down from a whole-arm raise had read as the middle)
        const Vec3 high = c0 + Vec3{0.02f, 0.45f, 0};
        CHECK(move(a, nearMid, high, 25) == D::Up);
        CHECK(move(a, high, c0, 25) == D::Down);
        CHECK(hold(a, c0, 40) == D::Down);
        // from that Down a stroke out: the right sweep below gives its way
        move(a, c0, c0 + Vec3{0, 0.005f, 0}, 2);
        hold(a, c0 + Vec3{0, 0.005f, 0}, 20);
        // a long sweep out to the right, back, then down all the way
        const Vec3 right = c0 + Vec3{0.50f, 0.05f, 0};
        CHECK(move(a, c0, right, 25) == D::Right);
        hold(a, right, 30);
        move(a, right, c0, 25);
        CHECK(hold(a, c0, 40) == D::None);
        const Vec3 low = c0 + Vec3{-0.03f, -0.45f, 0};
        CHECK(move(a, c0, low, 25) == D::Down);
        CHECK(hold(a, low, 30) == D::Down);
        // across the body, left, from down: left
        const Vec3 across = c0 + Vec3{-0.45f, -0.05f, 0};
        CHECK(move(a, low, across, 30) == D::Left);
        // then small wrist flicks right after the big moves (the zone still grown): each plays, by its own measure
        hold(a, across, 30);
        move(a, across, c0, 25);
        CHECK(hold(a, c0, 40) == D::None);
        CHECK(a.radius() > 0.12f);
        CHECK(move(a, c0, c0 + Vec3{0, 0.09f, 0}, 16) == D::Up);  // 9 cm up at 0.5 m/s: a short stroke
        CHECK(hold(a, c0 + Vec3{0, 0.09f, 0}, 20) == D::Up);
        move(a, c0 + Vec3{0, 0.09f, 0}, c0, 16);
        CHECK(hold(a, c0, 40) == D::None);
        CHECK(move(a, c0, c0 + Vec3{0.09f, 0, 0}, 4) == D::Right);  // a quick 9 cm flick out
        hold(a, c0 + Vec3{0.09f, 0, 0}, 20);
        move(a, c0 + Vec3{0.09f, 0, 0}, c0, 4);
        CHECK(hold(a, c0, 40) == D::None);
        CHECK(move(a, c0, c0 + Vec3{-0.09f, 0, 0}, 16) == D::Left);  // 9 cm in towards the body
        // and a big swing again straight after: down
        move(a, c0 + Vec3{-0.09f, 0, 0}, c0, 16);
        hold(a, c0, 40);
        CHECK(move(a, c0, c0 + Vec3{0.02f, -0.45f, 0}, 25) == D::Down);
        // small pointer moves alone keep the set zone: a new hand, 6 cm moves, the zone 10.2 cm
        BatonHand p;
        settle(p);
        move(p, c0, c0 + Vec3{0.06f, 0, 0}, 20);
        hold(p, c0 + Vec3{0.06f, 0, 0}, 20);
        CHECK(p.radius() < 0.1025f);
    }
    // the hands swapped (BatonInput::swapHands), each keeping its calibration: the right hand (the wand's) gives the right
    // stick's channel, still with the wand's zone (3 cm); the left gives the left stick's, with the full reach
    {
        Baton b;
        BatonInput in;
        in.dt = 0.1f;
        in.noteHand = 1;
        in.swapHands = true;
        const Vec3 lc{-0.2f, 1.1f, -0.3f}, rc{0.2f, 1.1f, -0.3f};
        in.haveHead = true;
        in.head = Vec3{0, 1.5f, -0.1f};  // (the beat hand's bands: BatonBeatZones)
        in.tracked[0] = in.tracked[1] = true;
        in.hand[0] = lc;
        in.hand[1] = rc;
        in.conducting = true;
        BatonOutput o;
        for (int i = 0; i < 6; ++i) o = b.update(in);
        in.hand[1] = rc + Vec3{0.12f, 0, 0};
        o = b.update(in);
        CHECK(o.dir[1] == D::Right && o.dir[0] == D::None);  // the right hand: the right stick, at the wand's 10.2 cm
        in.hand[1] = rc;
        for (int i = 0; i < 4; ++i) o = b.update(in);  // (a note is held kFlickHold at least)
        in.hand[0] = lc + Vec3{-0.05f, 0, 0};  // the left hand 5 cm: not yet (its zone the full 12 cm)
        o = b.update(in);
        CHECK(o.dir[0] == D::None && o.dir[1] == D::None);
        in.hand[0] = lc + Vec3{-0.16f, 0, 0};
        o = b.update(in);
        CHECK(o.dir[0] == D::Left && o.dir[1] == D::None);  // the left hand: the left stick
    }
    // both channels: the stick wins over its hand, a neutral source never cancels the other, each side its own
    {
        Baton b;
        BatonInput in;
        in.dt = 0.1f;
        const Vec3 lc{-0.2f, 1.1f, -0.3f}, rc{0.2f, 1.1f, -0.3f};
        in.haveHead = true;
        in.head = Vec3{0, 1.5f, -0.1f};  // (the beat hand's bands: BatonBeatZones)
        in.tracked[0] = in.tracked[1] = true;
        in.hand[0] = lc;
        in.hand[1] = rc;
        BatonOutput o = b.update(in);  // not conducting: nothing, whatever the hands and sticks do
        CHECK(!b.conducting() && o.dir[0] == D::None && o.dir[1] == D::None && !o.started);
        in.stick[0][1] = 1;
        in.hand[0] = lc + Vec3{0, 0.2f, 0};
        o = b.update(in);
        CHECK(o.dir[0] == D::None && o.handDir[0] == D::None);
        in.stick[0][1] = 0;
        in.hand[0] = lc;
        in.conducting = true;
        o = b.update(in);  // conducting begins: the hands settle where they are
        CHECK(o.started && o.dir[0] == D::None && o.dir[1] == D::None);
        for (int i = 0; i < 5; ++i) o = b.update(in);
        CHECK(o.dir[0] == D::None && o.dir[1] == D::None);
        {
            Vec3 at;  // where the body faces while conducting: between the two hands' settled places
            CHECK(b.hands_centre(at) && length(at - (lc + rc) * 0.5f) < 1e-5f);
        }
        in.hand[0] = lc + Vec3{-0.04f, 0, 0};  // the left hand 4 cm to the left: not yet (a stroke registers from 5.1 cm)
        o = b.update(in);
        CHECK(o.handDir[0] == D::None);
        in.hand[0] = lc + Vec3{-0.12f, 0, 0};  // 12 cm: the left note (its zone 10.2 cm every side: kNoteShape, kNoteReachShare)
        o = b.update(in);
        CHECK(o.handDir[0] == D::Left);
        in.hand[0] = lc;
        for (int i = 0; i < 4; ++i) o = b.update(in);  // (a note is held kFlickHold at least)
        in.hand[0] = lc + Vec3{0.07f, 0, 0};  // 7 cm to the right: not yet (10.2, as its left)
        o = b.update(in);
        CHECK(o.handDir[0] == D::None);
        in.hand[0] = lc + Vec3{0.12f, 0, 0};
        o = b.update(in);
        CHECK(o.handDir[0] == D::Right);
        in.hand[0] = lc + Vec3{0, 0.12f, 0};  // up: its up at 10.2 cm
        o = b.update(in);
        CHECK(o.handDir[0] == D::Up);
        in.hand[0] = lc;
        in.hand[1] = rc;
        for (int i = 0; i < 4; ++i) o = b.update(in);  // (a note is held kFlickHold at least)
        CHECK(o.dir[0] == D::None && o.dir[1] == D::None);
        in.hand[0] = lc + Vec3{0, 0.15f, 0};  // the left hand up: the note
        o = b.update(in);
        CHECK(o.dir[0] == D::Up && o.handDir[0] == D::Up && o.dir[1] == D::None);  // the right side untouched
        in.stick[0][0] = -0.9f;  // the left stick left as well: the stick's direction
        o = b.update(in);
        CHECK(o.dir[0] == D::Left && o.stickDir[0] == D::Left && o.handDir[0] == D::Up);
        in.stick[0][0] = 0;  // the stick back to neutral: the hand's direction again (not cancelled)
        o = b.update(in);
        CHECK(o.dir[0] == D::Up);
        in.hand[0] = lc;  // the hand back too: neutral
        for (int i = 0; i < 4; ++i) o = b.update(in);  // (a note is held kFlickHold at least)
        CHECK(o.dir[0] == D::None);
        in.stick[0][1] = -0.8f;  // the stick down with the hand neutral: the stick's (the hand does not cancel it)
        o = b.update(in);
        CHECK(o.dir[0] == D::Down && o.handDir[0] == D::None);
        in.stick[0][1] = 0;
        in.stick[1][0] = 0.8f;  // the right stick right: the beat (6/4), the notes untouched
        o = b.update(in);
        CHECK(o.dir[1] == D::Right && o.dir[0] == D::None);
        in.stick[1][0] = 0;
        in.stick[1][1] = 0.9f;  // the right stick up: the C-stick up (the notes untouched)
        o = b.update(in);
        CHECK(o.dir[1] == D::Up && o.dir[0] == D::None);
        in.stick[1][1] = 0;
        in.hand[1] = rc + Vec3{-0.16f, 0, 0};  // the right hand in, across the body: the beat (3/4)
        o = b.update(in);
        CHECK(o.dir[1] == D::Left && o.dir[0] == D::None);
        in.tracked[1] = false;  // its tracking lost: the band it was in is kept
        o = b.update(in);
        CHECK(o.dir[1] == D::Left);
        in.tracked[1] = true;
        for (int i = 0; i < 6; ++i) o = b.update(in);  // tracked again, still there: still in that band
        CHECK(o.dir[1] == D::Left);
        // (BatonBeatZones) held in a band it stays, however long; back in the middle band: 4/4, and it stays there
        for (int i = 0; i < 100; ++i) o = b.update(in);
        CHECK(o.dir[1] == D::Left);
        in.hand[1] = rc + Vec3{-0.11f, 0, 0};  // 1 cm inside the middle band's edge: not yet (2 cm past it)
        o = b.update(in);
        CHECK(o.dir[1] == D::Left);
        in.hand[1] = rc + Vec3{0.16f, 0.2f, 0};  // out to its own side (up too: not read): the other beat (6/4)
        o = b.update(in);
        CHECK(o.dir[1] == D::Right);
        in.hand[1] = rc + Vec3{0.16f, -0.25f, 0};
        o = b.update(in);
        CHECK(o.dir[1] == D::Right);
        in.hand[1] = rc + Vec3{-0.3f, 0, 0};  // straight across to the far band
        o = b.update(in);
        CHECK(o.dir[1] == D::Left);
        in.hand[1] = rc;
        o = b.update(in);
        CHECK(o.dir[1] == D::None);
        // the hands switched off: only the sticks
        in.hands = false;
        in.hand[0] = lc + Vec3{0, 0.2f, 0};
        o = b.update(in);
        CHECK(o.dir[0] == D::None && o.handDir[0] == D::None);
        in.hands = true;
        // conducting ends: nothing; the next song settles the hands again where they are then
        in.conducting = false;
        o = b.update(in);
        CHECK(o.stopped && o.dir[0] == D::None && o.dir[1] == D::None);
        in.conducting = true;
        in.hand[0] = lc + Vec3{0, 0.4f, 0};
        o = b.update(in);
        CHECK(o.started && o.dir[0] == D::None);
        for (int i = 0; i < 5; ++i) o = b.update(in);
        CHECK(o.dir[0] == D::None);
        in.hand[0] = lc + Vec3{0, 0.4f, 0.0f} + Vec3{0.14f, 0, 0};
        o = b.update(in);
        CHECK(o.dir[0] == D::Right);
    }
    // the settings
    {
        Config c;
        CHECK(c.batonHands && near(c.batonHandReach, 0.12f));
        CHECK(from_kv(c, "vr.batonHands", "0") && !c.batonHands);
        CHECK(from_kv(c, "vr.batonHandReach", "0.9") && near(c.batonHandReach, 0.4f));  // clamped
    }
    // replacement texture packs: on by default, the VRAM budget automatic (0) by default, never negative
    {
        Config c;
        CHECK(c.texturePacks && from_kv(c, "vr.texturePacks", "0") && !c.texturePacks);
        CHECK(c.texturePackBudgetMB == 0 && from_kv(c, "vr.texturePackBudgetMB", "3072") && c.texturePackBudgetMB == 3072 &&
              from_kv(c, "vr.texturePackBudgetMB", "-5") && c.texturePackBudgetMB == 0);
    }
}

// the stick (docs/VR_HELD_ITEMS.md, "The stick"): held, tracked and swung as the sword, with its own attack
static void test_melee_items() {
    CHECK(melee_item(0x103) && melee_item(0x101));                            // the sword, a picked-up weapon
    for (uint16_t item : {0x100, 0x102, 0x104, 0x105, 0x108, 0x109}) CHECK(!melee_item(item));
    CHECK(melee_attack(0x103, 0) == 1 && melee_attack(0x103, 0x10000000) == 1);  // the sword's slash, always
    CHECK(melee_attack(0x101, 0x10000000) == 2);                              // the stick's own, from its actor
    CHECK(melee_attack(0x101, 0) == 0);                                       // its actor gone: no attack
    CHECK(melee_attack(0x100, 0x10000000) == 0 && melee_attack(0x108, 0) == 0);
    CHECK(swing_presses_do_button(0x101) && !swing_presses_do_button(0x103) && !swing_presses_do_button(0x100));  // A swings it, B throws it
}

// VR archery (vr_bow.h) and which hand holds, aims and uses each aimed item (vr_sword.h)
static void test_bow_and_hands() {
    // the hands: the grappling hook in the off hand, fired by its trigger; the bow in the sword hand, by no trigger
    CHECK(off_hand_item(kItemGrapplingHook) && off_hand_item(kItemHookshot) && off_hand_item(kItemBoomerang) &&
          !off_hand_item(0x27) && !off_hand_item(0x36));
    CHECK(fired_by_off_trigger(kItemGrapplingHook) && fired_by_off_trigger(kItemBoomerang) && !fired_by_off_trigger(kItemHookshot));
    CHECK(fired_by_both_triggers(kItemHookshot) && !fired_by_both_triggers(kItemGrapplingHook) && !fired_by_both_triggers(kItemBoomerang));
    // after a roll (2026-11-22, as the bow's fix): the hookshot and grappling hook in his hand take their trigger while he
    // stands (4), walks (6), is locked on (8, 9) or rolls (0x1E); the boomerang always; not in other actions (swimming,
    // climbing) nor for other items
    for (uint32_t proc : {4u, 5u, 6u, 7u, 8u, 9u, kProcFrontRoll}) {
        CHECK(trigger_raises_item(kItemHookshot, proc) && trigger_raises_item(kItemGrapplingHook, proc));
        CHECK(!trigger_raises_item(0x27, proc) && !trigger_raises_item(kItemDekuLeaf, proc));
    }
    for (uint32_t proc : {0u, 3u, 0x0Au, 0x37u, 0x68u, 0x78u})
        CHECK(!trigger_raises_item(kItemHookshot, proc) && !trigger_raises_item(kItemGrapplingHook, proc) &&
              trigger_raises_item(kItemBoomerang, proc));
    // out of the aim the button is tapped (pressed on alternate steps: fresh presses the game can take as a roll ends),
    // in the aim held; the bow has its own (g_bowRaise)
    for (uint16_t it : {kItemHookshot, kItemGrapplingHook, kItemBoomerang}) CHECK(taps_to_raise(it, false) && !taps_to_raise(it, true));
    CHECK(!taps_to_raise(0x27, false) && !taps_to_raise(kItemDekuLeaf, false));
    {
        int presses = 0, edges = 0;
        bool was = false;
        for (uint64_t st = 100; st < 110; ++st) {
            const bool p = tapped_press(true, st);
            presses += p;
            edges += p && !was;
            was = p;
        }
        CHECK(presses == 5 && edges == 5);  // tapping: a fresh press every other step
        for (uint64_t st = 0; st < 10; ++st) CHECK(tapped_press(false, st));  // held: every step
    }
    // the same physical hands in either handedness: the bow right, the hookshot and grappling hook left, the rest by it
    CHECK(fixed_item_side(0x27) == 1 && fixed_item_side(0x36) == 1 && fixed_item_side(kItemHookshot) == 0 &&
          fixed_item_side(kItemGrapplingHook) == 0 && fixed_item_side(kItemBoomerang) == 0 && fixed_item_side(0x33) == -1);
    CHECK(fixed_item_side(kItemDekuLeaf) == 0 && fired_by_left_trigger(kItemDekuLeaf) && fired_by_trigger(kItemDekuLeaf));
    CHECK(fired_by_left_trigger(kItemGrapplingHook) && fired_by_left_trigger(kItemBoomerang) && !fired_by_left_trigger(kItemHookshot));
    CHECK(!fired_by_trigger(0x27) && !fired_by_trigger(0x35) && !fired_by_trigger(0x36));
    CHECK(fired_by_trigger(kItemHookshot) && fired_by_trigger(kItemBoomerang) && fired_by_trigger(kItemGrapplingHook));
    CHECK(bow_in_hand(0x27) && bow_in_hand(0x35) && bow_in_hand(0x36) && !bow_in_hand(0x2F));
    // the bow: the hand at the bow puts the arrow on (the button held: drawn); either trigger shoots; the next arrow on
    // at the bow again, no sooner than kRenockSeconds
    BowMachine m;
    auto in = [](bool aiming, bool mainT, bool offT, float z, float dt = 0.011f, bool grip = true) {
        BowInput b;
        b.aiming = aiming;
        b.mainTrigger = mainT;
        b.offTrigger = offT;
        b.stringGrip = grip;
        b.bowHand = {0, 0, 0};
        b.stringHand = {0, 0, z};
        b.dt = dt;
        return b;
    };
    BowOutput o = m.update(in(true, false, false, 0.5f));
    CHECK(!o.onBow && !o.fire);                           // taken out: relaxed, no arrow
    CHECK(!m.update(in(true, true, false, 0.5f)).fire);   // a trigger with no arrow on: nothing
    m.update(in(true, false, false, 0.5f));
    o = m.update(in(true, false, false, 0.2f));
    CHECK(o.nocked && o.onBow);                           // the hand at the bow: on, drawn
    CHECK(m.update(in(true, false, false, 0.6f)).onBow);  // stays on, the hand moved away
    o = m.update(in(true, true, false, 0.6f));
    CHECK(o.fire && !o.onBow);                            // the sword hand's trigger: shot, relaxed
    m.update(in(true, false, false, 0.6f));
    CHECK(!m.update(in(true, false, false, 0.1f)).onBow); // at the bow again at once: not yet
    o = m.update(in(true, false, false, 0.1f, 0.6f));
    CHECK(o.nocked && o.onBow);                           // half a second later: the next arrow on
    CHECK(m.update(in(true, false, true, 0.1f)).fire);    // the off hand's trigger
    m.update(in(true, false, true, 0.1f, 0.6f));          // (on again, the trigger still held)
    CHECK(!m.update(in(true, false, true, 0.1f)).fire);   // held: no second shot
    CHECK(!m.update(in(false, false, false, 0.1f)).onBow);  // put away: reset
    CHECK(!m.update(in(true, true, false, 0.1f)).fire);   // up again with a trigger held: no shot
    // taking the string with the grip: none without it; let go drawn back: shot; let go at the bow: still on
    BowMachine g;
    CHECK(!g.update(in(true, false, false, 0.2f, 0.011f, false)).onBow);  // at the bow, the grip open: nothing
    CHECK(g.update(in(true, false, false, 0.2f, 0.6f, true)).nocked);     // squeezed at the bow: on
    BowOutput e = g.update(in(true, false, false, 0.2f, 0.011f, false));  // let go at the bow: not drawn, dropped
    CHECK(e.fire && e.drop && !e.onBow);
    CHECK(g.update(in(true, false, false, 0.2f, 0.6f, true)).nocked);     // the next arrow taken
    g.update(in(true, false, false, 0.5f, 0.011f, true));                 // drawn back
    BowOutput r = g.update(in(true, false, false, 0.5f, 0.011f, false));  // let go drawn back: shot
    CHECK(r.fire && !r.drop && !r.onBow);
    // a short pull from where the string was taken (kMinPullMetres) shoots too
    CHECK(g.update(in(true, false, false, 0.12f, 0.6f, true)).nocked);    // taken with the hands 0.12 m apart
    g.update(in(true, false, false, 0.21f, 0.011f, true));                // 9 cm back
    BowOutput sp = g.update(in(true, false, false, 0.21f, 0.011f, false));
    CHECK(sp.fire && !sp.drop);
}

// the Forsaken Fortress test environment's stage machine (docs/VR_TEST_ENVIRONMENT.md)
static void test_test_env() {
    using namespace vr::test_env;
    using vr::test_env::Action;
    const Facts title{false, false, false}, home{true, true, false}, busy{true, false, false}, fort{true, true, true};
    Machine m;
    Events none, enter, done, failed, reset, refill, leave;
    enter.enter = true;
    done.done = true;
    failed.failed = true;
    reset.reset = true;
    refill.refill = true;
    leave.exit = true;
    auto run = [&](const Facts& f, int frames) {  // frames with no events: the first action seen
        for (int i = 0; i < frames; ++i) {
            const Step s = m.update(f, none);
            if (s.action != Action::None) return s.action;
        }
        return Action::None;
    };
    // nothing happens in normal play, or on the title screen when asked
    CHECK(run(home, 100) == Action::None && m.phase == Phase::Off);
    CHECK(m.update(title, enter).action == Action::None && run(title, 100) == Action::None && m.phase == Phase::Off);
    // asked before a save is in play: entered once one is, after Link has been in control a while
    CHECK(run(busy, 100) == Action::None);
    CHECK(run(home, Machine::kSettleFrames - 1) == Action::None);
    CHECK(run(home, 2) == Action::Isolate && m.phase == Phase::SavingReturn);
    // the return state refused (a scene change): tried again later, at most kTries times, then abandoned
    CHECK(m.update(home, failed).action == Action::Abandon && m.phase == Phase::Off && m.wantEnter);
    CHECK(run(home, Machine::kSettleFrames + 1) == Action::Isolate);
    CHECK(m.update(home, done).action == Action::Warp && m.phase == Phase::Warping);
    // the stage change started: the stage counts only after it settles, in control in the fortress
    CHECK(m.update(home, done).action == Action::None && m.phase == Phase::Arriving);
    CHECK(run(busy, 200) == Action::None);
    CHECK(run(fort, Machine::kSettleFrames - 1) == Action::None);
    CHECK(run(fort, 2) == Action::GiveLoadout && m.phase == Phase::Loadout);
    CHECK(run(fort, Machine::kLoadoutFrames + 1) == Action::SaveFixture && m.phase == Phase::SavingFixture);
    // the reset state refused once (the stage's start still running): tried again after settling
    CHECK(m.update(fort, failed).action == Action::None && m.phase == Phase::Arriving && !m.fixtureSaved);
    CHECK(run(fort, Machine::kChangeFrames + Machine::kSettleFrames + 2) == Action::GiveLoadout);
    CHECK(run(fort, Machine::kLoadoutFrames + 1) == Action::SaveFixture);
    CHECK(m.update(fort, done).action == Action::None && m.phase == Phase::Ready && m.fixtureSaved);
    // refill: the loadout again, here; reset: the fixture loaded, then the loadout
    CHECK(m.update(fort, refill).action == Action::GiveLoadout);
    CHECK(run(fort, Machine::kLoadoutFrames + 1) == Action::None && m.phase == Phase::Ready);
    CHECK(m.update(fort, reset).action == Action::LoadFixture && m.phase == Phase::Resetting);
    CHECK(run(fort, 100) == Action::None);  // waits for the load
    CHECK(m.update(fort, done).action == Action::None && m.phase == Phase::Arriving);
    CHECK(run(fort, Machine::kChangeFrames + Machine::kSettleFrames + 2) == Action::GiveLoadout);
    CHECK(run(fort, Machine::kLoadoutFrames + 1) == Action::None && m.phase == Phase::Ready);
    // entering again while in: ignored; leaving: the return state, then off
    CHECK(m.update(fort, enter).action == Action::None && m.phase == Phase::Ready);
    CHECK(m.update(fort, leave).action == Action::Restore && m.phase == Phase::Leaving);
    CHECK(m.update(home, done).action == Action::None && m.phase == Phase::Off && !m.fixtureSaved && !m.wantEnter);
    CHECK(run(home, 200) == Action::None);
    // a refused stage change goes back; a reset state that will not load warps again
    Machine w;
    w.phase = Phase::Warping;
    CHECK(w.update(home, failed).action == Action::Restore && w.phase == Phase::Leaving);
    Machine r;
    r.phase = Phase::Resetting;
    CHECK(r.update(fort, failed).action == Action::Warp && r.phase == Phase::Warping);
    // all five tries refused: not entered, and not tried again until asked
    Machine t;
    t.update(home, enter);
    for (int i = 0; i < Machine::kTries; ++i) {
        for (int k = 0; k < Machine::kSettleFrames + 1 && t.phase == Phase::Off; ++k) t.update(home, none);
        CHECK(t.phase == Phase::SavingReturn);
        t.update(home, failed);
    }
    CHECK(t.phase == Phase::Off && !t.wantEnter);
    for (int k = 0; k < 100; ++k) t.update(home, none);
    CHECK(t.phase == Phase::Off);
    CHECK(std::string(phase_name(Phase::Ready)) == "ready" && std::string(kStage) == "MajyuE");
}

// the Skull Hammer (docs/VR_SKULL_HAMMER.md): held and swung by the sword hand, its attacks the game's
static void test_skull_hammer() {
    // what was kept of Link is his alone: not a new Link's at the same address, nor another's
    CHECK(same_link(0x3E000000, 7, 0x3E000000, 7) && !same_link(0x3E000000, 7, 0x3E000000, 8) &&
          !same_link(0x3E000000, 7, 0x3E000100, 7) && !same_link(0, 7, 0, 7));
    {  // the front swing's hits (2026-11-29): the way down, the attack held
        HammerHistory h;
        const float ys[] = {50, 120, 180, 110, 40, 5};  // up, then down
        for (int i = 0; i < 6; ++i) h.add(100 + i, {0, ys[i], float(i) * 20});
        CHECK(h.n == kHammerHistory && h.tip[0].y == 5 && hammer_arc(h) == 3 && h.tip[3].y == 180);  // not the lift before
        h.add(200, {0, 0, 0});  // a gap: no path
        CHECK(h.n == 1 && hammer_arc(h) == 0);
        h.add(201, {0, -400, 0});  // a jump
        CHECK(hammer_arc(h) == 0);
        HammerHistory still;
        for (int i = 0; i < 5; ++i) still.add(i, {1, 2, 3});
        CHECK(hammer_arc(still) == 0);
        CHECK(hammer_hold(0x53, 12, 10, false) && hammer_hold(0x54, 14, 10, false) && !hammer_hold(0x54, 15, 10, false));
        CHECK(!hammer_hold(0x53, 12, 10, true) && !hammer_hold(0x53, 12, ~0ull, false) && !hammer_hold(0x51, 12, 10, false) &&
              !hammer_hold(4, 12, 10, false));
    }
    CHECK(melee_item(kItemSkullHammer));
    CHECK(melee_attack(kItemSkullHammer, 0) == 0 && melee_attack(kItemSkullHammer, 0x10000000) == 0);  // no physical cut
    CHECK(!swing_presses_do_button(kItemSkullHammer));  // (its own item button: hammer_press)
    // the button it is on
    const uint8_t onY[3] = {0x20, 0x33, 0xFF}, onR[3] = {0xFF, 0x2F, 0x33}, none[3] = {0x20, 0xFF, 0x2F};
    CHECK(item_button(onY, 0x33) == 1 && item_button(onR, 0x33) == 2 && item_button(none, 0x33) == -1);
    // a horizontal swing pushes the stick its way (the game's side swing), a downward one does not (the front swing)
    CHECK(hammer_swing_stick(true, 1) == 1.0f && hammer_swing_stick(true, -1) == -1.0f);
    CHECK(hammer_swing_stick(false, 1) == 0.0f && hammer_swing_stick(false, 0) == 0.0f);
    // the windup skipped: the front swing's windup ended, the side swing moved to just before its hits, nothing else
    WindupSkip k = hammer_windup_skip(kProcHammerFrontReady, 5.0f);
    CHECK(k.apply && k.endAnimation);
    k = hammer_windup_skip(kProcHammerSideSwing, 6.0f);
    CHECK(k.apply && !k.endAnimation && k.frame == kHammerSideHitFrame);
    CHECK(!hammer_windup_skip(kProcHammerSideSwing, 30.0f).apply);  // already hitting: left alone
    CHECK(!hammer_windup_skip(kProcHammerSideSwing, std::nanf("")).apply);
    CHECK(!hammer_windup_skip(kProcHammerFrontSwing, 1.0f).apply && !hammer_windup_skip(kProcHammerFrontEnd, 1.0f).apply);
    CHECK(!hammer_windup_skip(0x00, 1.0f).apply && !hammer_windup_skip(0x103, 1.0f).apply);
    CHECK(hammer_swing_proc(0x51) && hammer_swing_proc(0x54) && !hammer_swing_proc(0x50) && !hammer_swing_proc(0x55));
    // the side swing's hits start at frame 25 (procHammerSideSwing): the skip lands before them, after its start (4)
    CHECK(kHammerSideHitFrame < 25.0f && kHammerSideHitFrame > 4.0f);
    // the tracked collision from the head's centre to the face: from l_execute_hammer_top (160, 70, 0) and root
    // (8, 0, 0), the head's centre on the shaft at the face's distance along it
    const Vec3 face{160, 70, 0}, root{8, 0, 0}, head{kHammerHeadAlong, 0, 0};
    CHECK(near(dot(normalize(head - root), normalize(face - head)), 0.0f));  // the face square to the shaft
    CHECK(length(face - head) < length(face - root) * 0.5f);                 // much shorter than the hammer
    // the hammer's roll setting
    Config c;
    CHECK(c.hammerRollDegrees == 180.0f);  // turned over: the flat end down (asked for in the headset)
    CHECK(from_kv(c, "vr.hammerRollDegrees", "45") && near(c.hammerRollDegrees, 45.0f));
    CHECK(from_kv(c, "vr.hammerRollDegrees", "400") && near(c.hammerRollDegrees, 180.0f));  // clamped
}

// Link's yell waits for a hard swing (vr.swordVoiceSpeed): BladeSwing keeps the swing's peak through it
// (2026-12-04) vr_swing.h UpwardLatch: an upward swing stays upward to its end; right after it, a swing cuts only going
// clearly down or across (the owner's log: the blade turning over the top began a new swing that cut)
static void test_upward_latch() {
    UpwardLatch u;
    const Vec3 up{0, 0.20f, 0}, still{0, 0.01f, 0}, down{0, -0.12f, 0}, across{0.15f, 0.02f, 0};
    uint64_t step = 100;
    CHECK(u.update(true, true, 7, false, up, step++).rising);             // judged upward
    CHECK(u.update(false, true, 7, false, still, step++).rising);         // the same swing, the hand slowed at the top
    // the swing ends; the blade's turn over the top is a new real swing (id 8) at once: not a cut
    UpwardLatch::Out o = u.update(false, true, 8, false, still, step++);
    CHECK(o.rising && o.continuation);
    // that new swing going clearly down (the chop after a wind-up) cuts
    CHECK(!u.update(false, true, 8, false, down, step++).rising);
    // the settle: an upward swing, then a swing going across within it cuts; one long after it cuts too
    UpwardLatch v;
    step = 200;
    CHECK(v.update(true, true, 3, false, up, step++).rising);
    CHECK(!v.update(false, true, 4, false, across, step++).rising);
    UpwardLatch w;
    step = 300;
    CHECK(w.update(true, true, 5, false, up, step).rising);
    step += UpwardLatch::kSettleSteps + 1;
    CHECK(!w.update(false, true, 6, false, still, step).rising);
    // the same upward swing turned down cuts (a wind-up and chop in one swing)
    UpwardLatch x;
    CHECK(x.update(true, true, 9, false, up, 400).rising);
    CHECK(!x.update(false, true, 9, false, down, 401).rising);
}

static void test_swing_voice_peak() {
    BladeSwing b;
    const BladeSwingConfig k{4.5f, 0.30f, 2.0f, 0.06f};
    const float dt = 1.0f / 90.0f;
    // a normal arm movement: 5 m/s, far enough to be a real swing, never 7 m/s
    for (int i = 0; i < 20; ++i) b.update({5.0f, 0, 0}, {0, 0, -1}, dt, k);
    CHECK(b.active() && b.peak() < 7.0f);
    // the same swing speeding up: its peak follows (the yell's test)
    for (int i = 0; i < 3; ++i) b.update({8.5f, 0, 0}, {0, 0, -1}, dt, k);
    CHECK(b.active() && std::fabs(b.peak() - 8.5f) < 1e-4f);
    // ended: the next swing starts from nothing
    for (int i = 0; i < 10; ++i) b.update({0.5f, 0, 0}, {0, 0, -1}, dt, k);
    CHECK(!b.active() && b.peak() == 0.0f);
    Config c;
    CHECK(near(c.swordVoiceSpeed, 7.0f) && from_kv(c, "vr.swordVoiceSpeed", "0") && c.swordVoiceSpeed == 0.0f);
}

// SteamVR's slow state judged by the last 20 frames' xrEndFrame (vr_runtime_slow.h)
static void test_runtime_slow() {
    RuntimeSlowDetector d;
    // state A, the odd long frame: never slow
    for (int i = 0; i < 200; ++i) CHECK(!d.update(i % 20 == 0 ? 10.8 : 1.7) && !d.slow);
    // the mixed state of the 2026-11-20 run (3 and 10 ms alternating, ten in a row never slow): slow within 20 frames
    int changedAt = -1;
    for (int i = 0; i < 40; ++i)
        if (d.update(i % 2 ? 10.5 : 3.0) && changedAt < 0) changedAt = i;
    CHECK(d.slow && changedAt >= 0 && changedAt < 20);
    // a short good stretch does not end it (the gap between the limits): 5 good frames in it
    for (int i = 0; i < 5; ++i) d.update(1.7);
    CHECK(d.slow);
    // a lasting good state does
    bool back = false;
    for (int i = 0; i < 40 && !back; ++i) back = d.update(1.7);
    CHECK(back && !d.slow);
    // full state B
    RuntimeSlowDetector b;
    for (int i = 0; i < 25; ++i) b.update(10.8);
    CHECK(b.slow && std::fabs(b.average() - 10.8) < 1e-6);
    // a pause starts the window again, the state kept
    b.restart();
    CHECK(b.slow && !b.update(1.7));
}

// True size (vr.trueSize, docs/VR_FIRST_PERSON_CAMERA.md "True size"): the eye height the view is put at
static void test_true_size() {
    // your measured stature's standing eye height, kept: nothing about the headset's height (a seated recentre over a
    // floor 0.94 m low made a 230 cm body, 2026-12-16)
    CHECK(near(true_size_eye_metres(1.80f), 1.80f * kEyeShareOfHeight));
    CHECK(near(true_size_stature(1.62f), 1.62f));
    // not measured yet (0), or out of any adult's range: an average adult's (ANSUR II's sample mean)
    CHECK(near(true_size_eye_metres(0.0f), kAverageStatureMetres * kEyeShareOfHeight));
    CHECK(near(true_size_stature(3.0f), kAverageStatureMetres));
    // at the default scale a 1.75 m player's eyes are well above Link's (about 93 units)
    CHECK(true_size_eye_metres(1.75f) * 100.0f > 150.0f);
    // Real VRIK's one height (body_vrik_stature): True Height your measured one, else the height set, from Link's 1.22 m
    {
        Config c;
        // (the defaults: Body off at Manual, Link's own 1.22 m)
        CHECK(!c.trueHeight && near(c.bodyHeight, 1.22f) && body_mode(c) == BodyMode::Off && c.trueSize);
        CHECK(near(body_vrik_stature(c), 1.22f));
        set_body_mode(c, BodyMode::ToonLink);
        CHECK(!c.trueSize && !c.hideBody && !c.hideArms && c.bodyIk && body_mode(c) == BodyMode::ToonLink);
        set_body_mode(c, BodyMode::Real);
        CHECK(c.trueSize && !c.hideBody && c.bodyIk && body_mode(c) == BodyMode::Real);
        set_body_mode(c, BodyMode::Off);
        CHECK(c.trueSize && c.hideBody && c.hideArms && !c.bodyIk && body_mode(c) == BodyMode::Off);
        c.trueHeight = true;
        c.bodyStature = 1.80f;
        CHECK(near(body_vrik_stature(c), 1.80f) && near(body_vrik_eye_metres(c), 1.80f * kEyeShareOfHeight));
        c.trueHeight = false;
        CHECK(near(body_vrik_stature(c), 1.22f));
        c.bodyHeight = 0.5f;
        CHECK(near(body_vrik_stature(c), kBodyHeightMin));
    }
    // the arms held straight out measure the stature (body::ArmsOutMeasure): an ANSUR II person of 1.62 and 1.90 m, held
    // still half a second, over a floor 0.9 m wrong
    for (float H : {1.62f, 1.90f}) {
        body::ArmsOutMeasure m;
        const Vec3 eye{0.3f, 2.4f, -0.2f};
        const float half = 0.5f * body::kGripSpanShare * H;
        float got = 0;
        for (int i = 0; i < 40 && got == 0; ++i)
            got = m.update(eye, eye + Vec3{-half, -0.115f * H, 0.05f}, eye + Vec3{half, -0.115f * H, 0.05f}, true);
        CHECK(near(got, H));
    }
    {   // (body IK stepping) a person's gait: 116.65 steps a minute at 1.31 m/s (Tudor-Locke et al. 2020), 168 at 3 m/s
        // running (2 x (75.01 + 3.006 v) strides); Link's own legs his own run's, 246 to 264 at 4 to 5 m/s
        const body::Gait walk = body::gait(1.31f, 0.53f * 1.71f), run = body::gait(3.0f, 0.53f * 1.71f);
        CHECK(std::fabs(walk.cadence * 60 - 116.65f) < 5.0f);
        CHECK(std::fabs(run.cadence * 60 - 168.1f) < 7.0f);
        // where planted steps give way to running (a Froude number of 0.5): about 2.1 m/s for a 0.91 m leg, 1.2 for his
        CHECK(std::fabs(body::run_speed(0.906f) - 2.11f) < 0.05f);
        CHECK(std::fabs(body::run_speed(0.283f) - 1.18f) < 0.05f);
        // a foot within reach needs no drop; one spread past straight legs brings the hips down
        CHECK(body::hip_drop_for(Vec3{0, 28, 0}, Vec3{0, 0, 5}, 28.3f) < 0.01f);
        CHECK(body::hip_drop_for(Vec3{0, 28, 0}, Vec3{0, 0, 14}, 28.3f) > 3.0f);
    }
    {   // facing and movement apart (run_pose): the knees and feet turn with his hips whatever way the stride runs; the
        // stride runs along its own direction
        body::RunCycle c;
        c.valid = true, c.length = 100, c.speed = 3, c.leg = 28;
        for (int b = 0; b < body::RunCycle::kBins; ++b)
            for (int k = 0; k < 2; ++k) {
                const float s = std::sin(6.2831853f * b / body::RunCycle::kBins + 3.14159265f * k);
                c.bins[b].ankle[k] = {0, -20, 10 * s}, c.bins[b].knee[k] = {0, -12, 8};
                c.bins[b].ankleRot[k] = {};
            }
        CHECK(std::fabs(body::cycle_span(c) - 20.0f) < 0.6f);
        const Vec3 hip[2] = {{-9, 30, 0}, {9, 30, 0}};
        Vec3 ankle[2], knee[2];
        Quat rot[2];
        for (float stride : {0.0f, 1.5707963f, 3.14159265f}) {  // forwards, to his left side, backwards
            body::run_pose(c, 0.25f, 1.0f, stride, 0.0f, 1.0f, hip, ankle, knee, rot);
            for (int k = 0; k < 2; ++k) {
                CHECK(knee[k].z > 0.5f && std::fabs(knee[k].x) < 1e-3f);                   // knees forward, his facing
                const ArmSolution leg = solve_arm(hip[k], ankle[k], knee[k], ArmChain{14.0f, 14.3f});
                CHECK(leg.elbow.z > lerp(hip[k], ankle[k], 0.5f).z - 0.01f);                // and bent that way, any stride
                CHECK(rotate(rot[k], Vec3{0, 0, 1}).z > 0.99f);                             // feet as his hips face
                const Vec3 d = ankle[k] - hip[k];
                CHECK(std::fabs(d.x * std::cos(stride) - d.z * std::sin(stride)) < 0.01f); // the swing along the stride
            }
        }
        // the swing lengthens with speed (a runner's step, v^0.87), never past the leg's reach
        CHECK(std::fabs(body::run_along(c, 1.0f, 3.0f) - 1.0f) < 1e-3f);
        CHECK(body::run_along(c, 1.0f, 6.0f) > 1.5f);
        CHECK(std::fabs(body::run_along(c, 1.0f, 1.0f) - 1.0f) < 1e-3f);  // (slower: the swing as the cycle's own)
        CHECK(body::run_stride_factor(c, 1.5f) < 0.6f);                     // (the stride shorter)
    }
    {   // not from hands that are not out to the sides: both in front (a bow drawn wide), or one above the head
        body::ArmsOutMeasure m;
        const Vec3 eye{0, 1.6f, 0};
        float got = 0;
        for (int i = 0; i < 40; ++i) got += m.update(eye, eye + Vec3{-0.1f, -0.2f, -0.7f}, eye + Vec3{0.1f, -0.2f, 0.6f}, true);
        for (int i = 0; i < 40; ++i) got += m.update(eye, eye + Vec3{-0.75f, 0.3f, 0}, eye + Vec3{0.75f, -0.2f, 0}, true);
        CHECK(got == 0);
    }
    // the settings: off by default, read and clamped
    Config c;
    CHECK(!c.trueSize && near(c.playerHeight, 1.70f));
    CHECK(from_kv(c, "vr.trueSize", "1") && c.trueSize);
    CHECK(from_kv(c, "vr.playerHeight", "1.85") && near(c.playerHeight, 1.85f));
    CHECK(from_kv(c, "vr.playerHeight", "5") && near(c.playerHeight, 2.3f));
    // the arms from your shoulders: below and beside your eyes, an adult's, at the world scale (facing +Z, heading 0:
    // right is -X, heading_right)
    const Vec3 eyes{0, 160, 0}, fwd{0, 0, 1};
    const Vec3 rs = true_size_shoulder(eyes, fwd, 1, 100), ls = true_size_shoulder(eyes, fwd, -1, 100);
    CHECK(near(rs, Vec3{-19, 136, -6}) && near(ls, Vec3{19, 136, -6}));
    CHECK(near(rs, true_size_shoulder(eyes, Vec3{0, 0.5f, 2}, 1, 100)));  // (only the facing's heading counts)
    // a hand within the arm's reach: the arm at your shoulder; beyond it: slid out along the line, ending at the hand
    CHECK(near(true_size_arm_root(rs, rs + Vec3{0, 0, 30}, 34.6f), rs));
    const Vec3 far = rs + Vec3{0, 0, 60}, root = true_size_arm_root(rs, far, 34.6f);
    CHECK(near(length(far - root), 34.6f) && near(root, rs + Vec3{0, 0, 60 - 34.6f}));
}

// the VR view's UI (vr_ui.h, docs/VR_UI.md): the gameplay HUD not shown in VR, the action prompt and dialogue kept
static void test_vr_ui() {
    using namespace vr::ui;
    using UiAction = vr::ui::Action;  // (vr::Action is the bindings')
    // a pane and its parents up to the root
    const Link heart[] = {{"P_Heart_03", false, false}, {"L_HeartAll_00", false, false}, {"N_Default_00", true, true}};
    CHECK(classify(heart, 3) == Area::Hud);  // inside a HUD pane: the hearts
    const Link rupee[] = {{"L_Rupy_00", true, true}};
    CHECK(classify(rupee, 1) == Area::Hud);
    const Link button[] = {{"N_X_00", false, false}, {"N_All_00", true, true}};
    CHECK(classify(button, 2) == Area::Hud);
    const Link prompt[] = {{"T_Command_00", false, false}, {"L_CommandA_00", true, true}};
    CHECK(classify(prompt, 2) == Area::ActionPrompt && classify(prompt + 1, 1) == Area::ActionPrompt);
    const Link box[] = {{"T_Msg_00", false, false}, {"N_Msg_00", false, false}, {"N_Position_00", true, true}};
    CHECK(classify(box, 3) == Area::MessageAnchor && classify(box + 2, 1) == Area::MessageAnchor);
    const Link menu[] = {{"T_Item_00", false, false}, {"N_Menu_00", true, false}};
    CHECK(classify(menu, 2) == Area::Other && classify(nullptr, 0) == Area::Other);
    const Link deep[] = {{"L_CommandA_00", false, false}, {"N_TV_00", true, true}};  // not the root's child: not the prompt
    CHECK(classify(deep, 2) == Area::Hud);
    {
        // the Auction's A meter: an aspect HUD rule, shown all the same (the bid round's display)
        const Link meter[] = {{"P_Meter_00", false, false}, {"N_Meter_00", false, true}, {"N_All_00", true, false}};
        CHECK(classify(meter, 3) == Area::Other);
    }
    {
        // the mini-games' displays in the main HUD: shown only while the game runs a mini-game (its type not 0)
        CHECK(!minigame_display_shown("L_Time_00", 0, false) && !minigame_display_shown("L_RupySwordCounter_00", 0, false));
        CHECK(minigame_display_shown("L_Time_00", 7, false) && minigame_display_shown("L_RupySwordCounter_00", 6, false));
        // the rest of the HUD never, mini-game or not
        CHECK(!minigame_display_shown("N_TV_00", 6, false) && !minigame_display_shown("L_Rupy_00", 1, false));
        // the boat race's final time only in its result layout (BoatRaceResult_00 is the only layout with N_Time_00)
        CHECK(minigame_display_shown("N_Time_00", 0, true) && !minigame_display_shown("N_Time_00", 1, false));
    }
    // no VR session: everything as the game draws it
    const State off{};
    for (Area a : {Area::Hud, Area::ActionPrompt, Area::MessageAnchor, Area::Other}) CHECK(action(a, true, off) == UiAction::Game);
    // VR play: the HUD not shown, the rest as the game draws it
    const State play{true, true, false};
    CHECK(action(Area::Hud, false, play) == UiAction::Transparent);
    CHECK(action(Area::ActionPrompt, true, play) == UiAction::Game && action(Area::Other, false, play) == UiAction::Game);
    {  // a bomb in the hand: its "A Throw" prompt hidden (the hand throws it)
        State bomb = play;
        bomb.bombInHand = true;
        CHECK(action(Area::ActionPrompt, true, bomb) == UiAction::Transparent);
    }
    CHECK(action(Area::MessageAnchor, true, play) == UiAction::Game);
    // events and transitions (layouts shrunk): the dialogue's anchor at its 16:9 place, its contents as they are
    const State event{true, true, true};
    CHECK(action(Area::MessageAnchor, true, event) == UiAction::NativePlace);
    CHECK(action(Area::MessageAnchor, false, event) == UiAction::Game);
    CHECK(action(Area::Hud, false, event) == UiAction::Transparent);
    // the telescope's overlay: only while looking through it (not while the game fades it out after)
    const Link mask[] = {{"W_Wipe_00", false, false}, {"N_Mode_00", false, false}, {"N_All_00", true, false}};
    CHECK(classify(mask, 3, true) == Area::Telescope && classify(mask, 3, false) == Area::Other);
    CHECK(action(Area::Telescope, false, State{true, true, false, true}) == UiAction::Game);
    CHECK(action(Area::Telescope, false, State{true, true, true, false}) == UiAction::Transparent);
    CHECK(action(Area::Telescope, false, State{}) == UiAction::Game);
    // the 2D particle groups (the HUD's sparkles) not drawn in VR; the world's and the menus' are
    for (uint32_t g : {7u, 8u}) CHECK(!draws_particle_group(g, play) && draws_particle_group(g, off));
    for (uint32_t g : {0u, 2u, 6u, 9u, 10u, 11u, 12u}) CHECK(draws_particle_group(g, play));
    // the heat haze (the projection group, 4): drawn in play, never while dialogue or a cutscene is on in VR (it bent
    // the text), in first and third person, whatever the text's zoom (shrunk or not); the desktop always draws it; the
    // world's other groups stay in events
    State talk = play, talkThird{true, false, false}, talkUnshrunk = play;
    talk.shrunk = talk.event = true;
    talkThird.event = true;
    talkUnshrunk.event = true;  // (vr.textZoomOut 1: the layouts not shrunk)
    CHECK(draws_particle_group(4, play) && draws_particle_group(4, event));  // (shrunk alone: a menu scene, not an event)
    CHECK(!draws_particle_group(4, talk) && !draws_particle_group(4, talkThird) && !draws_particle_group(4, talkUnshrunk));
    State deskTalk{};
    deskTalk.event = true;  // (state() never sets it without a session; the rule draws it on the desktop regardless)
    CHECK(draws_particle_group(4, off) && draws_particle_group(4, deskTalk));
    for (uint32_t g : {0u, 1u, 2u, 3u, 5u, 6u, 9u, 10u}) CHECK(draws_particle_group(g, talk));
    // Disable heat haze (vr.heatHaze off, the default): the projection group still drawn in play (it holds every effect
    // that bends the picture, the fire jets' columns among them: the tester's Dragon Roost Cavern video, 2026-11-22);
    // only the haze's own emitters are left out (HazeEmitters), and the desktop keeps all of it
    State noHaze = play;
    noHaze.noHeatHaze = true;
    CHECK(draws_particle_group(4, noHaze) && hides_heat_haze(noHaze));
    for (uint32_t g : {0u, 1u, 2u, 3u, 5u, 6u, 9u, 10u}) CHECK(draws_particle_group(g, noHaze));
    State deskNoHaze{};
    deskNoHaze.noHeatHaze = true;  // (state() never sets it without a session)
    CHECK(draws_particle_group(4, deskNoHaze) && !hides_heat_haze(deskNoHaze));
    CHECK(!hides_heat_haze(play));
    // the haze's effects by id: o kagerou00, heatfloor00/01; not the fire hole's shimmer (0xC06B, taken out 2026-11-28)
    // nor the fire's own particles (0x805A/0x805B)
    CHECK(heat_haze_effect(0x4004) && heat_haze_effect(0x8120) && heat_haze_effect(0x814C));
    CHECK(heat_haze_effect(0xC06C) && heat_haze_effect(0xC06D) && heat_haze_effect(0x445B));
    for (uint16_t id : {0xC06B, 0x805A, 0x805B, 0xC1D6, 0x0000}) CHECK(!heat_haze_effect(id));
    {
        HazeEmitters h;
        h.made(0x30000000, 0x4004);  // a haze emitter
        // (the fire's own particles, 0x805A: not haze)
        h.made(0x30001000, 0x805A);  // the fire: not one
        CHECK(h.has(0x30000000) && !h.has(0x30001000) && h.count == 1);
        h.made(0x30000000, 0x805A);  // its address reused for the fire: no longer haze
        CHECK(!h.has(0x30000000) && h.count == 0);
        h.made(0x30002000, 0x8120);
        h.made(0x30002000, 0x8120);  // (made twice at one address: listed once)
        CHECK(h.count == 1);
        h.made(0, 0x4004);           // (none made: nothing listed)
        CHECK(h.count == 1);
        for (uint32_t i = 0; i < 100; ++i) h.made(0x31000000 + i * 0x400, 0x4004);
        CHECK(h.count == HazeEmitters::kMax);  // (never past its room)
    }
    CHECK(!Config{}.heatHaze);
    {
        Config h;
        CHECK(from_kv(h, "vr.heatHaze", "1") && h.heatHaze);
    }
    // third person: the game's HUD again, with its sparkles
    const State third{true, false, false};
    CHECK(action(Area::Hud, false, third) == UiAction::Game && !draws_particle_group(7, third) && !draws_particle_group(8, third));  // (its sparkles: stars in the view)
    CHECK(action(Area::Hud, false, State{true, false, true}) == UiAction::Game);  // in its events too
    // the boat's views (the Red Lion's, the Free Roam Camera): none of the game's HUD, not the action prompt either;
    // menus, dialogue and the rest as always
    State freeRoam = third;
    freeRoam.boatView = true;
    CHECK(action(Area::Hud, false, freeRoam) == UiAction::Transparent);
    CHECK(action(Area::ActionPrompt, true, freeRoam) == UiAction::Transparent);
    CHECK(action(Area::Other, false, freeRoam) == UiAction::Game && action(Area::MessageAnchor, false, freeRoam) == UiAction::Game);
    CHECK(action(Area::ActionPrompt, true, third) == UiAction::Game);  // (third person: the prompt as before)
    // its label: a part of the picture of its own, held in the view, at the top, ahead of the eyes
    {
        const WristRect& r = kWristRects[kWristLabel];
        CHECK(r.y >= kWristRects[kWristRupees].y + kWristRects[kWristRupees].h && r.y + r.h <= int(kWristHudHeight) &&
              r.x + r.w <= int(kWristHudWidth));
        const Pose p = label_pose();
        CHECK(p.position.z < -1.0f && p.position.y > 0.1f && near(p.position.x, 0));
        CHECK(near(rotate(p.orientation, Vec3{0, 0, 1}), Vec3{0, 0, 1}));  // facing the eyes
    }
}

static void test_config() {
    Config c;
    CHECK(c.enabled && c.turn == Turn::Smooth && c.detachedArms && !c.matchLinkBody);  // the tuned defaults
    c.enabled = false;
    CHECK(from_kv(c, "vr.enabled", "1") && c.enabled);
    CHECK(from_kv(c, "vr.turn", "smooth") && c.turn == Turn::Smooth);
    CHECK(!from_kv(c, "vr.turn", "spin") && c.turn == Turn::Smooth);      // unknown: kept
    CHECK(from_kv(c, "vr.snapDegrees", "500") && c.snapDegrees == 90);    // clamped
    CHECK(!from_kv(c, "vr.renderScale", "abc") && c.renderScale == 1);    // unreadable: default stays
    CHECK(!from_kv(c, "vr.renderScale", "nan") && c.renderScale == 1);
    CHECK(!from_kv(c, "vr.renderScale", "1.5x") && c.renderScale == 1);
    CHECK(!from_kv(c, "gyro.source", "controller"));                      // not ours
    // the swing thresholds keep their order
    Config d = from_saved({{"vr.swingStartSpeed", "2"}, {"vr.swingEndSpeed", "3"}});
    CHECK(d.swingEndSpeed < d.swingStartSpeed);
    // round trip
    Config e;
    e.leftHanded = true;
    e.unitsPerMetre = 120;
    e.moveDirection = MoveDirection::LeftHand;
    e.posture = Posture::Seated;
    const Config f = from_saved(to_kv(e));
    // (format 26) "Move where you look" on by default again (off in formats 24 and 25): a hand saved by 24 or 25 (their
    // default) takes it back; a hand chosen after 26 stays
    CHECK(Config{}.moveDirection == MoveDirection::Head);
    // (2026-11-13) each headset model its own controller calibration: all 0 by default, read back per model, clamped
    {
        const Config d;
        CHECK(d.calibQuest3Pitch == 0 && d.calibQuest3SPitch == 0 && d.calibOtherPitch == 0 && d.calibQuest3SRoll == 0);
        const Config q = from_saved({{"vr.calibration.quest3s.pitch", "35"}, {"vr.calibration.quest3s.roll", "-120"}});
        CHECK(q.calibQuest3SPitch == 35 && q.calibQuest3SRoll == -90 && q.calibQuest3Pitch == 0 && q.calibOtherPitch == 0);
    }
    // (2026-11-25, vr_headset.h) the headset's profile: the Quest 3S told apart from the Quest 3 by the runtime's own
    // words (as real runtimes report them), a Quest through SteamVR not guessed, the override chosen and saved
    {
        CHECK(identify_headset("Meta Quest 3S", "Oculus", false).model == HeadsetModel::Quest3S);
        CHECK(identify_headset("Meta Quest 3", "Oculus", false).model == HeadsetModel::Quest3);
        CHECK(identify_headset("Monado: PS VR2 HMD", "Monado", false).model == HeadsetModel::PSVR2);
        CHECK(identify_headset("SteamVR/OpenXR : playstation_vr2", "SteamVR/OpenXR", false).model == HeadsetModel::PSVR2);
        CHECK(identify_headset("SteamVR/OpenXR : oculus", "SteamVR/OpenXR", false).model == HeadsetModel::Generic);
        CHECK(identify_headset("Valve Index", "SteamVR/OpenXR", false).model == HeadsetModel::Generic);
        CHECK(identify_headset("", "", true).model == HeadsetModel::SteamFrame);
        // (a standalone headset's own model when the runtime's name does not say: Android's ro.product.model)
        CHECK(identify_headset("Oculus Headset", "Oculus", false, "Oculus Quest 3S").model == HeadsetModel::Quest3S);
        CHECK(identify_headset("Oculus Headset", "Oculus", false, "Quest 3").model == HeadsetModel::Quest3);
        CHECK(identify_headset("Meta Quest 3", "Oculus", false, "Quest 3S").model == HeadsetModel::Quest3);  // (the runtime's first)
        CHECK(!identify_headset("SteamVR/OpenXR : oculus", "SteamVR/OpenXR", false).reason.empty());
        // the profiles: each Quest its own calibration and the Quest fixes; the others neither
        CHECK(headset_profile(HeadsetModel::Quest3S).calibration == HeadsetProfile::Calibration::Quest3S &&
              headset_profile(HeadsetModel::Quest3S).questFixes);
        CHECK(headset_profile(HeadsetModel::Quest3).calibration == HeadsetProfile::Calibration::Quest3);
        CHECK(!headset_profile(HeadsetModel::PSVR2).questFixes && !headset_profile(HeadsetModel::SteamFrame).questFixes &&
              headset_profile(HeadsetModel::Generic).calibration == HeadsetProfile::Calibration::Other);
        // the override: its model while on, the identified one while off
        const HeadsetId q3s = identify_headset("Meta Quest 3S", "Oculus", false);
        CHECK(choose_headset(q3s, false, HeadsetModel::PSVR2).model == HeadsetModel::Quest3S && !choose_headset(q3s, false, HeadsetModel::PSVR2).overridden);
        CHECK(choose_headset(q3s, true, HeadsetModel::PSVR2).model == HeadsetModel::PSVR2 && choose_headset(q3s, true, HeadsetModel::PSVR2).overridden);
        // saved and read back; off by default; a word not in the list ignored
        // (2026-11-25) the arrow sliders' old keys, from a settings file saved while they existed: read without harm
        CHECK(from_saved({{"vr.bow.arrowUp", "-6"}}).fieldOfView == Config{}.fieldOfView);
        CHECK(!Config{}.headsetOverride);
        const Config o = from_saved({{"vr.headset.override", "1"}, {"vr.headset.model", "quest3s"}});
        CHECK(o.headsetOverride && o.headsetModel == HeadsetModel::Quest3S);
        CHECK(from_saved({{"vr.headset.model", "psvr2"}}).headsetModel == HeadsetModel::PSVR2);
        CHECK(from_saved({{"vr.headset.model", "steamFrame"}}).headsetModel == HeadsetModel::SteamFrame);
        CHECK(from_saved({{"vr.headset.model", "nonsense"}}).headsetModel == Config{}.headsetModel);
        bool saved = false;
        for (const auto& [k, v] : to_kv(o)) saved |= k == "vr.headset.model" && v == "quest3s";
        CHECK(saved);
    }
    // (2026-11-12) the field of view: 0.85 on a Quest, 1 elsewhere; saved, read back, clamped to 0.75 .. 1
    CHECK(Config{}.fieldOfView == (quest_headset() ? 0.75f : 1.0f));
    CHECK(from_saved({{"vr.fieldOfView", "0.8"}}).fieldOfView == 0.8f);
    CHECK(from_saved({{"vr.fieldOfView", "0.5"}}).fieldOfView == 0.75f && from_saved({{"vr.fieldOfView", "1.4"}}).fieldOfView == 1.0f);
    // Head correction (a settings file key only): off by default, each choice kept through a save
    CHECK(from_saved({}).nearHeadCorrection == near_head::Mode::Off);
    for (const auto m : {near_head::Mode::Off, near_head::Mode::Grid, near_head::Mode::Full}) {
        Config h;
        h.nearHeadCorrection = m;
        CHECK(from_saved(to_kv(h)).nearHeadCorrection == m);
    }
    CHECK(from_saved({{"vr.format", "40"}, {"vr.nearHeadCorrection", "basic"}}).nearHeadCorrection == near_head::Mode::Grid);
    // format 40: on in an older save, from its default or the menu it had for a day, goes off (nothing in the menu to)
    for (const char* v : {"grid", "basic", "full"})
        CHECK(from_saved({{"vr.format", "39"}, {"vr.nearHeadCorrection", v}}).nearHeadCorrection == near_head::Mode::Off);
    CHECK(from_saved({{"vr.format", "23"}, {"vr.moveDirection", "head"}}).moveDirection == MoveDirection::Head);
    CHECK(from_saved({{"vr.format", "25"}, {"vr.moveDirection", "hand"}}).moveDirection == MoveDirection::Head);
    CHECK(from_saved({{"vr.format", "26"}, {"vr.moveDirection", "hand"}}).moveDirection == MoveDirection::LeftHand);
    {
        // format 29: Steam Frame - Native takes foveation Low and edge smoothing from a format 28 save; other builds keep
        // what was saved; another level chosen stays everywhere
        const Config m = from_saved({{"vr.format", "28"}, {"vr.foveation", "medium"}, {"vr.casFxaa", "0"}});
        CHECK(m.foveation == (kSteamFrameNativeBuild ? 1 : 2));
        CHECK(m.casFxaa == kSteamFrameNativeBuild);
        CHECK(from_saved({{"vr.format", "28"}, {"vr.foveation", "high"}}).foveation == 3);
        CHECK(from_saved({{"vr.format", "29"}, {"vr.foveation", "medium"}, {"vr.casFxaa", "0"}}).foveation == 2);
    }
    CHECK(f.leftHanded && f.unitsPerMetre == 120 && f.moveDirection == MoveDirection::LeftHand &&
          f.posture == Posture::Seated);
    CHECK(keys().size() == to_kv(Config{}).size());
    // the refresh rate (vr.refreshRate): one of five, 90 Hz by default; and the frame rate (vr.frameRate), by meaning,
    // Auto Mode by default (VR fork; docs/VR_FRAME_RATE.md)
    {
        CHECK(Config{}.refreshRate == 90 && Config{}.frameRate == FrameRate::Auto);
        CHECK(frame_rate_name(Config{}.frameRate, int(Config{}.refreshRate)) == "Auto Mode");
        // each rate's four choices, in order, named after it; the half cap computed, never 45 at every rate
        struct Row { int hz; const char* full; const char* half; int fullFps, halfFps; };
        for (const Row& r : {Row{60, "Capped 60 FPS", "Capped 30 FPS", 60, 30}, Row{72, "Capped 72 FPS", "Capped 36 FPS", 72, 36},
                             Row{80, "Capped 80 FPS", "Capped 40 FPS", 80, 40}, Row{90, "Capped 90 FPS", "Capped 45 FPS", 90, 45},
                             }) {
            const auto ch = frame_rate_choices(r.hz);
            // (2026-11-11) Steady 30 FPS a fifth where the rate is a multiple of 30 (not at 60 Hz: its half cap is 30)
            const bool steady = r.hz % 30 == 0 && r.hz != 60;
            CHECK(ch.size() == (steady ? 5u : 4u));
            if (steady) CHECK(ch[4].rate == FrameRate::Original && ch[4].name == "Capped 30 FPS" && ch[4].fps == 30);
            CHECK(ch[0].rate == FrameRate::Unlocked && ch[0].name == "Unlocked FPS" && ch[0].fps == 0);
            CHECK(ch[1].rate == FrameRate::Full && ch[1].name == r.full && ch[1].fps == r.fullFps);
            CHECK(ch[2].rate == FrameRate::Half && ch[2].name == r.half && ch[2].fps == r.halfFps);
            CHECK(ch[3].rate == FrameRate::Auto && ch[3].name == "Auto Mode" && ch[3].fps == 0);
            CHECK(refresh_rate_name(r.hz) == std::to_string(r.hz) + " Hz");
        }
        // 120 Hz: Capped 60 FPS and Auto Mode only (VR fork, for now); chosen, Auto Mode; unlocked or full saved there:
        // Auto Mode
        {
            const auto ch = frame_rate_choices(120);
            CHECK(ch.size() == 3 && ch[0].rate == FrameRate::Half && ch[0].name == "Capped 60 FPS" && ch[0].fps == 60 &&
                  ch[1].rate == FrameRate::Auto && ch[1].name == "Auto Mode" && ch[2].rate == FrameRate::Original &&
                  ch[2].name == "Capped 30 FPS");
            for (FrameRate m : {FrameRate::Unlocked, FrameRate::Full, FrameRate::Half, FrameRate::Auto}) {
                Config h;
                h.frameRate = m;
                choose_refresh_rate(h, 120);
                CHECK(h.frameRate == FrameRate::Auto && frame_rate_name(h.frameRate, 120) == "Auto Mode");
                Config s;
                s.refreshRate = 120;
                s.frameRate = m;
                validate(s);
                CHECK(s.frameRate == (m == FrameRate::Half ? FrameRate::Half : FrameRate::Auto));
            }
        }
        CHECK(std::size(kRefreshRates) == 5);
        CHECK(int(FrameRate::Unlocked) == 0 && int(FrameRate::Half) == 1 && int(FrameRate::Auto) == 3 && int(FrameRate::Full) == 4);  // (= interp_pacing.h VrFrameMode)
        // a refresh rate chosen (VR fork): the default frame rate, Auto Mode (120 Hz: Capped 60); the same rate again
        // keeps the choice
        Config rc;
        rc.frameRate = FrameRate::Half;
        choose_refresh_rate(rc, 120);
        CHECK(rc.refreshRate == 120 && rc.frameRate == FrameRate::Auto);
        rc.frameRate = FrameRate::Half;
        choose_refresh_rate(rc, 72);
        CHECK(rc.refreshRate == 72 && rc.frameRate == FrameRate::Auto && frame_rate_name(rc.frameRate, 72) == "Auto Mode");
        rc.frameRate = FrameRate::Full;
        choose_refresh_rate(rc, 72);
        CHECK(rc.frameRate == FrameRate::Full);
        choose_refresh_rate(rc, 144);  // (not offered: nothing changes)
        CHECK(rc.refreshRate == 72 && rc.frameRate == FrameRate::Full);
        for (FrameRate m : {FrameRate::Unlocked, FrameRate::Full, FrameRate::Half}) {
            rc.frameRate = m;
            choose_refresh_rate(rc, rc.refreshRate == 60 ? 90 : 60);
            CHECK(rc.frameRate == FrameRate::Auto);
        }
        // saved and read back: every rate and every meaning
        for (int hz : kRefreshRates)
            for (FrameRate m : {FrameRate::Unlocked, FrameRate::Full, FrameRate::Half, FrameRate::Auto}) {
                if (hz == kHalfOnlyRefreshRate && m != FrameRate::Half && m != FrameRate::Auto) continue;  // (120 Hz)
                Config sc;
                sc.refreshRate = float(hz);
                sc.frameRate = m;
                const Config back = from_saved(to_kv(sc));
                CHECK(back.refreshRate == float(hz) && back.frameRate == m);
            }
        // older and unusable values: the default, Auto Mode (also unlocked from before format 8); 45 and 30 the
        // half cap; format 8's fixed 60, 90, 120 the full cap; a refresh rate not offered (0, the runtime's choice
        // of before; 144; 61), 90 Hz; one the runtime reports (89.9, 119.88) the menu's; other settings untouched
        CHECK(from_saved({{"vr.armIK", "1"}}).frameRate == FrameRate::Auto);
        // format 16: the title and file select's old default distance (2) goes to the new (3); another value stays
        CHECK(Config{}.menuZoomOut == 3.0f);
        CHECK(from_saved({{"vr.format", "15"}, {"vr.menuZoomOut", "2"}}).menuZoomOut == 3.0f);
        CHECK(from_saved({{"vr.format", "15"}, {"vr.menuZoomOut", "1.5"}}).menuZoomOut == 1.5f);
        CHECK(from_saved({{"vr.format", "16"}, {"vr.menuZoomOut", "2"}}).menuZoomOut == 2.0f);
        CHECK(from_saved({{"vr.format", "16"}, {"vr.menuZoomOut", "4"}}).menuZoomOut == 4.0f);
        CHECK(from_saved({{"vr.format", "7"}, {"vr.frameRate", "unlocked"}}).frameRate == FrameRate::Auto);
        CHECK(from_saved({{"vr.format", "9"}, {"vr.frameRate", "unlocked"}}).frameRate == FrameRate::Unlocked);
        for (const char* v : {"45", "half"}) CHECK(from_saved({{"vr.frameRate", v}}).frameRate == FrameRate::Half);
        for (const char* v : {"30", "steady30"}) CHECK(from_saved({{"vr.frameRate", v}}).frameRate == FrameRate::Original);
        CHECK(from_saved({{"vr.frameRate", "steady30"}, {"vr.refreshRate", "72"}}).frameRate == FrameRate::Half);
        for (const char* v : {"60", "90", "120", "full"}) CHECK(from_saved({{"vr.frameRate", v}}).frameRate == FrameRate::Full);
        CHECK(from_saved({{"vr.frameRate", "fast"}}).frameRate == FrameRate::Auto);
        for (const char* v : {"0", "144", "61", "-5"}) CHECK(from_saved({{"vr.refreshRate", v}}).refreshRate == 90);
        CHECK(from_saved({{"vr.refreshRate", "89.9"}}).refreshRate == 90 && from_saved({{"vr.refreshRate", "119.88"}}).refreshRate == 120);
        CHECK(from_saved({{"vr.refreshRate", "72"}}).refreshRate == 72 && from_saved({{"vr.refreshRate", "80"}}).refreshRate == 80);
        const Config kept = from_saved({{"vr.refreshRate", "0"}, {"vr.leftHanded", "1"}, {"vr.snapDegrees", "45"}});
        CHECK(kept.leftHanded && kept.snapDegrees == 45 && kept.refreshRate == 90);
        Config orig;
        orig.frameRate = FrameRate::Original;
        validate(orig);
        CHECK(orig.frameRate == FrameRate::Original);  // (Steady 30 FPS at 90 Hz)
        orig.refreshRate = 72;
        validate(orig);
        CHECK(orig.frameRate == FrameRate::Half);  // (72 Hz has no steady 30)
        // Detect Headset: the rate it runs selected, with the default frame rate, Auto Mode (whatever was chosen
        // before); 89.9 Hz is 90
        Config dc;
        dc.refreshRate = 72;
        dc.frameRate = FrameRate::Half;
        DetectedRefresh d = apply_detected_refresh(dc, 89.9f, {});
        CHECK(d.applied && d.hz == 90 && dc.refreshRate == 90 && dc.frameRate == FrameRate::Auto);
        CHECK(frame_rate_name(dc.frameRate, int(dc.refreshRate)) == "Auto Mode");
        dc.frameRate = FrameRate::Full;
        d = apply_detected_refresh(dc, 120.0f, {72, 80, 90, 120});
        CHECK(d.applied && dc.refreshRate == 120 && dc.frameRate == FrameRate::Auto && frame_rate_name(dc.frameRate, 120) == "Auto Mode");
        // a rate the menu has none for: one the runtime offers (the fastest), else nothing changes and nothing is
        // claimed; detection failed (no rate): nothing changes
        Config uc;
        uc.refreshRate = 72;
        uc.frameRate = FrameRate::Half;
        d = apply_detected_refresh(uc, 144.0f, {});
        CHECK(!d.applied && uc.refreshRate == 72 && uc.frameRate == FrameRate::Half && !d.message.empty());
        d = apply_detected_refresh(uc, 144.0f, {90, 120, 144});
        CHECK(d.applied && d.hz == 120 && uc.refreshRate == 120 && uc.frameRate == FrameRate::Auto);
        Config fc;
        fc.refreshRate = 80;
        fc.frameRate = FrameRate::Auto;
        d = apply_detected_refresh(fc, 0.0f, {});
        CHECK(!d.applied && fc.refreshRate == 80 && fc.frameRate == FrameRate::Auto);
        // the streaming half: a Quest 3 / 3S on a PC, Virtual Desktop, ALVR, Pico and the Steam Frame are streamed, also
        // without the probe's answer; a wired headset and an unknown one go by the probe, a standalone build too
        const HeadsetModel Q3 = HeadsetModel::Quest3, Q3S = HeadsetModel::Quest3S, P2 = HeadsetModel::PSVR2;
        auto st = [](int p, const char* n, const char* r, bool o = false, HeadsetModel m = HeadsetModel::Quest3) {
            return detected_streamed(p, n, r, o, m, true);
        };
        CHECK(st(-1, "Meta Quest 3", "Oculus 1.1.0") == 1 && st(0, "Meta Quest 3S", "Oculus 1.1.0") == 1);
        CHECK(st(-1, "SteamVR/OpenXR : oculus", "SteamVR/OpenXR 2.9.0") == 1);
        CHECK(st(-1, "Something", "VirtualDesktopXR 1.1.0") == 1 && st(-1, "Something", "ALVR") == 1);
        CHECK(st(-1, "PICO 4", "x") == 1 && st(0, "Steam Frame", "SteamVR/OpenXR 2.9.0") == 1);
        CHECK(st(0, "SteamVR/OpenXR : playstation_vr2", "SteamVR/OpenXR", true, Q3) == 0);
        CHECK(st(0, "SteamVR/OpenXR : lighthouse", "SteamVR/OpenXR") == 0);
        CHECK(st(0, "Unknown", "x") == 0 && st(1, "Unknown", "x") == 1 && st(-1, "Unknown", "x") == -1);
        CHECK(st(0, "Unknown", "x", true, Q3) == 1 && st(0, "Unknown", "x", true, Q3S) == 1);
        CHECK(st(0, "Meta Quest 3", "Oculus", true, P2) == 0);
        CHECK(detected_streamed(0, "Meta Quest 3", "Oculus", true, Q3, false) == 0);
        Config sc;
        CHECK(!sc.streamingOptimal && !sc.vdxrDepth && !apply_detected_streaming(sc, -1) && !apply_detected_streaming(sc, 0));
        CHECK(apply_detected_streaming(sc, 1) && sc.streamingOptimal && sc.vdxrDepth && !apply_detected_streaming(sc, 1));
        CHECK(apply_detected_streaming(sc, 0) && !sc.streamingOptimal && sc.vdxrDepth);
        // Automatic streaming settings: on by default (an older file too); streamed by name: Streaming optimal, and on
        // VDXR the depth; wired: nothing; chosen by hand: the choice is kept, and saved
        Config ac;
        const StreamNamed wired{}, link{true, false}, vdxr{true, true};
        CHECK(ac.streamingAuto && from_saved({{"vr.streamingOptimal", "0"}}).streamingAuto);
        CHECK(!streaming_optimal(ac, wired) && !vdxr_depth(ac, wired));
        CHECK(streaming_optimal(ac, link) && !vdxr_depth(ac, link));
        CHECK(streaming_optimal(ac, vdxr) && vdxr_depth(ac, vdxr) && !ac.streamingOptimal && !ac.vdxrDepth);
        CHECK(!streaming_optimal(ac) && !vdxr_depth(ac));
        choose_streaming(ac, false, true);
        CHECK(!streaming_optimal(ac, vdxr) && !vdxr_depth(ac, vdxr));
        CHECK(!from_saved(to_kv(ac)).streamingAuto && from_saved(to_kv(ac)).vdxrDepth);
        choose_streaming(ac, true, false);
        CHECK(streaming_optimal(ac, vdxr) && !vdxr_depth(ac, vdxr));
        choose_streaming(ac, true, true);
        CHECK(streaming_optimal(ac, vdxr) && vdxr_depth(ac, vdxr));
    }
    // detached arms (vr.detachedArms): on by default, so also in a file from before it (no key); saved and read
    // back either way; an unreadable value keeps what was there
    CHECK(Config{}.detachedArms && from_saved({{"vr.armIK", "1"}}).detachedArms);
    Config da;
    da.detachedArms = false;
    CHECK(!from_saved(to_kv(da)).detachedArms && from_saved(to_kv(Config{})).detachedArms);
    Config db;
    CHECK(from_kv(db, "vr.detachedArms", "1") && db.detachedArms);
    CHECK(!from_kv(db, "vr.detachedArms", "maybe") && db.detachedArms);
    CHECK(from_kv(db, "vr.detachedArms", "0") && !db.detachedArms);
}

static void test_bindings() {
    Bindings b;
    CHECK(b.buttons(1u << int(Action::OffTrigger)) == pad::kZL);
    CHECK(b.buttons((1u << int(Action::MainSecondary)) | (1u << int(Action::Menu))) == (pad::kB | pad::kPlus));
    CHECK(b.from_kv("vr.bind.offTrigger", "L") && b.buttons(1u << int(Action::OffTrigger)) == pad::kL);
    CHECK(!b.from_kv("vr.bind.offTrigger", "Q") && b.button[int(Action::OffTrigger)] == pad::kL);
    CHECK(!b.from_kv("vr.bind.nothing", "A"));
    CHECK(b.from_kv("vr.bind.menu", "") && b.buttons(1u << int(Action::Menu)) == 0);  // unbound
    Bindings c;
    for (const auto& [k, v] : b.to_kv()) c.from_kv(k, v);
    for (int i = 0; i < kActionCount; ++i) CHECK(c.button[i] == b.button[i]);
    RecenterGesture g;
    CHECK(!g.update(true, false, 1.0f));
    CHECK(!g.update(true, true, 0.3f));
    CHECK(g.update(true, true, 0.4f));   // 0.7 s >= hold
    CHECK(!g.update(true, true, 0.4f));  // once per hold
    CHECK(!g.update(false, true, 0.1f) && !g.holding());
}

static void test_locomotion() {
    // with the game camera looking where the head looks, the stick is unchanged
    Stick s = remap_stick({0.3f, 0.8f}, 1.0f, 1.0f);
    CHECK(near(s.x, 0.3f) && near(s.y, 0.8f));
    // head 90 degrees left of the game camera: stick forward must become stick left for the game
    s = remap_stick({0, 1}, kPi / 2, 0);
    CHECK(near(s.x, -1.0f) && near(s.y, 0));
    s = remap_stick({1, 0}, kPi, 0);  // head facing the camera: right becomes left
    CHECK(near(s.x, -1.0f) && near(s.y, 0));
    // the stick's length is kept
    s = remap_stick({0.6f, 0.6f}, 0.7f, -2.1f);
    CHECK(near(s.x * s.x + s.y * s.y, 0.72f, 1e-4f));
    // snap turning: one turn per push, right lowers the heading
    Config c;
    c.turn = Turn::Snap;  // (smooth is the default)
    Turner t;
    CHECK(near(t.update(1.0f, 0.016f, c), -30 * kPi / 180));
    CHECK(t.update(1.0f, 0.016f, c) == 0);  // still held
    CHECK(t.update(0.0f, 0.016f, c) == 0);  // released
    CHECK(near(t.update(-0.9f, 0.016f, c), 30 * kPi / 180));
    // smooth turning: proportional, frame-rate independent
    c.turn = Turn::Smooth;
    Turner u;
    const float a = u.update(1.0f, 0.01f, c), b = u.update(1.0f, 0.02f, c);
    CHECK(near(b, 2 * a) && a < 0);
    CHECK(u.update(0.1f, 0.02f, c) == 0);  // dead zone
    // every frame its share at every speed the setting offers (20 to 360 degrees a second), full and partial stick: one
    // second of 90 Hz frames turns exactly the set speed, each frame the same step (vr_game.cpp CameraOverride turns
    // each frame by the time between the frames' display times)
    for (const float speed : {20.0f, 60.0f, 120.0f, 240.0f, 360.0f})
        for (const float stick : {1.0f, -0.6f}) {
            Config sc;
            sc.turn = Turn::Smooth;
            sc.smoothDegreesPerSecond = speed;
            Turner st;
            const float share = (std::fabs(stick) - Turner::kDeadZone) / (1.0f - Turner::kDeadZone);
            const float step = share * speed * kPi / 180.0f / 90.0f;
            float total = 0;
            for (int f = 0; f < 90; ++f) {
                const float d = st.update(stick, 1.0f / 90.0f, sc);
                CHECK(near(std::fabs(d), step, 1e-5f));
                total += d;
            }
            CHECK(near(std::fabs(total), share * speed * kPi / 180.0f, 1e-3f));
            CHECK((total < 0) == (stick > 0));  // right lowers the heading
        }
    // the head may not leave the body: horizontal offset limited, height free
    const Vec3 o = limit_head_offset({0.6f, -0.3f, 0.8f}, 0.5f);
    CHECK(near(std::sqrt(o.x * o.x + o.z * o.z), 0.5f) && near(o.y, -0.3f));
    CHECK(near(limit_head_offset({0.1f, 0, 0.1f}, 0.5f), {0.1f, 0, 0.1f}));
}

static void test_ik() {
    const ArmChain arm{0.3f, 0.25f};
    const Vec3 shoulder{0, 1.4f, 0}, pole{0, -1, 0};
    // reachable: the wrist is at the target and both bones keep their lengths
    ArmSolution s = solve_arm(shoulder, {0.3f, 1.2f, -0.2f}, pole, arm);
    CHECK(!s.clamped && near(s.wrist, {0.3f, 1.2f, -0.2f}));
    CHECK(near(length(s.elbow - s.shoulder), arm.upper, 1e-4f));
    CHECK(near(length(s.wrist - s.elbow), arm.lower, 1e-4f));
    CHECK(s.elbow.y < (s.shoulder.y + s.wrist.y) * 0.5f);  // bends towards the pole (down)
    // out of reach: clamped onto the reach limit along the same direction, never stretched
    s = solve_arm(shoulder, {0, 1.4f, -3}, pole, arm);
    CHECK(s.clamped);
    CHECK(near(length(s.wrist - shoulder), (arm.upper + arm.lower) * kMaxReach, 1e-4f));
    CHECK(near(normalize(s.wrist - shoulder), {0, 0, -1}));
    CHECK(near(length(s.elbow - s.shoulder), arm.upper, 1e-4f) && near(length(s.wrist - s.elbow), arm.lower, 1e-3f));
    // inside the shoulder: pushed out to the minimum
    s = solve_arm(shoulder, shoulder + Vec3{0, 0, -0.001f}, pole, arm);
    CHECK(s.clamped && length(s.wrist - shoulder) >= std::fabs(arm.upper - arm.lower));
    CHECK(finite(s.elbow));
    // target exactly on the pole line: still a finite elbow
    s = solve_arm(shoulder, shoulder + Vec3{0, -0.4f, 0}, pole, arm);
    CHECK(finite(s.elbow) && near(length(s.elbow - s.shoulder), arm.upper, 1e-4f));
    // the body's facing follows the head: a 30 degree threshold, all the way to within 5 degrees, the short way round
    // (docs/VR_BODY_FOLLOW.md)
    {
        const float deg = kPi / 180.0f, enter = 30 * deg, dt = 1.0f / 90.0f;
        auto settle = [&](BodyFollow& b, float head, float seconds, float step) {
            for (float t = 0; t < seconds; t += step) b.update(head, step, enter);
        };
        for (float sign : {1.0f, -1.0f}) {
            for (float turn : {10.0f, 20.0f, 29.0f}) {  // inside the threshold: the body stays
                BodyFollow b;
                settle(b, sign * turn * deg, 2, dt);
                CHECK(b.yaw == 0 && !b.following);
            }
            for (float turn : {31.0f, 45.0f, 90.0f, 179.0f}) {  // beyond it: smoothly round to within 5 degrees
                BodyFollow b;
                b.update(sign * turn * deg, dt, enter);
                CHECK(b.following && std::fabs(b.yaw) < turn * deg);  // not a snap
                CHECK(b.yaw * sign > 0);  // the head's side
                settle(b, sign * turn * deg, 2, dt);
                CHECK(!b.following && std::fabs(wrap_radians(sign * turn * deg - b.yaw)) <= BodyFollow::kExit + 1e-4f);
                const float rest = b.yaw;
                settle(b, sign * turn * deg, 5, dt);  // the head still: no drift
                CHECK(b.yaw == rest);
                // hysteresis: small head moves round the new facing do not start it again
                for (int i = 0; i < 200; ++i) b.update(sign * turn * deg + 0.15f * std::sin(i * 0.3f), dt, enter);
                CHECK(b.yaw == rest);
            }
        }
        // most of a 90 degree turn within half a second, all of it within a second
        BodyFollow q;
        settle(q, 90 * deg, 0.5f, dt);
        CHECK(std::fabs(90 * deg - q.yaw) < 20 * deg);
        settle(q, 90 * deg, 0.5f, dt);
        CHECK(!q.following);
        // across +-180: the short way (170 to -170 is 20 degrees, turned positive)
        BodyFollow w;
        w.set(170 * deg);
        w.update(-135 * deg, dt, enter);
        CHECK(w.following && w.yaw > 170 * deg - 1e-4f);  // moving towards +180, not back through 0
        settle(w, -135 * deg, 2, dt);
        CHECK(std::fabs(wrap_radians(-135 * deg - w.yaw)) <= BodyFollow::kExit + 1e-4f);
        // frame rate independent: 30, 90 and 144 Hz updates are within a few degrees of each other after 0.2 s
        float at[3];
        const float rates[3] = {30, 90, 144};
        for (int i = 0; i < 3; ++i) {
            BodyFollow f;
            settle(f, 90 * deg, 0.2f, 1.0f / rates[i]);
            at[i] = f.yaw;
        }
        CHECK(std::fabs(at[0] - at[1]) < 6 * deg && std::fabs(at[1] - at[2]) < 3 * deg);
        // Link's facing: the view's turn into the game plus the body's yaw. A snap or smooth turn changes only the
        // first, so Link turns by exactly that once; following the head after it changes nothing more
        const float map = 1.0f, body = 0.4f;
        CHECK(near(link_facing(map, body), 1.4f, 1e-5f));
        CHECK(near(link_facing(map + 30 * deg, body) - link_facing(map, body), 30 * deg, 1e-5f));
        CHECK(near(body_yaw_of(link_facing(map, body), map), body, 1e-5f));  // the game's heading back: the same body
        CHECK(near(link_facing(3.0f, 0.5f), wrap_radians(3.5f), 1e-5f));       // wrapped
        // Detached Arms: the body's target turns towards the hands the farther out they reach (forward is -z)
        CHECK(body_follow_yaw(0.3f, false, {1, 0, 0}) == 0.3f);                        // no hands: the head's
        CHECK(body_follow_yaw(0.3f, true, {0.05f, -0.4f, -0.05f}) == 0.3f);            // hands near the body
        CHECK(near(body_follow_yaw(0, true, {-0.6f, 0, 0}), kPi / 2, 1e-4f));          // reaching far left: left
        CHECK(near(body_follow_yaw(0, true, {0, 0, -0.5f}), 0, 1e-4f));                // ahead: ahead
        const float half = body_follow_yaw(0, true, {0.275f, 0, 0});                   // halfway out to the right
        CHECK(half < -0.2f && half > -kPi / 2 + 0.2f);
        CHECK(std::fabs(body_follow_yaw(3.0f, true, {0.6f * std::sin(-3.0f), 0, -0.6f * std::cos(-3.0f)})) > 2.9f);  // across +-180
        // the game keeps Link's facing in everything but standing (wait 4, free wait 5)
        CHECK(body_follow_proc(4) && body_follow_proc(5));
        for (uint32_t proc : {6u, 7u, 8u, 9u, 0x36u, 0x76u, 0x83u}) CHECK(!body_follow_proc(proc));
        // ladders: the view's base turns to Link (docs/VR_BODY_FOLLOW.md, "Ladders")
        CHECK(rig_follows_link_proc(0x38) && rig_follows_link_proc(0x3A) && rig_follows_link_proc(0x3C));
        CHECK(!rig_follows_link_proc(0x37) && !rig_follows_link_proc(0x3D) && !rig_follows_link_proc(4));
        CHECK(near(link_facing(rig_heading_for(2.0f, 0.7f), 0.7f), 2.0f, 1e-5f));  // the inverse of link_facing
        // the turn: the short way across +-180, no overshoot, exactly there at the end, frame-rate independent
        float y = 170 * deg;
        y = turn_towards(y, -170 * deg, 0.01f);
        CHECK(y > 170 * deg);  // towards +180, not back through 0
        for (int i = 0; i < 400; ++i) y = turn_towards(y, -170 * deg, 0.01f);
        CHECK(near(wrap_radians(y + 170 * deg), 0, 1e-5f));
        float a30 = 0, a90 = 0;
        for (int i = 0; i < 15; ++i) a30 = turn_towards(a30, kPi * 0.99f, 1.0f / 30.0f);
        for (int i = 0; i < 45; ++i) a90 = turn_towards(a90, kPi * 0.99f, 1.0f / 90.0f);
        CHECK(std::fabs(a30 - a90) < 6 * deg);
        float o = 0;
        for (int i = 0; i < 1000; ++i) { o = turn_towards(o, 0.5f, 0.016f); CHECK(o <= 0.5f + 1e-5f); }
        // a descent: walking up to the top (the game turns him, the body is his heading), then he turns round to the
        // ladder; the view's base turns until his facing is the body's, the head looking round changes nothing, and
        // leaving the ladder leaves the base where it is (no snap back, nothing kept)
        {
            float map = 0.3f;
            BodyFollow body;
            const float walking = 1.0f;
            body.set(body_yaw_of(walking, map));
            const float onLadder = wrap_radians(walking + kPi);  // procLadderDownStart_init: shape_angle.y - 0x8000
            for (int i = 0; i < 90; ++i) map = turn_towards(map, rig_heading_for(onLadder, body.yaw), 1.0f / 90.0f);
            CHECK(std::fabs(wrap_radians(link_facing(map, body.yaw) - onLadder)) < 5 * deg);  // within a second
            for (int i = 0; i < 180; ++i) map = turn_towards(map, rig_heading_for(onLadder, body.yaw), 1.0f / 90.0f);
            CHECK(near(wrap_radians(link_facing(map, body.yaw) - onLadder), 0, 1e-4f));
            const float settled = map;
            for (int i = 0; i < 90; ++i) map = turn_towards(map, rig_heading_for(onLadder, body.yaw), 1.0f / 90.0f);
            CHECK(map == settled);  // stays put: no drift while he climbs
            CHECK(near(map, wrap_radians(0.3f + kPi), 1e-4f));  // exactly the half turn, once
        }
        // lock-on (docs/VR_BODY_FOLLOW.md, "Lock-on"): locked onto an actor (8, 9) starts it; Z with nothing to lock
        // onto (7), moving, standing and attacks do not; side steps, the back jump and the guard keep it once begun
        CHECK(lock_on_proc(8) && lock_on_proc(9));
        for (uint32_t proc : {4u, 5u, 6u, 7u, 0x0Au, 0x22u, 0x41u}) CHECK(!lock_on_proc(proc));
        for (uint32_t proc : {8u, 9u, 0x0Au, 0x0Bu, 0x0Cu, 0x22u, 0x23u}) CHECK(lock_on_keeps(proc));
        for (uint32_t proc : {4u, 6u, 7u, 0x41u}) CHECK(!lock_on_keeps(proc));
        for (uint32_t proc : {0x5Du, 0x60u, 0x62u, 0x64u}) CHECK(lock_on_keeps(proc) && !lock_on_proc(proc));  // (a parry's moves)
        {
            LockOnView v;
            CHECK(!v.update(0x0A, 0.4f) && !v.active);              // a side step alone is no lock-on
            CHECK(v.update(8, 0.4f) && near(v.anchor, 0.4f, 1e-6f));  // begun: the head's yaw then
            CHECK(v.update(0x0A, 1.5f) && v.update(9, -2.0f) && near(v.anchor, 0.4f, 1e-6f));  // head turns: the same
            CHECK(!v.update(7, 0.0f) && !v.active);                 // the target lost (Z still held): ended
            CHECK(v.update(9, -1.0f) && near(v.anchor, -1.0f, 1e-6f));  // a new lock-on: the head's yaw now
            v.reset();
            CHECK(!v.active);
        }
        // the view during a lock-on: walking (the body Link's heading), then locked onto a target to his right; the
        // base turns until his facing (the game's, to the target) maps onto the anchor, the head looking round
        // meanwhile changes nothing, a moving target and a switch are followed, and the end leaves the base (no snap)
        for (const float rate : {30.0f, 90.0f, 144.0f}) {
            float map = 0.3f;
            BodyFollow body;
            const float walking = 1.0f;
            body.set(body_yaw_of(walking, map));
            LockOnView v;
            const float headAtLock = 0.2f;
            CHECK(v.update(8, headAtLock));
            float target = wrap_radians(walking + 1.4f);  // the game turns him to the target
            const auto step = [&](float head) {
                v.update(9, head);
                map = turn_towards(map, rig_heading_for(target, v.anchor), 1.0f / rate);
                body.set(body_yaw_of(target, map));
            };
            for (int i = 0; i < int(rate); ++i) step(headAtLock + 0.8f * std::sin(i * 0.2f));  // a second, looking round
            CHECK(std::fabs(wrap_radians(link_facing(map, v.anchor) - target)) < 5 * deg);
            for (int i = 0; i < int(rate); ++i) step(-1.0f);
            CHECK(near(wrap_radians(link_facing(map, v.anchor) - target), 0, 1e-4f));  // in front of where you looked
            CHECK(near(wrap_radians(body.yaw - headAtLock), 0, 1e-4f));               // the shoulders face it too
            const float settled = map;
            for (int i = 0; i < int(rate); ++i) step(2.5f);  // the head alone: the view's base stays put
            CHECK(map == settled);
            for (int i = 0; i < 2 * int(rate); ++i) {         // the target moves round him at 40 degrees a second
                target = wrap_radians(target + 40 * deg / rate);
                step(0);
            }
            CHECK(std::fabs(wrap_radians(link_facing(map, v.anchor) - target)) < 12 * deg);  // kept up, a little behind
            target = wrap_radians(target - 2.0f);              // switched to another target behind him
            for (int i = 0; i < 2 * int(rate); ++i) step(0);
            CHECK(near(wrap_radians(link_facing(map, v.anchor) - target), 0, 1e-4f));
            const float atEnd = map;
            CHECK(!v.update(4, 0));                            // the lock ends: the base stays where it is
            CHECK(map == atEnd);
        }
        // ledges (docs/VR_BODY_FOLLOW.md, "Ledges"): every hang action, nothing next to them
        for (uint32_t proc = 0x2B; proc <= 0x31; ++proc) CHECK(hang_proc(proc) && rig_follows_link_proc(proc));
        CHECK(!hang_proc(0x2A) && !hang_proc(0x32) && !rig_follows_link_proc(0x2A) && !rig_follows_link_proc(0x32));
        CHECK(!hang_proc(0x27) && !rig_follows_link_proc(0x27));  // falling off: the view is free again
        // sidling along a wall (docs/VR_BODY_FOLLOW.md, "Walls"): its four actions, the base following his animated
        // head's yaw (from head joint to eye point), not his model's or the way he slides; flat or broken: the model's
        for (uint32_t proc = 0x13; proc <= 0x16; ++proc) CHECK(sidle_proc(proc) && rig_follows_link_proc(proc));
        CHECK(!sidle_proc(0x12) && !sidle_proc(0x17) && !rig_follows_link_proc(0x12) && !rig_follows_link_proc(0x17));
        CHECK(link_frame_angle(0x15, int16_t(0x1000 + 0x4000), 0x1000) == 0x1000);  // his frame: not the slide's
        {
            const float out = 1.0f;                                   // his model faces away from the wall
            const Vec3 lookLeft = Vec3{std::sin(out + 1.2f), 0.3f, std::cos(out + 1.2f)} * 18.0f;  // head along it
            CHECK(near(rig_facing(0x15, out, lookLeft), wrap_radians(out + 1.2f), 1e-4f));
            CHECK(near(rig_facing(0x15, out, Vec3{lookLeft.x, -9.0f, lookLeft.z}), wrap_radians(out + 1.2f), 1e-4f));  // pitch ignored
            const Vec3 lookRight = Vec3{std::sin(out - 1.2f), 0, std::cos(out - 1.2f)} * 18.0f;
            CHECK(near(rig_facing(0x16, out, lookRight), wrap_radians(out - 1.2f), 1e-4f));
            CHECK(rig_facing(0x15, out, Vec3{0.5f, 18, 0.5f}) == out);          // no clear facing: the model's
            CHECK(rig_facing(0x15, out, Vec3{NAN, 0, 1}) == out);
            CHECK(rig_facing(0x2F, out, lookLeft) == out && rig_facing(0x3C, out, lookLeft) == out);  // ledge, ladder
            // the base turns to the head's yaw and settles, sliding either way; leaving keeps it (no snap back)
            float map = 0.2f;
            BodyFollow body;
            body.set(body_yaw_of(out, map));
            for (const Vec3& look : {lookLeft, lookRight, lookLeft}) {
                const float target = rig_facing(0x15, out, look);
                for (int i = 0; i < 270; ++i) map = turn_towards(map, rig_heading_for(target, body.yaw), 1.0f / 90.0f);
                CHECK(near(wrap_radians(link_facing(map, body.yaw) - target), 0, 1e-4f));
            }
        }
        // his frame on a ledge is his model's facing, not the way he slides (procHangMove_init: shape_angle.y +- 0x4000);
        // everywhere else the way he moves, as before
        CHECK(link_frame_angle(0x2F, int16_t(0x1000 + 0x4000), 0x1000) == 0x1000);
        CHECK(link_frame_angle(0x2F, int16_t(0x1000 - 0x4000), 0x1000) == 0x1000);
        CHECK(link_frame_angle(0x2E, 0x1000, 0x1000) == 0x1000);
        CHECK(link_frame_angle(6, 0x2000, 0x1000) == 0x2000);     // moving: as before
        CHECK(link_frame_angle(7, int16_t(0x1000 + 0x8000), 0x1000) == 0x1000);  // stepping back (Z): his model's facing
        CHECK(link_frame_angle(0x3C, 0x2000, 0x1000) == 0x2000);  // a ladder: as before
        // stepping off an edge (he turns round to the wall), then sliding left, right and back: the view's base turns
        // to his facing once and stays there while he slides either way, whatever the head does; letting go leaves it
        {
            float map = -0.4f;
            BodyFollow body;
            const float walking = 2.5f;
            body.set(body_yaw_of(walking, map));
            const int16_t wall = int16_t(int(walking / kPi * 32768.0f) - 0x8000);
            const float facing = s16_to_radians(wall);
            for (int i = 0; i < 270; ++i) map = turn_towards(map, rig_heading_for(facing, body.yaw), 1.0f / 90.0f);
            CHECK(near(wrap_radians(link_facing(map, body.yaw) - facing), 0, 1e-4f));
            const float settled = map;
            for (int16_t travel : {int16_t(wall + 0x4000), int16_t(wall - 0x4000), int16_t(wall + 0x4000), wall}) {
                const float frame = s16_to_radians(link_frame_angle(0x2F, travel, wall));
                CHECK(near(wrap_radians(frame - facing), 0, 1e-6f));  // the frame never swings a quarter round
                for (int i = 0; i < 90; ++i)
                    map = turn_towards(map, rig_heading_for(s16_to_radians(wall), body.yaw), 1.0f / 90.0f);
                CHECK(map == settled);
            }
            // falling off (proc 0x27): no longer Link's; the body's facing is still his, so nothing jumps
            CHECK(!rig_follows_link_proc(0x27));
            CHECK(near(wrap_radians(body_yaw_of(facing, map) - body.yaw), 0, 1e-4f));
        }
        // set (the game turned him) stops any follow at once
        BodyFollow g;
        g.update(90 * deg, dt, enter);
        g.set(1.0f);
        CHECK(!g.following && near(g.yaw, 1.0f, 1e-5f));
    }
    // an item moved to Link's other hand (the shield from his right to his left): mirrored with his hands' mirror,
    // the item's axis across his body turned back. Held upright with its face forward in the right hand, it is upright
    // with its face forward in the left, mirrored across his body; applied unchanged (the bug) it was not
    {
        const Vec3 right{1, 0, 0};                                   // Link's right; he faces +Z
        const Quat R = axis_angle(normalize(Vec3{1, 2, 3}), 0.7f);   // his right hand's frame
        const Vec3 sign{1, 1, -1};                                   // his rig's hand mirror (a rotation again)
        auto reflect = [&](Vec3 v) { return v - right * (2.0f * dot(v, right)); };
        const Vec3 lc[3] = {reflect(rotate(R, {1, 0, 0})) * sign.x, reflect(rotate(R, {0, 1, 0})) * sign.y,
                            reflect(rotate(R, {0, 0, 1})) * sign.z};
        const Quat L = normalize(from_basis(lc[0], lc[1], lc[2]));   // his left hand's frame
        CHECK(near(dot(cross(lc[0], lc[1]), lc[2]), 1.0f, 1e-4f));
        const Quat S = from_basis({1, 0, 0}, {0, 1, 0}, {0, 0, 1});  // the shield: x across, y its top, z its face
        const Vec3 handPos{0.2f, 1.0f, 0.1f}, shieldPos{0.25f, 0.95f, 0.18f};
        const Quat localRot = normalize(conjugate(R) * S);
        const Vec3 localPos = rotate(conjugate(R), shieldPos - handPos);
        const int across = across_axis(S, right);
        CHECK(across == 0);
        Quat mr;
        Vec3 mp;
        mirror_held(localRot, localPos, sign, across, mr, mp);
        const Quat W = normalize(L * mr);
        const Vec3 leftHand = reflect(handPos);
        CHECK(dot(rotate(W, {0, 1, 0}), {0, 1, 0}) > 0.999f);  // its top up
        CHECK(dot(rotate(W, {0, 0, 1}), {0, 0, 1}) > 0.999f);  // its face forward, not backward
        CHECK(length(leftHand + rotate(L, mp) - reflect(shieldPos)) < 1e-4f);  // in the left hand, mirrored
        const Quat old = normalize(L * localRot);  // the right hand's attachment applied unchanged
        CHECK(dot(rotate(old, {0, 1, 0}), {0, 1, 0}) < 0.99f || dot(rotate(old, {0, 0, 1}), {0, 0, 1}) < 0.99f);
        // a wrist turn: the hand and the shield turn together, nothing flips
        const Quat twist = axis_angle({0, 0, 1}, 1.2f);
        const Quat Wt = normalize(normalize(twist * L) * mr);
        CHECK(near(dot(rotate(Wt, {0, 1, 0}), rotate(twist, rotate(W, {0, 1, 0}))), 1.0f, 1e-4f));
        // the sword's case: the blade's axis is never the one turned back
        CHECK(across_axis(S, right, {1, 0, 0}) != 0);
    }
    // shoulders turn with the body's yaw, not the head's pitch
    const Vec3 r = shoulder_position(Pose{axis_angle({1, 0, 0}, 0.8f), {0, 1.6f, 0}}, 0, 1);
    CHECK(r.x > 0 && r.y < 1.6f);
}

// a blade swung through an arc about the shoulder: the arm carries the hand (the blade's root) round with it
static Blade arc_blade(float angle) {
    const Vec3 root{0.45f * std::sin(angle), 1.2f, -0.45f * std::cos(angle)};
    const Vec3 dir = normalize(Vec3{std::sin(angle), 0, -std::cos(angle)});
    return {root, root + dir * 0.85f};
}

// the Deku Leaf's quick swings up or down (vr_swing.h FlapDetector)
static void test_flap() {
    Config c;
    FlapDetector f;
    f.configure(c);
    const float dt = 1.0f / 90.0f;
    auto run = [&](Vec3 from, Vec3 velocity, int frames) {
        int got = 0, n = 0;
        for (int i = 0; i <= frames; ++i)
            if (const int r = f.update(from + velocity * (float(i) * dt), dt)) got = r, ++n;
        return n == 1 ? got : n ? 99 : 0;
    };
    // (2026-11-11, the user's choice: the quick up and down swings' checks removed, no longer required)
    CHECK(run({0, 1, -0.4f}, {0, 0.3f, 0}, 60) == 0);    // slow: none
    f.reset();
    CHECK(run({0, 1, -0.4f}, {3.2f, 0.3f, 0}, 12) == 0);  // quick, across: none
    f.reset();
    CHECK(run({0, 1, -0.4f}, {0, -3.2f, 0}, 3) == 0);    // quick, but not far enough
    // a second swing only after the hand has slowed
    f.reset();
    run({0, 1, -0.4f}, {0, -3.2f, 0}, 12);
    for (int i = 0; i < 10; ++i) f.update({0, 0.57f, -0.4f}, dt);  // still, but too soon (kCooldown)
    CHECK(run({0, 0.57f, -0.4f}, {0, 3.2f, 0}, 12) == 0);
}
static void test_swing() {
    Config c;
    SwingDetector d(c);
    const float dt = 1.0f / 90.0f;
    // idle movement: slow, never a swing
    for (int i = 0; i < 90; ++i) {
        const SwingEvent e = d.update(arc_blade(0.2f * std::sin(i * 0.05f)), dt, 0);
        CHECK(!e.started);
    }
    CHECK(d.phase() == SwingPhase::Idle);
    // velocity: the hand (the blade's root) moving 1 cm per 1/90 s is 0.9 m/s; the tip alone moving is none (a wrist turn)
    d.reset();
    d.update({{0, 1, 0}, {0, 1, -0.85f}}, dt, 0);
    d.update({{0.01f, 1, 0}, {0.01f, 1, -0.85f}}, dt, 0);
    CHECK(near(d.speed(), 0.9f, 1e-3f) && near(d.tip_velocity(), {0.9f, 0, 0}, 1e-3f));
    d.update({{0.01f, 1, 0}, {0.3f, 1, -0.8f}}, dt, 0);
    CHECK(d.speed() == 0);
    // a wrist turn alone (the blade swung 120 degrees about the hand, fast): never a swing, never an attack
    {
        SwingDetector w(c);
        int any = 0;
        for (int i = 0; i < 30; ++i) {
            const float a = -1.0f + 0.07f * float(i);
            const Vec3 root{0.2f, 1.1f, -0.3f};
            const SwingEvent s = w.update({root, root + normalize(Vec3{std::sin(a), 0, -std::cos(a)}) * 0.85f}, dt, 0);
            any += s.started + s.full;
        }
        CHECK(any == 0);
    }
    // a fast horizontal swing to the right: starts after swingMinTime, classified, ends with hysteresis
    d.reset();
    float angle = -1.2f;
    int started = 0, ended = 0, startedAt = -1;
    SwingKind kind = SwingKind::Vertical;
    int side = 0;
    for (int i = 0; i < 60; ++i) {
        const float rate = i < 25 ? 8.0f : 0.5f;  // rad/s: a swing, then nearly still
        angle += rate * dt;
        const SwingEvent e = d.update(arc_blade(angle), dt, 0);
        if (e.started) { ++started; startedAt = i; kind = e.kind; side = e.side; }
        if (e.ended) ++ended;
    }
    CHECK(started == 1 && ended == 1);
    // not on the first fast frame. (This arc starts moving mostly forward, so since 2026-11-05 it starts as a stab
    // would: after a quarter of swingMinTime, vr_swing.h kStabForward; still not on the first fast frame)
    CHECK(startedAt >= 2 && startedAt >= int(0.25f * c.swingMinTime / dt) - 1);
    CHECK(kind == SwingKind::Horizontal && side == 1);
    // cooldown: a second swing the same way does not start until the cooldown is over
    {
        SwingDetector e(c);
        float a = -1.0f;
        int starts = 0;
        for (int i = 0; i < 12; ++i) { a += 8.0f * dt; starts += e.update(arc_blade(a), dt, 0).started; }
        for (int i = 0; i < 3; ++i) e.update(arc_blade(a), dt, 0);  // stop: ends, cooldown starts
        for (int i = 0; i < 6; ++i) { a += 8.0f * dt; starts += e.update(arc_blade(a), dt, 0).started; }
        CHECK(starts == 1);  // within 0.25 s of the end
        CHECK(e.phase() != SwingPhase::Active);
    }
    // back the other way (TPVR's reversal re-arm): after a stop within the cooldown, and in a fast back and forth that
    // never slows down, each way is a swing
    {
        SwingDetector e(c);
        float a = -1.0f;
        int starts = 0, ends = 0;
        for (int i = 0; i < 12; ++i) { a += 8.0f * dt; starts += e.update(arc_blade(a), dt, 0).started; }
        for (int i = 0; i < 3; ++i) ends += e.update(arc_blade(a), dt, 0).ended;
        for (int i = 0; i < 12; ++i) { a -= 8.0f * dt; starts += e.update(arc_blade(a), dt, 0).started; }
        CHECK(starts == 2 && ends == 1);
        SwingDetector f(c);
        float b = -0.6f;
        starts = ends = 0;
        for (int k = 0; k < 4; ++k)  // four sweeps at 8 rad/s, turning at the ends without stopping
            for (int i = 0; i < 14; ++i) {
                b += (k % 2 ? -8.0f : 8.0f) * dt;
                const SwingEvent s = f.update(arc_blade(b), dt, 0);
                starts += s.started;
                ends += s.ended;
            }
        CHECK(starts == 4 && ends == 3);
    }
    // a full swing: once the blade has turned through swingFullDegrees (35) or the tip carried swingFullDistance (0.3 m),
    // once per swing, across or down; a short flick, a thrust, an upward swing and a wind-up never are
    {
        SwingDetector f(c);
        float a = -0.6f;
        int fulls = 0, fullAt = -1, startAt = -1, side = 0;
        for (int i = 0; i < 30; ++i) {  // 8 rad/s for 30 frames: 2.7 rad of blade turn, tip 0.85 m out
            a += 8.0f * dt;
            const SwingEvent s = f.update(arc_blade(a), dt, 0);
            if (s.started) startAt = i;
            if (s.full) { ++fulls; fullAt = i; side = s.fullSide; CHECK(s.fullKind == SwingKind::Horizontal); }
        }
        CHECK(fulls == 1 && side == 1 && startAt >= 0);
        // by swingAcrossDistance of the hand's travel (0.45 m from the shoulder at 8 rad/s: 3.6 m/s) from the swing's start
        CHECK(fullAt - startAt <= int(c.swingAcrossDistance / (3.6f * dt)) + 2);
        SwingDetector g(c);  // a short swing: 9 degrees about the shoulder, 0.07 m of the hand's travel
        float b = 0;
        fulls = 0;
        for (int i = 0; i < 2; ++i) { b += 8.0f * dt; fulls += g.update(arc_blade(b), dt, 0).full; }
        for (int i = 0; i < 30; ++i) fulls += g.update(arc_blade(b), dt, 0).full;
        CHECK(fulls == 0);
        // up and down in the body's frame: the blade turning about the body's x axis
        auto pitched = [](float angle) {  // the arm (0.45 m) carries the hand round the shoulder
            const Vec3 dir = normalize(Vec3{0, std::sin(angle), -std::cos(angle)});
            const Vec3 root = Vec3{0.2f, 1.4f, -0.1f} + dir * 0.45f;
            return Blade{root, root + dir * 0.85f};
        };
        SwingDetector h(c), u(c);
        float p = 1.2f, q = -1.2f;
        int down = 0, up = 0;
        for (int i = 0; i < 30; ++i) {
            p -= 8.0f * dt;
            q += 8.0f * dt;
            const SwingEvent sd = h.update(pitched(p), dt, 0);
            if (sd.full) { ++down; CHECK(sd.fullKind == SwingKind::Vertical); }
            up += u.update(pitched(q), dt, 0).full;
        }
        CHECK(down == 1 && up == 0);
        // the arm carries the blade across without turning it (0.6 m to the left): full, to the left; straight forward
        // along the blade (a thrust): full, a thrust; straight back (a wind-up), or forward with the blade upright (a
        // reach): never
        auto carried = [](Vec3 offset) {
            const Vec3 root = Vec3{0.2f, 1.0f, -0.3f} + offset;
            return Blade{root, root + Vec3{0, 0.3f, -0.8f}};
        };
        SwingDetector arm(c), thrust(c), back(c), reach(c);
        int armFull = 0, armSide = 0, thrustFull = 0, backFull = 0, reachFull = 0;
        for (int i = 0; i <= 20; ++i) {
            const float k = float(i) / 20.0f;
            const SwingEvent s = arm.update(carried({-0.6f * k, 0, 0}), dt, 0);
            if (s.full) { ++armFull; armSide = s.fullSide; CHECK(s.fullKind == SwingKind::Horizontal); }
            const SwingEvent t = thrust.update(carried({0, 0, -0.6f * k}), dt, 0);
            if (t.full) { ++thrustFull; CHECK(t.fullKind == SwingKind::Thrust); }
            backFull += back.update(carried({0, 0.1f * k, 0.6f * k}), dt, 0).full;
            const Vec3 root = Vec3{0.2f, 1.0f, -0.3f} + Vec3{0, 0, -0.6f * k};
            reachFull += reach.update(Blade{root, root + Vec3{0, 0.85f, -0.1f}}, dt, 0).full;
        }
        CHECK(armFull == 1 && armSide == -1 && thrustFull == 1 && backFull == 0 && reachFull == 0);
        // locked on, an overhead chop (2026-11-06, "vertical slice still misses": 43 of 55 were taken for thrusts): the
        // hand first carried 0.15 m forward with the blade raised, then 0.45 m down as the blade comes down. The
        // vertical slash, never a thrust; a level stab locked on is still a thrust
        {
            SwingDetector chop(c), stab(c);
            chop.set_locked_on(true);
            stab.set_locked_on(true);
            int chopFull = 0, chopVertical = 0, stabFull = 0, stabThrust = 0;
            for (int i = 0; i <= 20; ++i) {
                const float k = float(i) / 20.0f;
                const float f = std::min(k * 3.0f, 1.0f), d = std::max(0.0f, (k - 1.0f / 3.0f) * 1.5f);
                const Vec3 root = Vec3{0.2f, 1.6f, -0.2f} + Vec3{0, -0.45f * d, -0.15f * f - 0.05f * d};
                const float a = 1.9f - 2.7f * k;  // the blade from over the head (109 degrees) to 46 degrees down
                const SwingEvent s = chop.update(Blade{root, root + Vec3{0, 0.9f * std::sin(a), -0.9f * std::cos(a)}}, dt, 0);
                if (s.full) { ++chopFull; chopVertical += s.fullKind == SwingKind::Vertical; }
                const SwingEvent t = stab.update(carried({0, 0, -0.6f * k}), dt, 0);
                if (t.full) { ++stabFull; stabThrust += t.fullKind == SwingKind::Thrust; }
            }
            CHECK(chopFull == 1 && chopVertical == 1 && stabFull == 1 && stabThrust == 1);
        }
        // locked on, a PSVR2 player's chop (2026-11-06: 18 of 22 taken for thrusts): a flat push 0.3 m forward while the
        // blade comes down from 80 to 30 degrees up, then 0.6 m down and 0.4 m back as it turns on to 80 degrees down.
        // The vertical slash. A thrust with the blade held at 25 degrees up is still a thrust, and so is one not locked on
        {
            SwingDetector chop(c), stab(c), loose(c);
            chop.set_locked_on(true);
            stab.set_locked_on(true);
            int chopFull = 0, chopVertical = 0, stabFull = 0, stabThrust = 0, looseThrust = 0;
            const float deg = kPi / 180.0f;
            for (int i = 0; i <= 24; ++i) {
                const float k = float(i) / 24.0f;
                const float push = std::min(k / 0.4f, 1.0f), drop = std::max(0.0f, (k - 0.4f) / 0.6f);
                const Vec3 root = Vec3{0.2f, 1.5f, -0.2f} + Vec3{0, -0.6f * drop, -0.3f * push + 0.4f * drop};
                const float a = (k < 0.4f ? 80.0f - 50.0f * push : 30.0f - 110.0f * drop) * deg;
                const SwingEvent s = chop.update(Blade{root, root + Vec3{0, 0.9f * std::sin(a), -0.9f * std::cos(a)}}, dt, 0);
                if (s.full) { ++chopFull; chopVertical += s.fullKind == SwingKind::Vertical; }
                const Vec3 sr = Vec3{0.2f, 1.2f, -0.2f} + Vec3{0, 0, -0.5f * k};
                const Blade held{sr, sr + Vec3{0, 0.9f * std::sin(25 * deg), -0.9f * std::cos(25 * deg)}};
                const SwingEvent t = stab.update(held, dt, 0);
                if (t.full) { ++stabFull; stabThrust += t.fullKind == SwingKind::Thrust; }
                const SwingEvent u = loose.update(held, dt, 0);
                if (u.full) looseThrust += u.fullKind == SwingKind::Thrust;
            }
            CHECK(chopFull == 1 && chopVertical == 1 && stabFull == 1 && stabThrust == 1 && looseThrust == 1);
        }
        // (2026-11-06, "make it easier to do the slice") a chop further forward than down (0.6 m and 0.5, the blade from 60
        // degrees up to 60 down), locked on and not: the vertical slash, where it was no attack. A slow chop straight
        // down (1.3 m/s, 0.4 m) not locked on: the vertical slash too. A stab aimed 30 degrees down with the blade along
        // it: a thrust... never the slash; and the hand only lowered at 0.6 m/s: nothing
        {
            const float deg = kPi / 180.0f;
            SwingDetector diagLocked(c), diagLoose(c), slow(c), downStab(c), lower(c);
            diagLocked.set_locked_on(true);
            int diagLockedV = 0, diagLooseV = 0, slowV = 0, slowFull = 0, downStabSlash = 0, lowerFull = 0;
            for (int i = 0; i <= 24; ++i) {
                const float k = float(i) / 24.0f;
                const Vec3 root = Vec3{0.2f, 1.5f, -0.2f} + Vec3{0, -0.5f * k, -0.6f * k};  // (his: 0.59 down, 0.64 forward)
                const float a = (60.0f - 120.0f * k) * deg;
                const Blade bl{root, root + Vec3{0, 0.9f * std::sin(a), -0.9f * std::cos(a)}};
                const SwingEvent s = diagLocked.update(bl, dt, 0);
                if (s.full) diagLockedV += s.fullKind == SwingKind::Vertical;
                const SwingEvent u = diagLoose.update(bl, dt, 0);
                if (u.full) diagLooseV += u.fullKind == SwingKind::Vertical;
                const Vec3 dr = Vec3{0.2f, 1.3f, -0.2f} + Vec3{0, -0.15f * k, -0.26f * k};
                const SwingEvent t = downStab.update(Blade{dr, dr + Vec3{0, -0.9f * std::sin(30 * deg), -0.9f * std::cos(30 * deg)}}, dt, 0);
                if (t.full && t.fullKind == SwingKind::Vertical) ++downStabSlash;
            }
            // slow: 1.3 m/s down for 0.4 m (about 28 frames at 90 Hz), the blade turning from up to forward
            const int slowFrames = int(0.4f / (1.3f * dt));
            for (int i = 0; i <= slowFrames + 4; ++i) {
                const float k = std::min(float(i) / float(slowFrames), 1.0f);
                const Vec3 root = Vec3{0.2f, 1.6f, -0.3f} + Vec3{0, -0.4f * k, 0};
                const float a = (70.0f - 80.0f * k) * deg;
                const SwingEvent s = slow.update(Blade{root, root + Vec3{0, 0.9f * std::sin(a), -0.9f * std::cos(a)}}, dt, 0);
                if (s.full) { ++slowFull; slowV += s.fullKind == SwingKind::Vertical; }
            }
            const int lowerFrames = int(0.4f / (0.6f * dt));
            for (int i = 0; i <= lowerFrames; ++i) {
                const Vec3 root = Vec3{0.2f, 1.6f, -0.3f} + Vec3{0, -0.4f * float(i) / float(lowerFrames), 0};
                lowerFull += lower.update(Blade{root, root + Vec3{0, 0.3f, -0.8f}}, dt, 0).full;
            }
            CHECK(diagLockedV == 1 && diagLooseV == 1 && slowFull == 1 && slowV == 1 && downStabSlash == 0 &&
                  lowerFull == 0);
        }
        // judged on its last frame too: the swing reaches 0.3 m only on the frame it slows down
        SwingDetector last(c);
        int lastFull = 0;
        float y = 0, startY = 1;
        const float full = c.swingDownDistance;
        for (int i = 0; i < 40 && (startY > 0 || startY - (y - 0.03f) < full - 0.04f); ++i) {  // 2.7 m/s down, well short of it
            y -= 0.03f;
            const SwingEvent s = last.update(carried({0, y, 0}), dt, 0);
            if (s.started) startY = y;
            lastFull += s.full;
        }
        CHECK(lastFull == 0 && startY <= 0);
        y = startY - (full - 0.005f);  // still fast (above swingEndSpeed), just short of it
        lastFull += last.update(carried({0, y, 0}), dt, 0).full;
        CHECK(lastFull == 0);
        y = startY - (full + 0.003f);  // 0.7 m/s: slowing down (below swingEndSpeed) and past it on the same frame
        const SwingEvent slow = last.update(carried({0, y, 0}), dt, 0);
        CHECK(slow.ended && slow.full && slow.fullKind == SwingKind::Vertical);
    }
    // a one-frame tracking glitch (the tip 0.5 m away in 1/90 s: 45 m/s) is not a swing
    {
        SwingDetector g(c);
        g.update(arc_blade(0), dt, 0);
        Blade far = arc_blade(0);
        far.tip = far.tip + Vec3{0.5f, 0, 0};
        CHECK(!g.update(far, dt, 0).started && g.speed() == 0);
        CHECK(!g.update(arc_blade(0), dt, 0).started && g.phase() == SwingPhase::Idle);
    }
    // a hitch (long frame) or a teleported blade is not a swing
    d.reset();
    d.update(arc_blade(0), dt, 0);
    SwingEvent e = d.update(arc_blade(2.0f), 0.5f, 0);
    CHECK(!e.started && d.speed() == 0);
    // thrust and vertical classification
    int s2 = 0;
    CHECK(classify({0, 0, -3}, {0, 0, -1}, 0, &s2) == SwingKind::Thrust);
    CHECK(classify({0, -3, -0.5f}, {0, 0.2f, -1}, 0, &s2) == SwingKind::Vertical);
    CHECK(classify({0, 3, 0}, {0, 0, -1}, 0, &s2) == SwingKind::Rising);
    CHECK(classify({-3, 0, 0}, {0, 0, -1}, 0, &s2) == SwingKind::Horizontal && s2 == -1);
    // the body's yaw is taken into account: "right" of a body turned 90 degrees left is -Z
    CHECK(classify({0, 0, -3}, {0, 1, 0}, kPi / 2, &s2) == SwingKind::Horizontal && s2 == 1);
    // non-finite input is ignored
    e = d.update({{NAN, 0, 0}, {0, 0, 0}}, dt, 0);
    CHECK(!e.started);
}

// (docs/VR_SWORD_COMBAT_PLAN.md, stage 1) the sword's motion from its poses at the headset's frame rate
static void test_sword_motion() {
    // angular velocity from two orientations: 90 degrees/s about +Y, measured over 1/90 s
    const float dt = 1.0f / 90.0f, w = kPi / 2;
    const Vec3 av = angular_velocity(Quat{}, yaw_quat(w * dt), dt);
    CHECK(near(av, {0, w, 0}, 1e-3f));
    // the shortest way round: q and -q are the same orientation
    const Quat q = yaw_quat(w * dt);
    CHECK(near(angular_velocity(Quat{}, Quat{-q.x, -q.y, -q.z, -q.w}, dt), {0, w, 0}, 1e-3f));
    CHECK(near(angular_velocity(Quat{}, Quat{}, dt), {}));
    CHECK(near(angular_velocity(Quat{}, q, 0), {}));
    // a wrist flick: the root still, the sword turning 10 rad/s about +Y with the blade along -Z. A point 0.85 m down
    // the blade moves at 8.5 m/s, all across the blade; the root not at all
    SwordMotion m;
    const double t0 = 100.0;
    for (int i = 0; i <= 9; ++i) CHECK(m.push(t0 + i * dt, Pose{yaw_quat(10.0f * dt * float(i)), {0, 1, 0}}));
    CHECK(m.count() == 10 && m.pushed() == 10 && m.glitches() == 0);
    CHECK(near(m.mean_step(), dt, 1e-5f));
    const BladeImpact tip = SwordMotion::impact_at(m.latest(), 0.85f);
    CHECK(near(tip.speed, 8.5f, 0.02f) && tip.acrossShare > 0.999f);
    CHECK(near(tip.angularSpeed, 10.0f, 0.01f));
    CHECK(SwordMotion::impact_at(m.latest(), 0.0f).speed < 1e-3f);
    // v + w x r: about +Y, the tip's velocity is w x (the blade's direction now, turned 1 radian from -Z)
    CHECK(near(SwordMotion::point_velocity(m.latest(), 1.0f),
               cross({0, 10.0f, 0}, rotate(m.latest().pose.orientation, {0, 0, -1})), 0.02f));
    // a stab: the root moving along the blade at 3 m/s, no turn: all along the blade
    SwordMotion stab;
    for (int i = 0; i <= 3; ++i) stab.push(i * dt, Pose{Quat{}, {0, 0, -3.0f * dt * float(i)}});
    const BladeImpact st = stab.peak_impact(0.85f, 0.1f);
    CHECK(near(st.speed, 3.0f, 1e-2f) && st.acrossShare < 0.01f);
    // the same time again, or older: not taken; a gap (a hitch) measures no velocity
    CHECK(!stab.push(3 * dt, Pose{Quat{}, {}}));
    CHECK(stab.push(3 * dt + 0.5, Pose{Quat{}, {5, 0, 0}}) && stab.gaps() == 1 && near(stab.latest().velocity, {}));
    // a tracking glitch (a 1 m jump in one frame: 90 m/s): counted, the motion carried on as it was
    SwordMotion g;
    g.push(0, Pose{Quat{}, {}});
    g.push(dt, Pose{Quat{}, {0.01f, 0, 0}});
    g.push(2 * dt, Pose{Quat{}, {1.0f, 0, 0}});
    CHECK(g.glitches() == 1 && near(g.latest().velocity, {0.9f, 0, 0}, 1e-2f));
    CHECK(!g.push(3 * dt, Pose{Quat{}, {NAN, 0, 0}}));
    // the peak over a window: a fast frame 50 ms ago is found in 0.1 s, not in 20 ms
    SwordMotion p;
    for (int i = 0; i <= 12; ++i) {
        const float x = i <= 5 ? 0.0f : (i == 6 ? 0.05f : 0.05f + 0.001f * float(i - 6));
        p.push(i * dt, Pose{Quat{}, {x, 0, 0}});
    }
    CHECK(p.peak_impact(0.5f, 0.1f).speed > 4.0f);   // 0.05 m in 1/90 s: 4.5 m/s, 6 frames ago
    CHECK(p.peak_impact(0.5f, 0.02f).speed < 0.2f);  // the last two frames: 0.09 m/s
    // the ring keeps the newest kHistory samples
    SwordMotion r;
    for (int i = 0; i < SwordMotion::kHistory * 3; ++i) r.push(i * dt, Pose{Quat{}, {}});
    CHECK(r.count() == SwordMotion::kHistory && near(float(r.latest().time), float((SwordMotion::kHistory * 3 - 1) * dt), 1e-4f));
    CHECK(near(float(r.sample(r.count() - 1).time), float((SwordMotion::kHistory * 2) * dt), 1e-4f));
    // where along the blade a hit lies
    CHECK(near(blade_fraction({0, 0, 0}, {0, 0, -100}, {5, 0, -60}), 0.6f));
    CHECK(near(blade_fraction({0, 0, 0}, {0, 0, -100}, {0, 0, 50}), 0.0f));
    CHECK(near(blade_fraction({0, 0, 0}, {0, 0, -100}, {NAN, 0, 0}), 1.0f));
    // power: the game's own unless the setting is on and the strike fast enough
    CHECK(impact_attack_power(9.0f, 0.0f) == 1 && impact_attack_power(3.9f, 4.0f) == 1 && impact_attack_power(4.0f, 4.0f) == 2);
    // haptics: harder hits stronger and longer, never above the strength's range; deflections sharp; off at 0
    const ImpactHaptic soft = impact_haptic(1.0f, 0.6f, false), hard = impact_haptic(20.0f, 0.6f, false);
    CHECK(soft.amplitude < hard.amplitude && soft.seconds < hard.seconds);
    CHECK(near(hard.amplitude, 0.6f) && near(impact_haptic(0, 0.6f, false).amplitude, 0.6f * kHapticFloor));
    CHECK(impact_haptic(2.0f, 0.6f, true).amplitude > hard.amplitude && impact_haptic(2.0f, 1.0f, true).amplitude <= 1.0f);
    CHECK(impact_haptic(5.0f, 0.0f, false).amplitude == 0 && impact_haptic(NAN, 0.6f, false).amplitude > 0);
    // the sword's frame is the blade's: blade_from_grip's root and tip lie on it
    Config c;
    const Pose grip{yaw_quat(0.3f), {0.1f, 1.2f, -0.3f}};
    const Pose sw = sword_pose_from_grip(grip, c);
    const Blade b = blade_from_grip(grip, c);
    CHECK(near(sw.position, b.root) && near(transform(sw, {0, 0, -c.bladeLength}), b.tip));
}

// (docs/VR_SWORD_COMBAT_PLAN.md, stage 3c) the capsules along the swing's arc from the headset's poses between steps
static void test_sword_arc_sweep() {
    const float dt = 1.0f / 90.0f, L = 100.0f;  // a game blade 100 units long
    // a fast flat swing: the sword turns 90 degrees about +Y in one logic step (3 headset frames), the hand still. The
    // game's frame the tracking space's (toGame identity, 100 units a metre)
    auto pose_at = [](float a) { return Pose{yaw_quat(a), {0, 1, 0}}; };
    auto game_blade = [&](float a) { return Blade{{0, 100, 0}, Vec3{0, 100, 0} + rotate(yaw_quat(a), Vec3{0, 0, -L})}; };
    const float turn = kPi / 2;
    SwordMotion m;
    for (int i = 0; i <= 3; ++i) m.push(10.0 + i * dt, pose_at(turn * float(i) / 3.0f));
    const Blade before = game_blade(0), now = game_blade(turn);
    const BladePath path = path_between(m, 10.0, before, now, Quat{}, 100.0f);
    CHECK(path.n == 4);  // before, the two frames between, now
    CHECK(near(path.blade[1].tip, game_blade(turn / 3).tip, 0.05f) && near(path.blade[2].tip, game_blade(2 * turn / 3).tip, 0.05f));
    // a small target (a pot, a Keese: radius 5) 40 units out, halfway round the arc; the capsules' radius 20
    const Vec3 target = Vec3{0, 100, 0} + rotate(yaw_quat(turn / 2), Vec3{0, 0, -0.4f * L});
    const Sweep old = sweep(before, now);
    CHECK(!sweep_touches(old, 20.0f, target, 5.0f));  // the one chord: missed
    const SweepChoice ch = sweep_path(path, 20.0f);
    CHECK(ch.changed && ch.after.outside < ch.before.outside && ch.before.outside > 0);
    CHECK(sweep_touches(ch.sweep, 20.0f, target, 5.0f));  // along the arc: hit
    CHECK(near(ch.sweep.capsule[0].a, now.root) && near(ch.sweep.capsule[0].b, now.tip));  // the blade now kept
    CHECK(near(ch.sweep.atVec, now.tip - before.tip));
    // never worse: over many arcs, turns, hand moves and Link's own step, the chosen gap at most the old one's
    uint32_t seed = 12345;
    auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return float(seed >> 8) / float(1u << 24); };
    for (int n = 0; n < 300; ++n) {
        SwordMotion r;
        const Vec3 axis = normalize(Vec3{rnd() - 0.5f, rnd() - 0.5f, rnd() - 0.5f});
        const float a = (rnd() - 0.2f) * 2.0f, move = rnd() * 0.3f;
        const int frames = 1 + int(rnd() * 4.0f);  // 1 to 4 poses a step (hitches, slower headsets)
        for (int i = 0; i <= frames; ++i) {
            const float u = float(i) / float(frames);
            r.push(i * dt, Pose{axis_angle(axis, a * u), Vec3{move * u, 1, 0}});
        }
        const Pose pn = r.latest().pose, p0 = r.sample(frames).pose;
        auto gb = [&](const Pose& q, Vec3 shift) {
            const Vec3 root = q.position * 100.0f + shift;
            return Blade{root, root + rotate(q.orientation, Vec3{0, 0, -L})};
        };
        const Blade b0 = gb(p0, {rnd() * 10.0f, 0, 0}), bn = gb(pn, {});  // (Link moved up to 10 units)
        const BladePath bp = path_between(r, 0.0, b0, bn, Quat{}, 100.0f);
        CHECK(bp.n == frames + 1);
        CHECK(near(bp.blade[0].tip, b0.tip) && near(bp.blade[bp.n - 1].tip, bn.tip));
        const SweepChoice c = sweep_path(bp, 20.0f);
        CHECK(c.after.outside <= c.before.outside + 1e-3f);
    }
    // nothing in between (one pose a step, or the step before no longer known): exactly the old sweep
    SwordMotion one;
    one.push(0.0, pose_at(0));
    one.push(dt, pose_at(0.5f));
    const BladePath p2 = path_between(one, 0.0, before, game_blade(0.5f), Quat{}, 100.0f);
    CHECK(p2.n == 2);
    const SweepChoice c2 = sweep_path(p2, 20.0f);
    const Sweep o2 = sweep(before, game_blade(0.5f));
    CHECK(!c2.changed && near(c2.sweep.capsule[1].a, o2.capsule[1].a) && near(c2.sweep.capsule[2].b, o2.capsule[2].b));
    CHECK(path_between(one, 5.0, before, now, Quat{}, 100.0f).n == 2);  // (a start time after the latest)
    // the game's frame turned from the tracking space's: the path turns with it
    const Quat toGame = yaw_quat(1.2f);
    const Blade gBefore{rotate(toGame, before.root), rotate(toGame, before.tip)}, gNow{rotate(toGame, now.root), rotate(toGame, now.tip)};
    const BladePath gp = path_between(m, 10.0, gBefore, gNow, toGame, 100.0f);
    CHECK(gp.n == 4 && near(gp.blade[1].tip, rotate(toGame, path.blade[1].tip), 0.05f));
}

// (2026-11-20 headset test: the sword hit nothing) a swing from the elbow and wrist: the hand at 1.2 m/s, under the
// swing start speed, the sword turning 10 rad/s. SwingDetector starts no swing (the capsules were never armed); the
// blade three quarters of the way down moves over 6 m/s and arms the physical sword (blade_arm)
static void test_blade_arming() {
    Config c;  // the defaults: swingStartSpeed 1.6, bladeLength 0.85, physicalSwordSpeed 3
    const float dt = 1.0f / 90.0f;
    SwingDetector d(c);
    SwordMotion m;
    bool started = false, armedEver = false;
    float peak = 0;
    for (int i = 0; i <= 30; ++i) {
        const Pose grip{yaw_quat(-10.0f * dt * float(i)), {1.2f * dt * float(i), 1.2f, -0.3f}};
        started |= d.update(blade_from_grip(grip, c), dt, 0).started;
        m.push(i * dt, sword_pose_from_grip(grip, c));
        const BladeImpact b = m.peak_impact(kArmAlong * c.bladeLength, 1.0f / 30.0f);
        peak = std::max(peak, b.speed);
        armedEver |= blade_arm(b.speed, c.physicalSwordSpeed, false, false).fast;
    }
    CHECK(!started);   // the hand's rule: no swing, nothing armed (the bug)
    CHECK(peak > 6.0f && armedEver);  // the blade's: armed
    // a hand held still with tracking noise (1 mm, 0.5 degree jitter): never armed
    SwordMotion still;
    bool noise = false;
    for (int i = 0; i <= 90; ++i) {
        const float j = (i % 2) ? 1.0f : -1.0f;
        still.push(i * dt, sword_pose_from_grip(Pose{yaw_quat(j * 0.0044f), {0.001f * j, 1.2f, -0.3f}}, c));
        noise |= blade_arm(still.peak_impact(kArmAlong * c.bladeLength, 1.0f / 30.0f).speed, c.physicalSwordSpeed, false, false).fast;
    }
    // (0.5 degree a frame back and forth: 0.4 rad/s x 0.64 m plus 0.18 m/s: under 0.5 m/s)
    CHECK(!noise);
    // a slow, deliberate turn of the wrist (90 degrees in a second): 1 m/s at the measuring point, not armed
    CHECK(!blade_arm(0.64f * kPi / 2, 3.0f, false, false).fast);
    // off, a fresh swing only from unarmed without the hand's swing, NaN never arms
    CHECK(!blade_arm(9.0f, 0.0f, false, false).fast);
    CHECK(blade_arm(4.0f, 3.0f, false, false).newSwing && !blade_arm(4.0f, 3.0f, true, false).newSwing &&
          !blade_arm(4.0f, 3.0f, false, true).newSwing);
    CHECK(!blade_arm(NAN, 3.0f, false, false).fast);
    // (the player-only sword) a fast back-and-forth: the blade back the other way is a new swing, so a target can be
    // hit again; not a sideways wobble, not too soon after the swing began, not slow, not with no swing direction
    const Vec3 right{4, 0, 0};
    CHECK(blade_reversed({-5, 0, 0}, right, 5.0f, 3.0f, 6));
    CHECK(blade_reversed({-3, 3.5f, 0}, right, 4.6f, 3.0f, 6));   // (back and up: 130 degrees)
    CHECK(!blade_reversed({0, 5, 0}, right, 5.0f, 3.0f, 6));      // (90 degrees: a turn, not back)
    CHECK(!blade_reversed({-5, 0, 0}, right, 5.0f, 3.0f, 2));     // (within 0.1 s of the start)
    CHECK(!blade_reversed({-2, 0, 0}, right, 2.0f, 3.0f, 6));     // (slower than arming)
    CHECK(!blade_reversed({-5, 0, 0}, {}, 5.0f, 3.0f, 6));         // (no direction yet)
    CHECK(!blade_reversed({-5, 0, 0}, right, 5.0f, 0.0f, 6));     // (blade arming off)
    // a whole flurry, simulated at 30 logic steps a second: right, left, right, each 0.2 s at 6 m/s. Every change of
    // direction is a new swing (3 swings), each with its hits afresh
    {
        HitLedger ledger;
        PhysicalSword ps;
        Vec3 dir;
        int start = 0, swings = 0;
        for (int st = 0; st < 18; ++st) {
            const Vec3 v{(st / 6) % 2 ? -6.0f : 6.0f, 0, 0};
            const BladeArm a = blade_arm(6.0f, 3.0f, false, ps.armed());
            const bool rev = ps.armed() && blade_reversed(v, dir, 6.0f, 3.0f, st - start);
            if (a.newSwing || rev) {
                ledger.begin_swing();
                dir = v;
                start = st;
            }
            if (ps.update(true, false, a.fast, ledger.swing(), 1.0f / 30.0f).began) ++swings;
        }
        CHECK(swings == 3 && ledger.swing() == 3);
    }
    // with the physical sword: armed while the blade is fast and kPhysicalHold after
    PhysicalSword p;
    CHECK(p.update(true, false, blade_arm(6.0f, 3.0f, false, p.armed()).fast, 1, 1.0f / 30.0f).began);
    CHECK(p.update(true, false, blade_arm(0.5f, 3.0f, false, p.armed()).fast, 1, 1.0f / 30.0f).armed);
}

// (2026-11-20, headset: "I just move my hand very lightly ... Link will yell") only real swings count: fast AND far
// (BladeSwing). Motions as the game measures them: sword poses at 90 Hz, the point three quarters down the blade
static int real_swings(const std::vector<Pose>& poses, int* confirmedAt = nullptr, int* thrusts = nullptr) {
    Config c;  // the defaults: physicalSwordSpeed 4.5, swordSwingDistance 0.30, bladeLength 0.85
    const float dt = 1.0f / 90.0f;
    SwordMotion m;
    BladeSwing b;
    int n = 0;
    for (size_t i = 0; i < poses.size(); ++i) {
        m.push(double(i) * dt, poses[i]);
        if (m.count() < 2) continue;
        BladeSwingConfig k;
        k.speed = c.physicalSwordSpeed;
        k.distance = c.swordSwingDistance;
        const BladeSwing::Event e = b.update(SwordMotion::point_velocity(m.latest(), kArmAlong * c.bladeLength),
                                             rotate(m.latest().pose.orientation, Vec3{0, 0, -1}), dt, k);
        if (e.confirmed) {
            if (confirmedAt && !n) *confirmedAt = int(i);
            if (thrusts && e.thrust) ++*thrusts;
            ++n;
        }
    }
    return n;
}
// the sword turning about +Y (a flat swing) from a0 to a1 degrees over `frames` headset frames, then held
static std::vector<Pose> turn(float a0, float a1, int frames, int hold = 20) {
    std::vector<Pose> p;
    for (int i = 0; i <= frames; ++i) p.push_back({yaw_quat((a0 + (a1 - a0) * float(i) / float(frames)) * kPi / 180.0f), {0, 1.2f, -0.3f}});
    for (int i = 0; i < hold; ++i) p.push_back(p.back());
    return p;
}
static void test_real_swing() {
    // a real slash: 70 degrees in 0.12 s (6.5 m/s at the point): one swing, counted about 0.05 s in
    int at = -1;
    CHECK(real_swings(turn(0, -70, 11), &at) == 1 && at >= 3 && at <= 6);
    // a light flick of the wrist, fast but short: 20 degrees in 0.04 s (5.6 m/s, 0.22 m): nothing
    CHECK(real_swings(turn(0, -20, 4)) == 0);
    // a light move of the hand: 15 degrees in 0.1 s (1.7 m/s): nothing
    CHECK(real_swings(turn(0, 15, 9)) == 0);
    // moving the sword into position: the hand 0.5 m at 1.5 m/s, no turn: nothing
    {
        std::vector<Pose> p;
        for (int i = 0; i <= 30; ++i) p.push_back({Quat{}, {0.5f * float(i) / 30.0f, 1.2f, -0.3f}});
        CHECK(real_swings(p) == 0);
    }
    // twitching: back and forth 12 degrees at 5 times a second (fast, but each way short): nothing
    {
        std::vector<Pose> p;
        for (int i = 0; i <= 90; ++i) p.push_back({yaw_quat(0.21f * std::sin(float(i) / 90.0f * 2 * kPi * 5)), {0, 1.2f, -0.3f}});
        CHECK(real_swings(p) == 0);
    }
    // a real back-and-forth: 70 degrees right, then 70 back: two swings
    {
        std::vector<Pose> p = turn(0, -70, 11, 0), q = turn(-70, 0, 11);
        p.insert(p.end(), q.begin() + 1, q.end());
        CHECK(real_swings(p) == 2);
    }
    // a slower, full swing: 90 degrees in 0.25 s (4.0 m/s at the point, under 4.5): not counted (a deliberate swing
    // is faster; vr.physicalSwordSpeed tunes it)
    CHECK(real_swings(turn(0, -90, 22)) == 0);
    // a hard overhead chop: about +X, 80 degrees in 0.1 s: one
    {
        std::vector<Pose> p;
        for (int i = 0; i <= 9; ++i) p.push_back({axis_angle({1, 0, 0}, (40.0f - 80.0f * float(i) / 9.0f) * kPi / 180.0f), {0, 1.5f, -0.3f}});
        for (int i = 0; i < 20; ++i) p.push_back(p.back());
        CHECK(real_swings(p) == 1);
    }
    // (asked for: "make sure thrust attacks still work") thrusts: the blade (along -Z here) pushed tip first
    auto push = [](Vec3 move, float seconds) {
        std::vector<Pose> p;
        const int frames = std::max(1, int(seconds * 90.0f + 0.5f));
        for (int i = 0; i <= frames; ++i) p.push_back({Quat{}, Vec3{0, 1.2f, -0.3f} + move * (float(i) / float(frames))});
        for (int i = 0; i < 20; ++i) p.push_back(p.back());
        return p;
    };
    int thrusts = 0;
    CHECK(real_swings(push({0, 0, -0.25f}, 0.1f), nullptr, &thrusts) == 1 && thrusts == 1);  // a stab: 2.5 m/s, 0.25 m
    thrusts = 0;
    CHECK(real_swings(push({0, 0, -0.30f}, 0.15f), nullptr, &thrusts) == 1 && thrusts == 1); // a slower stab: 2 m/s
    CHECK(real_swings(push({0, 0, -0.06f}, 0.025f)) == 0);  // a light poke: 2.4 m/s but 0.06 m
    CHECK(real_swings(push({0, 0, -0.30f}, 0.30f)) == 0);   // a slow push: 1 m/s
    CHECK(real_swings(push({0.30f, 0, 0}, 0.12f)) == 0);    // a shove sideways at 2.5 m/s: not along the blade
    CHECK(real_swings(push({0, 0, 0.25f}, 0.1f)) == 0);     // pulling the sword back: toward the hilt
    CHECK(real_swings(push({0, 0, 0.45f}, 0.08f)) == 0);    // pulling it back fast (5.6 m/s): not a slash either
    {   // a stab and the quick pull back after it: one thrust, no slash
        std::vector<Pose> p = push({0, 0, -0.25f}, 0.1f), q = push({0, 0, 0.45f}, 0.08f);
        for (auto& x : q) x.position = x.position + Vec3{0, 0, -0.25f};
        p.insert(p.end(), q.begin(), q.end());
        thrusts = 0;
        CHECK(real_swings(p, nullptr, &thrusts) == 1 && thrusts == 1);
    }
    // a thrust at the game's slash speed still counts as a thrust, and a slash is not a thrust
    thrusts = 0;
    CHECK(real_swings(push({0, 0, -0.5f}, 0.08f), nullptr, &thrusts) == 1 && thrusts == 1);
    thrusts = 0;
    CHECK(real_swings(turn(0, -70, 11), nullptr, &thrusts) == 1 && thrusts == 0);
    // a hitch in the middle of building it up: nothing carried over
    BladeSwing b;
    const BladeSwingConfig k;
    CHECK(!b.update({6, 0, 0}, {0, 0, -1}, 1.0f / 90.0f, k).confirmed && b.phase() == BladeSwing::Phase::Building);
    b.update({6, 0, 0}, {0, 0, -1}, 0.5f, k);
    CHECK(b.phase() == BladeSwing::Phase::Idle && b.id() == 0);
}

// (2026-11-20, Tower of the Gods: Link's head missing in a cutscene) the head's joints folded for first person given back
// on a draw that shows it, only where the fold still stands (vr_head_keep.h)
static void test_head_keep() {
    auto fold = [](uint32_t* m, uint32_t x, uint32_t y, uint32_t z) {
        for (int i = 0; i < 12; ++i) m[i] = 0;
        m[3] = x, m[7] = y, m[11] = z;
    };
    uint32_t pose[3][12];  // three joints as the game made them
    for (int j = 0; j < 3; ++j)
        for (int i = 0; i < 12; ++i) pose[j][i] = 0x3F800000u + uint32_t(j * 16 + i);
    uint32_t mem[3][12];
    std::memcpy(mem, pose, sizeof mem);
    const uint32_t base = 0x40000000u;
    auto resolve = [&](uint32_t addr) -> uint32_t* {
        const uint32_t j = (addr - base) / 48;
        return addr >= base && j < 3 ? mem[j] : nullptr;
    };
    HeadKeep k;
    // a first-person draw: all three folded onto the neck
    auto draw_first_person = [&] {
        for (uint32_t j = 0; j < 3; ++j) {
            k.before_fold(base + j * 48, mem[j]);
            fold(mem[j], 11, 22, 33);
            k.after_fold(base + j * 48, mem[j]);
        }
    };
    draw_first_person();
    draw_first_person();  // (a second draw in the same step: still folded, the game's pose kept, not the fold)
    CHECK(k.size() == 3);
    // the cutscene holds Link still (the game works nothing out again): the head is given back as the game made it
    CHECK(k.restore(resolve) == 3);
    CHECK(std::memcmp(mem, pose, sizeof mem) == 0 && k.empty());
    // the game worked a joint out again meanwhile (a new pose): that one is left alone, the others given back
    draw_first_person();
    uint32_t fresh[12];
    for (int i = 0; i < 12; ++i) fresh[i] = 0x40000000u + uint32_t(i);
    std::memcpy(mem[1], fresh, sizeof fresh);
    CHECK(k.restore(resolve) == 2);
    CHECK(std::memcmp(mem[0], pose[0], 48) == 0 && std::memcmp(mem[1], fresh, 48) == 0 && std::memcmp(mem[2], pose[2], 48) == 0);
    // the game's new pose between two first-person draws: the new one kept (what the next restore gives back)
    std::memcpy(mem, pose, sizeof mem);
    draw_first_person();
    for (int j = 0; j < 3; ++j) std::memcpy(mem[j], fresh, sizeof fresh);  // (a new logic step)
    draw_first_person();
    CHECK(k.restore(resolve) == 3);
    for (int j = 0; j < 3; ++j) CHECK(std::memcmp(mem[j], fresh, 48) == 0);
    // no longer Link's (a new stage, another model): nothing written
    draw_first_person();
    CHECK(k.restore([](uint32_t) -> uint32_t* { return nullptr; }) == 0 && k.empty());
    // nothing kept: nothing to give back
    CHECK(k.restore(resolve) == 0);
}

static void test_blade_and_sweep() {
    Config c;
    c.gripPitchDegrees = 0;
    c.gripOffsetX = c.gripOffsetY = c.gripOffsetZ = 0;
    c.bladeLength = 1.0f;
    const Blade b = blade_from_grip(Pose{{}, {0, 1, 0}}, c);
    CHECK(near(b.root, {0, 1, 0}) && near(b.tip, {0, 1, -1}));
    c.gripPitchDegrees = 90;  // tilted up
    const Blade up = blade_from_grip(Pose{{}, {0, 1, 0}}, c);
    CHECK(near(up.tip, {0, 2, 0}, 1e-4f));
    // fast swing: 60 degrees between two frames. A target in the middle of the swept arc is between the
    // two blades and touches none of them, but the sweep's capsules cover it.
    const Blade before = arc_blade(-0.5f), now = arc_blade(0.5f);
    const Vec3 target = arc_blade(0.0f).tip * 0.7f + arc_blade(0.0f).root * 0.3f;
    const float r = 0.05f;
    CHECK(distance_to_segment(target, {before.root, before.tip}) > r);
    CHECK(distance_to_segment(target, {now.root, now.tip}) > r);
    const Sweep s = sweep(before, now);
    CHECK(sweep_touches(s, r, target, 0.12f));
    CHECK(near(s.atVec, now.tip - before.tip));
    // far away: no contact
    CHECK(!sweep_touches(s, r, {0, 5, 0}, 0.1f));
    // hit ledger: each target once per swing
    HitLedger h;
    h.begin_swing();
    CHECK(h.record(0x1234) && !h.record(0x1234) && h.record(0x5678) && h.count() == 2);
    CHECK(!h.record(0));
    h.begin_swing();
    CHECK(h.count() == 0 && h.record(0x1234) && h.swing() == 2);

    // the physical sword: armed while swinging and kPhysicalHold after, its hits reset on each new swing; never with
    // the sword not held for an attack or while the game's own attack runs
    {
        const float st = 1.0f / 30.0f;
        PhysicalSword p;
        CHECK(!p.update(true, false, false, 1, st).armed);
        PhysicalStep s = p.update(true, false, true, 1, st);
        CHECK(s.armed && s.began);
        s = p.update(true, false, true, 1, st);
        CHECK(s.armed && !s.began);
        CHECK(p.update(true, false, false, 1, st).armed);   // 0.1 s held after the swing
        CHECK(p.update(true, false, false, 1, st).armed);
        int held = 2;
        while (p.update(true, false, false, 1, st).armed) ++held;
        CHECK(held >= 2 && held <= 3);  // steps of 1/30 s: about 0.1 s
        s = p.update(true, false, true, 2, st);  // a new swing
        CHECK(s.armed && s.began);
        s = p.update(true, false, true, 3, st);  // a new swing while armed (a flurry): its hits afresh
        CHECK(s.armed && s.began);
        CHECK(!p.update(true, true, true, 3, st).armed);   // the game's attack
        CHECK(p.update(true, false, true, 3, st).began);    // after it: armed again
        CHECK(!p.update(false, false, true, 3, st).armed);  // sheathed / third person
        CHECK(!p.update(true, false, false, 3, st).armed);  // no hold carried over from before
    }
}

// Fix 4: the gameplay camera's transform is the one the first play test found correct; these values pin it
static void test_gameplay_camera_regression() {
    WorldMapping m;
    m.origin = {0.1f, 1.6f, -0.2f};
    m.heading = 0.5f;
    const Vec3 anchor{1000, 50, -2000};
    // the head at the origin, looking straight ahead: Link's eyes, facing heading 0.5
    Pose h = gameplay_head(m, anchor, Pose{{}, m.origin}, 0, 0.45f, 100);
    CHECK(near(h.position, anchor));
    CHECK(near(rotate(h.orientation, {0, 0, -1}), heading_dir(0.5f)));
    // leaning 20 cm right and 10 cm down: 20 and 10 game units, turned with the heading
    h = gameplay_head(m, anchor, Pose{{}, m.origin + Vec3{0.2f, -0.1f, 0}}, 0, 0.45f, 100);
    CHECK(near(h.position, anchor + heading_right(0.5f) * 20.0f + Vec3{0, -10, 0}, 1e-2f));
    // walking 1 m forward is held at 45 cm; a height offset adds to the anchor
    h = gameplay_head(m, anchor, Pose{{}, m.origin + Vec3{0, 0, -1}}, 0.1f, 0.45f, 100);
    CHECK(near(h.position, anchor + Vec3{0, 10, 0} + heading_dir(0.5f) * 45.0f, 1e-2f));
    // head turned 30 degrees left and pitched down 20 degrees
    const Quat q = yaw_quat(30 * kPi / 180) * axis_angle({1, 0, 0}, -20 * kPi / 180);
    h = gameplay_head(m, anchor, Pose{q, m.origin}, 0, 0.45f, 100);
    const Vec3 f = rotate(h.orientation, {0, 0, -1});
    CHECK(near(game_heading(f), 0.5f + 30 * kPi / 180, 1e-3f) && f.y < -0.3f);
}

// The first-person camera pipeline end to end (docs/VR_CAMERA_AUDIT.md): the headset pose, the tracking origin, Link's
// eye point and the turns combine once, in the order CameraOverride uses, and both eyes come from that one result
static void test_camera_audit() {
    constexpr float s = 100;  // units per metre
    const Vec3 anchor{1200, 80, -400};
    // (6DoF) translation on every axis and rotation on every axis go through unchanged and exactly once
    {
        WorldMapping m;
        m.origin = {0.3f, 1.5f, -0.1f};
        m.heading = 1.1f;
        const Vec3 lean{0.12f, -0.07f, -0.2f};  // right, down (crouch), forward
        const Quat q = yaw_quat(0.4f) * axis_angle({1, 0, 0}, -0.3f) * axis_angle({0, 0, 1}, 0.2f);  // yaw, pitch, roll
        const Pose h = gameplay_head(m, anchor, Pose{q, m.origin + lean}, 0, 1.0f, s);
        CHECK(near(h.position, anchor + to_game_dir(m, lean) * s, 1e-3f));
        CHECK(near(length(h.position - anchor), length(lean) * s, 1e-3f));  // no zoom, no scaling but the world's
        CHECK(angle_between(h.orientation, normalize(yaw_quat(1.1f + kPi) * q)) < 1e-5f);
        // the game's camera takes eye, centre and up (look_at); the orientation it builds again keeps the roll
        const LookAt la = look_at(h, 100);
        CHECK(angle_between(look_rotation(la.center - la.eye, la.up), h.orientation) < 1e-3f);
        // the lean cap (1 m) holds the horizontal lean only; crouching is never held
        const Pose far = gameplay_head(m, anchor, Pose{q, m.origin + Vec3{2.0f, -0.5f, 0}}, 0, 1.0f, s);
        const Vec3 d = far.position - anchor;
        CHECK(near(std::sqrt(d.x * d.x + d.z * d.z), 100.0f, 1e-2f) && near(d.y, -50.0f, 1e-3f));
    }
    // (turning + head movement) the stick turns the mapping's heading: the view's position turns about the tracking
    // origin's game point, Link's eyes; its distance from them (the lean) is kept, the head's own yaw adds on top
    {
        WorldMapping m;
        m.origin = {0, 1.6f, 0};
        const Vec3 lean{0.2f, 0, 0};
        const Pose before = gameplay_head(m, anchor, Pose{{}, m.origin + lean}, 0, 1.0f, s);
        m.heading += 0.5f;
        const Pose after = gameplay_head(m, anchor, Pose{{}, m.origin + lean}, 0, 1.0f, s);
        CHECK(near(length(after.position - anchor), length(before.position - anchor), 1e-3f));
        CHECK(near(game_heading(rotate(after.orientation, {0, 0, -1})),
                   wrap_radians(game_heading(rotate(before.orientation, {0, 0, -1})) + 0.5f), 1e-4f));
        // Link's drawn body turned between steps about the same point (turn_pivot): his eye point stays at the view's
        // base; about his feet it left it by eye distance times the turn
        const Vec3 feet{1180, 0, -410}, eyeOffset = Vec3{anchor.x - feet.x, 0, anchor.z - feet.z};
        const Quat r = yaw_quat(0.07f);  // one step's share of a smooth turn
        const Vec3 pivot = turn_pivot(feet, eyeOffset, true);
        const Vec3 eyes{anchor.x, 0, anchor.z};
        CHECK(near(pivot + rotate(r, eyes - pivot), eyes, 1e-3f));
        CHECK(length(feet + rotate(r, eyes - feet) - eyes) > 0.06f * length(eyeOffset));
        CHECK(near(turn_pivot(feet, eyeOffset, false), feet));  // (no eye point measured yet: his feet, as before)
    }
    // (room scale) a step's walk in the play space moves Link and the origin by the same amount: the view stays at
    // the head, the walk is applied exactly once
    {
        WorldMapping m;
        m.origin = {0, 1.6f, 0};
        m.heading = -0.8f;
        const Vec3 head = m.origin + Vec3{0.05f, 0.02f, -0.03f};
        const Pose before = gameplay_head(m, anchor, Pose{{}, head}, 0, 1.0f, s);
        Vec3 walk = head - m.origin;
        walk.y = 0;
        WorldMapping moved = m;
        moved.origin = m.origin + walk;
        const Pose after = gameplay_head(moved, anchor + to_game_dir(m, walk) * s, Pose{{}, head}, 0, 1.0f, s);
        CHECK(near(after.position, before.position, 1e-3f));
        // half a walk taken (a wall): the origin takes the same half, the rest stays a lean
        moved.origin = m.origin + walk * 0.5f;
        const Pose half = gameplay_head(moved, anchor + to_game_dir(m, walk * 0.5f) * s, Pose{{}, head}, 0, 1.0f, s);
        CHECK(near(half.position, before.position, 1e-3f));
    }
    // (left stick + head) "forward" on the stick is the head's heading whatever the game camera's
    {
        const float head = 0.9f, camera = -2.0f;
        const Stick st = remap_stick({0, 1}, head, camera);
        const Vec3 world = heading_right(camera) * st.x + heading_dir(camera) * st.y;
        CHECK(near(world, heading_dir(head), 1e-4f));
    }
    // (recentre) the head at the recentre stands at Link's eyes facing his heading, from any room position and yaw
    {
        const Pose head{yaw_quat(2.3f) * axis_angle({1, 0, 0}, 0.2f), {1.4f, 1.7f, -2.2f}};
        const float linkHeading = -1.2f;
        WorldMapping m;
        m.origin = head.position;
        m.heading = linkHeading - yaw_of(head.orientation);
        const Pose h = gameplay_head(m, anchor, head, 0, 1.0f, s);
        CHECK(near(h.position, anchor, 1e-3f));
        CHECK(near(game_heading(rotate(h.orientation, {0, 0, -1})), linkHeading, 1e-4f));
    }
    // (stereo) both eyes from one head pose: its orientation, the eyes' offsets along its right, apart by the IPD
    {
        const Pose head{yaw_quat(0.6f) * axis_angle({0, 0, 1}, 0.3f), {0.1f, 1.6f, -0.4f}};
        const Pose l = eye_pose(head, -0.032f), r = eye_pose(head, 0.032f);
        CHECK(angle_between(l.orientation, head.orientation) < 1e-6f && angle_between(r.orientation, head.orientation) < 1e-6f);
        CHECK(near(length(r.position - l.position), 0.064f, 1e-5f));
        CHECK(near((l.position + r.position) * 0.5f, head.position, 1e-5f));
        CHECK(near(r.position - l.position, rotate(head.orientation, {0.064f, 0, 0}), 1e-5f));
        // an eye's view matrix is the head camera's shifted by the eye's offset in view space (stereo project_eye):
        // a world point seen from the eye pose is the head camera's view of it less that offset
        WorldMapping m;
        m.origin = {0, 1.6f, 0};
        m.heading = 0.3f;
        m.anchor = anchor;
        m.unitsPerMetre = s;
        const Pose gh = to_game_pose(m, head), ge = to_game_pose(m, r);
        const LookAt la = look_at(gh, 100);
        const Quat cam = look_rotation(la.center - la.eye, la.up);
        const Vec3 p{1250, 120, -500};
        const Vec3 fromHead = rotate(conjugate(cam), p - la.eye) - Vec3{0.032f * s, 0, 0};
        const Vec3 fromEye = rotate(conjugate(ge.orientation), p - ge.position);
        CHECK(near(fromHead, fromEye, 2e-2f));
    }
    // (lean back) held at the limit behind his eyes along his drawn facing; forward and sideways untouched
    {
        const Vec3 eyes{0, 100, 0};
        Vec3 v = eyes + heading_dir(0.4f) * -20.0f;
        CHECK(hold_lean_back(v, eyes, 0.4f, 8.0f) && near(v, eyes + heading_dir(0.4f) * -8.0f, 1e-4f));
        Vec3 fwd = eyes + heading_dir(0.4f) * 30.0f + heading_right(0.4f) * 25.0f;
        const Vec3 kept = fwd;
        CHECK(!hold_lean_back(fwd, eyes, 0.4f, 8.0f) && near(fwd, kept));
        // the facing between two steps' (blend_heading): the short way, across the wrap
        CHECK(near(blend_heading(3.0f, -3.0f, 0.5f), wrap_radians(3.0f + (2 * kPi - 6.0f) * 0.5f), 1e-5f));
        CHECK(near(blend_heading(0.2f, 0.6f, 0.25f), 0.3f, 1e-6f) && near(blend_heading(0.2f, 0.6f, 1.0f), 0.6f, 1e-6f));
    }
    // (ladder, ledge, lock-on) the view's base turned each frame (RigTurn) reaches where the pad-read turn reached, in
    // frames' shares: 90 frames a second turn in steps a third of the 30 Hz ones
    {
        RigTurn turn{true, false, 1.5f};
        float perFrame = 0, perStep = 0, frameMost = 0, stepMost = 0;
        for (int i = 0; i < 90; ++i) {
            const float next = turn.update(perFrame, 1.0f / 90.0f);
            frameMost = std::max(frameMost, std::fabs(next - perFrame));
            perFrame = next;
        }
        for (int i = 0; i < 30; ++i) {
            const float next = turn_towards(perStep, 1.5f, 1.0f / 30.0f);
            stepMost = std::max(stepMost, std::fabs(next - perStep));
            perStep = next;
        }
        CHECK(near(perFrame, perStep, 0.03f) && near(perFrame, 1.5f, 0.05f));
        CHECK(frameMost < stepMost * 0.4f);
        CHECK(RigTurn{}.update(0.7f, 0.1f) == 0.7f);  // (not active: the heading is left alone)
    }
}

// The first-person head's one owner (vr_head.h HeadController, docs/VR_HEAD_CONTROLLER.md): the recentre, the turns, the
// room-scale origin step by step, the head drawn in first person and with the game's camera, the views by display time
static void test_head_controller() {
    // ownership: the mapping and the room-scale state are read-only from outside (their writers are its methods)
    static_assert(std::is_const_v<std::remove_reference_t<decltype(std::declval<HeadController&>().mapping())>>);
    static_assert(std::is_const_v<std::remove_reference_t<decltype(std::declval<HeadController&>().room())>>);
    constexpr float s = 100;
    const Vec3 eyes{500, 120, -300};
    HeadController h;
    CHECK(!h.calibrated() && h.recenter_requested() && !h.calibrated_for(7));
    // recentre: the head at Link's eyes facing his heading, from any room position and yaw
    const Pose start{yaw_quat(1.9f) * axis_angle({1, 0, 0}, -0.2f), {0.4f, 1.6f, -0.7f}};
    h.recenter(start, 0.6f, 7);
    CHECK(h.calibrated_for(7) && !h.calibrated_for(8) && !h.recenter_requested());
    Pose v = h.first_person(start, eyes, 0.6f, 1.0f, 0, 1.0f, s, 0);
    CHECK(near(v.position, eyes, 1e-3f) && near(game_heading(rotate(v.orientation, {0, 0, -1})), 0.6f, 1e-4f));
    // the same as the transform the headset approved (gameplay_head on the controller's mapping): nothing added
    {
        const Pose lean{start.orientation * axis_angle({0, 0, 1}, 0.15f), start.position + Vec3{0.1f, -0.05f, 0.08f}};
        WorldMapping m = h.mapping();
        const Pose ref = gameplay_head(m, eyes, lean, 0.02f, 0.7f, s);
        const Pose got = h.first_person(lean, eyes, 0.6f, 1.0f, 0.02f, 0.7f, s, 0);
        CHECK(near(got.position, ref.position, 1e-4f) && angle_between(got.orientation, ref.orientation) < 1e-6f);
    }
    // a request recentres again; a new Link too
    h.request_recenter();
    CHECK(!h.calibrated_for(7));
    h.recenter(start, 0.6f, 7);
    // turns: the heading and the total the body follows, wrapped
    h.turn(0.3f);
    h.turn(-0.1f);
    CHECK(near(h.mapping().heading, wrap_radians(0.6f - yaw_of(start.orientation) + 0.2f), 1e-5f) && near(h.turn_total(), 0.2f));
    // the rig turn advances only while set, and does not count as a stick turn
    const float headingBefore = h.mapping().heading;
    CHECK(!h.advance_rig_turn(0.1f) && h.mapping().heading == headingBefore);
    h.set_rig_turn({true, false, headingBefore + 0.5f});
    CHECK(h.advance_rig_turn(1.0f / 90.0f) && h.mapping().heading > headingBefore && near(h.turn_total(), 0.2f));
    h.stop_rig_turn();
    CHECK(!h.advance_rig_turn(0.1f));
    // the room-scale walk applied exactly once: Link moved by it, the origin by it, the view where it was
    {
        HeadController r;
        r.recenter(start, 0.0f, 1);
        const Pose head{start.orientation, start.position + Vec3{0.06f, 0, -0.04f}};
        const Pose before = r.first_person(head, eyes, 0, 1.0f, 0, 1.0f, s, 0);
        Vec3 walk = head.position - r.origin_now();
        walk.y = 0;
        const Vec3 game = to_game_dir(r.mapping(), walk) * s;
        r.begin_move();
        r.walk(walk, game, eyes + game, true);
        const Vec3 push = r.step(eyes + game);  // (he took it all: his position is where the walk put him)
        CHECK(near(push, game, 1e-4f));
        const Pose after = r.first_person(head, eyes + game, 0, 1.0f, 0, 1.0f, s, 0);
        CHECK(near(after.position, before.position, 1e-3f));
        // between the steps both blend with the same fraction: half way the view is still at the head
        HeadController r2;
        r2.recenter(start, 0.0f, 1);
        r2.walk(walk, game, eyes + game, true);
        r2.step(eyes + game);
        const Pose half = r2.first_person(head, eyes + game * 0.5f, 0, 0.5f, 0, 1.0f, s, 0);
        CHECK(near(half.position, before.position, 1e-3f));
        // a wall stopped him half way: the origin takes half, the rest stays a lean towards the wall
        HeadController w;
        w.recenter(start, 0.0f, 1);
        w.walk(walk, game, eyes + game, true);
        w.step(eyes + game * 0.5f);
        CHECK(near(w.origin(1.0f), w.room().base + walk * 0.5f, 1e-4f));
        const Pose leaning = w.first_person(head, eyes + game * 0.5f, 0, 1.0f, 0, 1.0f, s, 0);
        CHECK(near(leaning.position, before.position, 1e-3f));
        const HeadStats st = w.take_stats();
        CHECK(st.walks == 1 && st.shortWalks == 1 && near(st.taken, st.wanted * 0.5f, 1e-2f));
        CHECK(w.take_stats().walks == 0);
        // the same step again (true 60's preview) adds what was pending since; a new Link takes it unblended
        w.walk(walk, game, eyes + game, false);
        CHECK(near(w.step_again(eyes + game), game, 1e-4f));
        w.walk(walk, game, eyes, false);
        w.step_new_link();
        CHECK(near(w.origin(0.0f), w.origin(1.0f)) && near(w.origin_now(), w.origin(1.0f)));
        // turned about his eyes: reported once to his step
        w.begin_move();
        w.turned_about_eyes({3, 0, 1}, 0.4f);
        float facing = 0;
        CHECK(w.take_turned_about_eyes(facing) && near(facing, 0.4f) && !w.take_turned_about_eyes(facing));
        CHECK(w.set_catching_up(true) && !w.set_catching_up(true) && w.set_catching_up(false));
    }
    // walls: the lean held short of the wall in front; begin_move forgets the last step's
    {
        HeadController wl;
        wl.recenter(start, 0.0f, 1);
        const Vec3 fwd = rotate(start.orientation, {0, 0, -1});
        const Pose far{start.orientation, start.position + Vec3{fwd.x, 0, fwd.z} * 0.5f};
        wl.set_wall_lean(0.1f);
        const Pose held = wl.first_person(far, eyes, 0, 1.0f, 0, 1.0f, s, 0);
        CHECK(near(length(Vec3{held.position.x - eyes.x, 0, held.position.z - eyes.z}), 10.0f, 1e-2f));
        wl.begin_move();
        CHECK(wl.wall_lean() > 1e8f);
    }
    // leaning back: held at the limit and counted
    {
        HeadController lb;
        lb.recenter(start, 0.0f, 1);
        const Vec3 fwd = rotate(start.orientation, {0, 0, -1});
        const Pose back{start.orientation, start.position - Vec3{fwd.x, 0, fwd.z} * 0.3f};
        const Pose held = lb.first_person(back, eyes, 0.0f, 1.0f, 0, 1.0f, s, 8.0f);
        const Vec3 d = held.position - eyes;
        CHECK(near(d.x * heading_dir(0).x + d.z * heading_dir(0).z, -8.0f, 1e-2f) && lb.take_stats().backHeld == 1);
    }
    // the step's head for the arms: the origin with this step's walk, nothing changed
    {
        HeadController sh;
        sh.recenter(start, 0.0f, 1);
        sh.walk({0.05f, 0, 0}, {5, 0, 0}, eyes, true);
        const Pose a = sh.step_head(start, eyes, 0, 1.0f, s);
        WorldMapping m = sh.mapping();
        m.origin = sh.origin_now();
        CHECK(near(a.position, gameplay_head(m, eyes, start, 0, 1.0f, s).position, 1e-4f));
        CHECK(near(sh.mapping().origin, start.position));  // (the mapping itself untouched)
    }
    // the game's camera turned by the head since it began, its position the game's
    {
        HeadController g;
        CHECK(!g.game_camera() && !g.end_game_camera());
        g.begin_game_camera(0.5f);
        const Vec3 eye{0, 100, 0}, center{100, 100, 0}, up{0, 1, 0};
        const Pose same = g.game_camera_view(eye, center, up, yaw_quat(0.5f));
        CHECK(angle_between(same.orientation, look_rotation(center - eye, up)) < 1e-4f && near(same.position, eye));
        const Pose turned = g.game_camera_view(eye, center, up, yaw_quat(0.8f));
        CHECK(near(game_heading(rotate(turned.orientation, {0, 0, -1})), game_heading(center - eye) + 0.3f, 1e-4f));
        CHECK(g.end_game_camera() && !g.game_camera());
    }
    // cutscenes: the head's movement since the cutscene began, turned as the view is, at most the limit, scaled
    {
        HeadController g;
        const Vec3 eye{0, 100, 0}, center{100, 100, 0}, up{0, 1, 0}, start{0.1f, 1.6f, 0.2f};
        const float scale = 50.0f;
        g.begin_game_camera(0.5f);
        CHECK(near(g.game_camera_head_offset(eye, center, up, start + Vec3{0, 0, -0.2f}, 0.5f, scale), {}));  // (not begun)
        g.begin_lean(start);
        CHECK(g.lean_begun());
        CHECK(near(g.game_camera_head_offset(eye, center, up, start, 0.5f, scale), {}));
        // leaning 0.2 m forward along where the head looked when it began: 0.2 m toward what the camera shows
        const Vec3 fwd = rotate(yaw_quat(0.5f), {0, 0, -0.2f});
        CHECK(near(g.game_camera_head_offset(eye, center, up, start + fwd, 0.5f, scale), Vec3{0.2f * scale, 0, 0}, 1e-3f));
        // standing up 0.1 m: up in the view
        CHECK(near(g.game_camera_head_offset(eye, center, up, start + Vec3{0, 0.1f, 0}, 0.5f, scale), Vec3{0, 0.1f * scale, 0}, 1e-3f));
        // walking 2 m away: held at the limit
        CHECK(near(length(g.game_camera_head_offset(eye, center, up, start + Vec3{2, 0, 0}, 0.5f, scale)), 0.5f * scale, 1e-3f));
        // third person (begin_game_camera again), first person and a recentre end it
        g.begin_game_camera(0.0f);
        CHECK(!g.lean_begun());
        g.begin_lean(start);
        CHECK(g.end_game_camera() && !g.lean_begun());
    }
    // the views by display time (the screen blur): a second pass of a frame changes nothing
    {
        HeadController f;
        const Fov fov{-1.0f, 1.0f, 0.9f, -0.9f};
        float a[6];
        f.begin_frame(100);
        f.drawn(Quat{});
        CHECK(!f.blur_reprojection(fov, a));  // (no frame before)
        f.begin_frame(111);
        f.drawn(yaw_quat(0.01f));
        CHECK(f.blur_reprojection(fov, a));
        f.begin_frame(111);  // (the same frame again)
        CHECK(f.blur_reprojection(fov, a));
        f.begin_frame(122);  // (a frame not drawn from the head: none of its own yet)
        CHECK(!f.blur_reprojection(fov, a));
    }
}

// The screen blur in the headset (docs/VR_SCREEN_EFFECTS.md): the last frame's picture moved by the view's turn
static void test_screen_blur() {
    const Fov f{-1.0f, 1.0f, 0.9f, -0.9f};
    const float tx = std::tan(1.0f), ty = std::tan(0.9f);
    const Quat base = yaw_quat(0.7f) * axis_angle({1, 0, 0}, -0.2f);
    float a[6];
    // no turn: the identity
    CHECK(blur_reprojection(base, base, f, a));
    CHECK(near(a[0], 1) && near(a[1], 0) && near(a[2], 0) && near(a[3], 0) && near(a[4], 1) && near(a[5], 0));
    // the head turned left by th: what is now in the middle was left of the middle in the last frame
    const float th = 0.02f;
    CHECK(blur_reprojection(base, base * yaw_quat(th), f, a));
    CHECK(near(a[0] * 0.5f + a[1] * 0.5f + a[2], 0.5f - std::tan(th) / (2 * tx), 1e-4f));
    CHECK(near(a[3] * 0.5f + a[4] * 0.5f + a[5], 0.5f, 1e-4f));
    // looked up by th: it was above the middle (v smaller: v runs down)
    CHECK(blur_reprojection(base, base * axis_angle({1, 0, 0}, th), f, a));
    CHECK(near(a[3] * 0.5f + a[4] * 0.5f + a[5], 0.5f - std::tan(th) / (2 * ty), 1e-4f));
    CHECK(near(a[0] * 0.5f + a[1] * 0.5f + a[2], 0.5f, 1e-4f));
    // a roll turns the picture about its middle: the middle stays
    CHECK(blur_reprojection(base, base * axis_angle({0, 0, 1}, th), f, a));
    CHECK(near(a[0] * 0.5f + a[1] * 0.5f + a[2], 0.5f, 1e-4f) && near(a[3] * 0.5f + a[4] * 0.5f + a[5], 0.5f, 1e-4f));
    CHECK(std::fabs(a[1]) > 1e-3f && std::fabs(a[3]) > 1e-3f);
    // a cut (turned 40 degrees between two frames): not moved
    CHECK(!blur_reprojection(base, base * yaw_quat(0.7f), f, a));
    // the game's zoom after the move: m * T on (u, v, z, 1) is m applied to T(u, v)
    CHECK(blur_reprojection(base, base * yaw_quat(th) * axis_angle({1, 0, 0}, -th), f, a));
    float m[12] = {0.99f, 0, 0, 0.005f, 0, 0.99f, 0, 0.005f, 0, 0, 1, 0};  // 0.99 about the middle
    float game[12];
    for (int i = 0; i < 12; ++i) game[i] = m[i];
    blur_compose(m, a);
    for (const float u : {0.1f, 0.5f, 0.8f})
        for (const float v : {0.2f, 0.5f, 0.9f}) {
            const float tu = a[0] * u + a[1] * v + a[2], tv = a[3] * u + a[4] * v + a[5];
            CHECK(near(m[0] * u + m[1] * v + m[2] * 1 + m[3], game[0] * tu + game[1] * tv + game[2] + game[3], 1e-5f));
            CHECK(near(m[4] * u + m[5] * v + m[6] * 1 + m[7], game[4] * tu + game[5] * tv + game[6] + game[7], 1e-5f));
        }
    // an affine map is exact at the middle only (a wide view's projection is not affine): everywhere it is nearer
    // where the picture was than not moving it at all, by far near the middle (a 1.1-degree turn and a 0.6 pitch)
    {
        const Quat rel = yaw_quat(0.02f) * axis_angle({1, 0, 0}, 0.01f);
        CHECK(blur_reprojection(Quat{}, rel, f, a));
        for (const float r : {0.1f, 0.25f, 0.5f}) {
            float fitted = 0, still = 0;
            for (int i = 0; i <= 10; ++i)
                for (int j = 0; j <= 10; ++j) {
                    const float u = 0.5f - r + 0.2f * r * float(i), v = 0.5f - r + 0.2f * r * float(j);
                    const Vec3 d = rotate(rel, Vec3{(2 * u - 1) * tx, (1 - 2 * v) * ty, -1});
                    const float pu = (d.x / -d.z / tx + 1) * 0.5f, pv = (1 - d.y / -d.z / ty) * 0.5f;
                    fitted = std::max(fitted, std::hypot(a[0] * u + a[1] * v + a[2] - pu, a[3] * u + a[4] * v + a[5] - pv));
                    still = std::max(still, std::hypot(pu - u, pv - v));
                }
            CHECK(fitted < still);
            if (r < 0.2f) CHECK(fitted < still * 0.25f);
        }
    }
    // the settings: off by default in the headset (Disable screen blur, Disable bloom checked), saved and read back
    const Config d;
    CHECK(!d.screenBlur && !d.bloom);
    Config c;
    CHECK(from_kv(c, "vr.screenBlur", "1") && from_kv(c, "vr.bloom", "1") && c.screenBlur && c.bloom);
    bool blurSaved = false, bloomSaved = false;
    for (const auto& kv : to_kv(c)) {
        blurSaved |= kv.first == "vr.screenBlur" && kv.second == "1";
        bloomSaved |= kv.first == "vr.bloom" && kv.second == "1";
    }
    CHECK(blurSaved && bloomSaved);
    // Hide Link's body and arms: on by default (2026-11-04), saved and read back
    CHECK(d.hideBody && d.hideArms);  // (on by default since 2026-11-04)
    CHECK(from_kv(c, "vr.hideBody", "1") && c.hideBody);
    bool hideSaved = false;
    for (const auto& kv : to_kv(c)) hideSaved |= kv.first == "vr.hideBody" && kv.second == "1";
    CHECK(hideSaved);
}

static void test_menu_and_panel() {
    // menus: 50 % farther along the same line; the target stays
    const Vec3 eye{0, 100, 300}, center{0, 80, 0};
    const Vec3 z = menu_eye(eye, center, 1.5f);
    CHECK(near(length(z - center), 1.5f * length(eye - center), 1e-2f));
    CHECK(near(normalize(z - center), normalize(eye - center)));
    CHECK(near(menu_eye(eye, center, 1.0f), eye));
    CHECK(camera_kind(true, "sea_T") == CameraKind::Gameplay);  // gameplay wins (never zoomed)
    CHECK(camera_kind(false, "sea_T") == CameraKind::Menu && camera_kind(false, "Name") == CameraKind::Menu);
    CHECK(camera_kind(false, "sea") == CameraKind::Event && camera_kind(false, "M_NewD2") == CameraKind::Event);
    // the panel: ahead of the head's horizontal direction, level, facing the head
    const Pose head{yaw_quat(1.0f) * axis_angle({1, 0, 0}, -0.6f), {0.5f, 1.6f, 0}};
    const Pose p = panel_pose(head, 1.2f, 0.1f);
    const Vec3 toPanel = p.position - head.position;
    CHECK(near(std::sqrt(toPanel.x * toPanel.x + toPanel.z * toPanel.z), 1.2f) && near(toPanel.y, -0.1f));
    CHECK(near(yaw_of(Quat{0, 0, 0, 1} * yaw_quat(1.0f)), 1.0f));
    CHECK(near(normalize(rotate(p.orientation, {0, 0, 1})), normalize(Vec3{-toPanel.x, 0, -toPanel.z})));  // faces the head
}

static void test_stick_and_angle() {
    // dead zone: nothing inside, continuous at the edge, at most length 1
    CHECK(dead_zone({0.1f, 0.05f}, 0.15f).x == 0 && dead_zone({0.1f, 0.05f}, 0.15f).y == 0);
    Stick s = dead_zone({0.16f, 0}, 0.15f);
    CHECK(s.x > 0 && s.x < 0.02f);
    s = dead_zone({1, 1}, 0.15f);
    CHECK(near(std::sqrt(s.x * s.x + s.y * s.y), 1.0f));
    s = dead_zone({0, -1}, 0.15f);
    CHECK(near(s.y, -1.0f) && s.x == 0);
    CHECK(dead_zone({NAN, 0}, 0.1f).x == 0);
    // the game's controlled angle: heading plus the measured offset, wrapping
    CHECK(controlled_angle(0, 0) == 0);
    CHECK(controlled_angle(kPi / 2, 0) == 0x4000);
    CHECK(controlled_angle(kPi / 2, int16_t(0x8000)) == int16_t(0xC000));
    CHECK(controlled_angle(kPi, int16_t(0x8000)) == 0);
    CHECK(snap_angle_offset(int16_t(0x8000 + 0x0300)) == int16_t(0x8000));
    CHECK(snap_angle_offset(0x0123) == 0);
    CHECK(snap_angle_offset(0x2000) == 0x2000);  // not near a quarter turn: kept
}

static void test_arm_pose() {
    // an arm hanging down from (0, 100, 0): upper arm, forearm, hand, joint axes = world axes
    ArmJoints a;
    a.upper.pos = {0, 100, 0};
    a.lower.pos = {0, 82, 1};
    a.hand.pos = {0, 65, 0};
    a.upper.rot = a.lower.rot = a.hand.rot = Quat{};
    CHECK(plausible_arm(a, 5, 60) && !plausible_arm(a, 20, 60));
    const float lu = length(a.lower.pos - a.upper.pos), ll = length(a.hand.pos - a.lower.pos);
    // reaching forward (-Z) and up: wrist on target, lengths kept, the shoulder stays
    const Vec3 target{5, 95, -25};
    ArmJoints p = pose_arm(a, target, {0, 0, -1}, 1.0f);
    CHECK(near(p.hand.pos, target, 1e-3f));
    CHECK(near(p.upper.pos, a.upper.pos));
    CHECK(near(length(p.lower.pos - p.upper.pos), lu, 1e-3f) && near(length(p.hand.pos - p.lower.pos), ll, 1e-3f));
    // the upper arm's frame turned with its bone: its old bone direction now points at the new elbow
    CHECK(near(rotate(p.upper.rot, rotate(conjugate(a.upper.rot), normalize(a.lower.pos - a.upper.pos))),
               normalize(p.lower.pos - p.upper.pos), 1e-3f));
    // the hand points where the controller points
    const Vec3 local = rotate(conjugate(a.hand.rot), normalize(a.hand.pos - a.lower.pos));
    CHECK(near(rotate(p.hand.rot, local), {0, 0, -1}, 1e-3f));
    // out of reach: no stretching
    p = pose_arm(a, {0, 100, -500}, {}, 1.0f);
    CHECK(length(p.hand.pos - p.upper.pos) <= (lu + ll) + 1e-3f);
    CHECK(near(length(p.lower.pos - p.upper.pos), lu, 1e-3f) && near(length(p.hand.pos - p.lower.pos), ll, 1e-2f));
    // weight 0: the animation; 0.5: in between (no snapping when tracking starts)
    p = pose_arm(a, target, {0, 0, -1}, 0.0f);
    CHECK(near(p.hand.pos, a.hand.pos));
    p = pose_arm(a, target, {0, 0, -1}, 0.5f);
    CHECK(length(p.hand.pos - a.hand.pos) > 1 && length(p.hand.pos - target) > 1);
    // a non-finite target (tracking lost mid-frame) leaves the animation
    p = pose_arm(a, {NAN, 0, 0}, {}, 1.0f);
    CHECK(near(p.hand.pos, a.hand.pos));
    // matrices round trip, with scale
    float m[12] = {0, -1.2f, 0, 5, 1.2f, 0, 0, 6, 0, 0, 1.2f, 7};
    const Joint j = joint_from_matrix(m);
    float back[12];
    matrix_from_joint(j, back);
    for (int i = 0; i < 12; ++i) CHECK(near(back[i], m[i], 1e-4f));
    // rotation_between, including opposite directions
    CHECK(near(rotate(rotation_between({1, 0, 0}, {0, 0, 1}), {1, 0, 0}), {0, 0, 1}));
    CHECK(near(rotate(rotation_between({0, 1, 0}, {0, -1, 0}), {0, 1, 0}), {0, -1, 0}, 1e-3f));
    // the wrist target scaled to Link's arm
    CHECK(near(scaled_wrist_target({0, 100, 0}, {0, 0, -62}, 31, 62), {0, 100, -31}));
    // the camera holds still against an idle sway, and follows a change of posture
    {
        Settled<float> h;
        h.reset(110);
        for (int i = 0; i < 300; ++i) h.update(110 + 3.0f * std::sin(i * 0.2f), 6, 1 / 30.0f, 0.35f);
        CHECK(h.value == 110);
        for (int i = 0; i < 90; ++i) h.update(60, 6, 1 / 30.0f, 0.35f);
        CHECK(std::fabs(h.value - 60) < 1 && !h.moving);
        Settled<Vec3> o;
        o.reset({0, 0, 6});
        for (int i = 0; i < 300; ++i) o.update({std::sin(i * 0.3f) * 2.0f, 0, 6}, 4, 1 / 30.0f, 0.2f);
        CHECK(near(o.value, {0, 0, 6}));
    }
    // first person: the hand stays in the direction the controller is seen from the eyes (looking down at it)
    {
        const Vec3 eyes{10, 120, 5}, seen{0, -40, -30};
        const Vec3 w = eye_wrist_target(eyes, seen, 35, 62);
        CHECK(near(normalize(w - eyes), normalize(seen), 1e-4f));
        CHECK(std::fabs(length(w - eyes) - 50.0f * 35.0f / 62.0f) < 1e-3f);
        // beyond reach: pulled back along the line of sight, onto the reach sphere
        const Vec3 shoulder{10, 105, 5}, far = eyes + normalize(seen) * 80.0f;
        const Vec3 k = keep_in_view(eyes, far, shoulder, 35);
        CHECK(near(normalize(k - eyes), normalize(seen), 1e-4f));
        CHECK(std::fabs(length(k - shoulder) - 35.0f) < 1e-2f);
        CHECK(near(keep_in_view(eyes, w, shoulder, 35), w));  // reachable: unchanged
        const Vec3 level = eyes + Vec3{0, 0, -90};  // far, at eye level: the line misses his reach, the target stays
        CHECK(near(keep_in_view(eyes, level, {10, 60, 5}, 35), level));
    }
}

// fix 2: a 90 Hz headset is no longer drawn at 60 fps; the desktop rule is unchanged
static void test_frame_rate_cap() {
    // a 90 Hz headset: 90 fps, three frames a logic step, one per refresh (120 fps there showed unevenly)
    CHECK(interp::pacing::cap_fps_vr(120, 90) == 90 && interp::pacing::cap_fps_vr(240, 90) == 90);
    CHECK(interp::pacing::pass_fraction(0, 2, false) == 1.0f / 3.0f && interp::pacing::pass_fraction(1, 2, false) == 2.0f / 3.0f);
    CHECK(interp::pacing::cap_fps_vr(120, 120) == 120 && interp::pacing::cap_fps_vr(240, 144) == 120);
    CHECK(interp::pacing::cap_fps_vr(120, 72) == 60 && interp::pacing::cap_fps_vr(60, 90) == 60);
    CHECK(interp::pacing::cap_fps_vr(120, 120) == 120 && interp::pacing::cap_fps_vr(40, 90) == 40);
    CHECK(interp::pacing::cap_fps_vr(120, 0) == 120);
    CHECK(interp::pacing::cap_fps(120, 90, true) == 60);  // the desktop's rule for a 90 Hz monitor stays as it was
}

// the launcher's settings file: only vr.* keys change, everything else stays in place
static void test_settings_file() {
    vr::settings::File f;
    f.lines = {"# Wind Waker HD settings", "resScale=2", "vr.snapDegrees=45", "garbage line without equals", "vr.turn=smooth",
               "language=fr", "vr.snapDegrees=50", "vr.menuDistance=abc", "vr.bind.menu=Q"};
    std::vector<std::string> problems;
    const Config c = vr::settings::read_config(f, &problems);
    CHECK(c.snapDegrees == 50);              // the last of two, as the game reads it
    CHECK(c.turn == Turn::Smooth);
    CHECK(c.menuDistance == Config{}.menuDistance);  // unreadable: the default, and reported
    const Bindings b = vr::settings::read_bindings(f, &problems);
    CHECK(b.button[int(Action::Menu)] == pad::kPlus);
    CHECK(problems.size() == 2);
    Config d = c;
    d.menuDistance = 2.0f;
    d.leftHanded = true;
    vr::settings::write(f, d, b);
    std::string v;
    CHECK(f.get("resScale", v) && v == "2" && f.get("language", v) && v == "fr");  // not ours: untouched
    CHECK(f.lines[0] == "# Wind Waker HD settings" && f.lines[2] == "garbage line without equals");
    int snaps = 0;
    for (const auto& l : f.lines) snaps += l.rfind("vr.snapDegrees=", 0) == 0;
    CHECK(snaps == 1);                       // one line per key after writing
    CHECK(f.get("vr.format", v) && v == std::to_string(kSettingsFormat));
    const Config e = vr::settings::read_config(f);
    CHECK(e.menuDistance == 2.0f && e.leftHanded && e.snapDegrees == 50);
    // a later format's file: the keys this version knows still read
    vr::settings::File g;
    g.lines = {"vr.format=7", "vr.menuHeight=0.2", "vr.somethingNew=1"};
    CHECK(near(vr::settings::read_config(g).menuHeight, 0.2f));
    // out-of-range values are clamped to the documented range
    g.lines = {"vr.menuScale=99"};
    float lo, hi;
    CHECK(float_range("vr.menuScale", lo, hi) && vr::settings::read_config(g).menuScale == hi);
    // saving through a temporary file, and loading it back; a missing file is an empty one
    const std::string dir = (std::filesystem::temp_directory_path() / "wwhd_vr_test").string();
    std::filesystem::create_directories(dir);
    const std::string path = dir + "/settings.ini";
    std::filesystem::remove(path);
    std::string err;
    vr::settings::File h;
    CHECK(h.load(path, err) && h.lines.empty());
    auto rename = [](const std::string& a, const std::string& b) {
        std::error_code ec;
        std::filesystem::rename(a, b, ec);
        return !ec;
    };
    CHECK(f.save(path, err, rename));
    CHECK(f.save(path, err, rename));  // replacing an existing file
    CHECK(h.load(path, err) && h.lines == f.lines);
    CHECK(!std::filesystem::exists(path + ".vr-tmp"));
    std::filesystem::remove_all(dir);
}

// natural arm motion: shoulder shrug, elbow side, wrist limit, twist
static void test_arm_natural() {
    ArmJoints a;
    a.upper.pos = {10, 100, 0};
    a.lower.pos = {12, 83, 2};
    a.hand.pos = {12, 65, 0};
    Joint clav;
    clav.pos = {2, 103, 0};
    ArmStyle st;
    st.pole = natural_pole(0, 1);
    // the natural pole of the right arm: down, to Link's right (heading 0: -X), back (-Z)
    CHECK(st.pole.y < -0.7f && st.pole.x < 0 && st.pole.z < 0);
    CHECK(natural_pole(0, -1).x > 0);
    // the elbow from the player's body: relaxed it matches the heading version; it follows the body when the player
    // turns, swings out when the hand is raised, and stays a unit direction
    CHECK(near(natural_pole_body({0, 0, 1}, 1, {}, 35), natural_pole(0, 1), 1e-4f));
    CHECK(near(natural_pole_body({1, 0, 0}, 1, {}, 35), natural_pole(kPi / 2, 1), 1e-4f));
    {
        const Vec3 relaxed = natural_pole_body({0, 0, 1}, 1, {0, -30, 10}, 35);
        const Vec3 raised = natural_pole_body({0, 0, 1}, 1, {0, 30, 10}, 35);
        CHECK(-raised.x > -relaxed.x && raised.y > relaxed.y && raised.y < 0);  // further out (-X is right), less down
        CHECK(std::fabs(length(raised) - 1) < 1e-4f);
        const Vec3 ahead = natural_pole_body({0, 0, 1}, -1, {0, 0, 35}, 35);
        CHECK(std::fabs(ahead.z) < 1e-4f && ahead.x > 0);  // reaching forward: under and out, not back
    }
    // the elbow stays a hinge: the animation bends it in the XY plane (hinge Z); a target that needs a bend in
    // another plane turns the upper arm about its axis, so the forearm turns relative to it about the hinge only
    {
        ArmJoints an;
        an.upper.pos = {0, 0, 0};
        an.lower.pos = {17, 0, 0};
        an.hand.pos = {17, -18, 0};  // bent 90 degrees downwards: hinge -Z (cross(+X, -Y))
        an.upper.rot = an.lower.rot = an.hand.rot = Quat{};
        const Vec3 animHinge = normalize(cross(an.lower.pos - an.upper.pos, an.hand.pos - an.lower.pos));
        ArmStyle hs;
        hs.pole = {0, 0, -1};  // the elbow out to -Z instead of the animation's +Y side
        hs.poleBlend = 1;
        hs.shrug = 0;
        Vec3 hingeLocal;
        const ArmJoints o = pose_arm_natural(an, nullptr, {20, 5, 5}, {}, hs, 1, nullptr, &hingeLocal);
        const Vec3 n = normalize(cross(o.lower.pos - o.upper.pos, o.hand.pos - o.lower.pos));
        CHECK(near(rotate(o.upper.rot, hingeLocal), n, 1e-3f));          // the upper arm's hinge on the new bend normal
        CHECK(near(rotate(o.lower.rot, animHinge), n, 1e-3f));           // the forearm's too: a pure hinge turn
        CHECK(near(rotate(o.upper.rot, {1, 0, 0}), normalize(o.lower.pos - o.upper.pos), 1e-3f));  // bone axis kept
        // a straight animated arm afterwards keeps the hinge it learnt
        ArmJoints straight = an;
        straight.hand.pos = {35, 0, 0};
        const ArmJoints o2 = pose_arm_natural(straight, nullptr, {20, 5, 5}, {}, hs, 1, nullptr, &hingeLocal);
        const Vec3 n2 = normalize(cross(o2.lower.pos - o2.upper.pos, o2.hand.pos - o2.lower.pos));
        CHECK(near(rotate(o2.upper.rot, hingeLocal), n2, 1e-3f));
    }
    // the world matched to Link's arm: 35 units against a 0.62 m arm, clamped to the settings' range
    CHECK(std::fabs(world_scale_for_arms(35, 0.62f) - 56.45f) < 0.01f && world_scale_for_arms(10, 1) == 40.0f);
    const float lu = length(a.lower.pos - a.upper.pos), ll = length(a.hand.pos - a.lower.pos);
    // a high far reach: the clavicle turns, but no more than its limit; the arm keeps its lengths
    Joint clavOut;
    const Vec3 target{20, 140, -25};
    ArmJoints p = pose_arm_natural(a, &clav, target, {0, 1, -1}, st, 1.0f, &clavOut);
    CHECK(angle_between(clavOut.rot, clav.rot) > 0.01f && angle_between(clavOut.rot, clav.rot) <= st.shrugMax + 1e-3f);
    CHECK(near(length(p.upper.pos - clav.pos), length(a.upper.pos - clav.pos), 1e-3f));  // the shoulder stays on the clavicle
    CHECK(near(length(p.lower.pos - p.upper.pos), lu, 1e-3f) && near(length(p.hand.pos - p.lower.pos), ll, 1e-2f));
    CHECK(length(p.hand.pos - target) < length(a.hand.pos - target));
    // a close reach does not shrug
    pose_arm_natural(a, &clav, a.upper.pos + Vec3{0, -10, -5}, {}, st, 1.0f, &clavOut);
    CHECK(angle_between(clavOut.rot, clav.rot) < 0.05f);
    // the wrist bends no more than its limit from the forearm, however the controller points
    p = pose_arm_natural(a, nullptr, {14, 85, -20}, {0, 0, 1}, st, 1.0f);
    const Vec3 local = rotate(conjugate(a.hand.rot), normalize(a.hand.pos - a.lower.pos));
    const Vec3 pointing = rotate(p.hand.rot, local), forearm = normalize(p.hand.pos - p.lower.pos);
    CHECK(std::acos(std::clamp(dot(pointing, forearm), -1.0f, 1.0f)) <= st.wristLimit + 1e-3f);
    // twist turns the hand about its pointing axis only (the pointing stays)
    ArmStyle tw = st;
    tw.twist = 0.8f;
    const ArmJoints q = pose_arm_natural(a, nullptr, {14, 85, -20}, {0, 0, -1}, tw, 1.0f);
    const ArmJoints r = pose_arm_natural(a, nullptr, {14, 85, -20}, {0, 0, -1}, st, 1.0f);
    CHECK(near(rotate(q.hand.rot, local), rotate(r.hand.rot, local), 1e-3f));
    CHECK(near(angle_between(q.hand.rot, r.hand.rot), 0.8f, 1e-3f));
    // detached arms (vr.detachedArms): a target beyond the reach carries the whole arm out from the shoulder by what
    // the reach lacks (at most the given shift), so the hand gets there with every bone its own length; nothing for
    // a target within reach; the wrist's and twist's limits open to a half turn
    {
        const float reach = lu + ll;
        const Vec3 far = a.upper.pos + normalize(Vec3{1, -0.3f, -2}) * (reach * 1.5f);
        const Vec3 shift = detached_shift(a.upper.pos, far, reach, reach);
        CHECK(near(length(shift), reach * 0.5f, 1e-3f));
        CHECK(near(normalize(shift), normalize(far - a.upper.pos), 1e-4f));
        ArmJoints moved = a;
        moved.upper.pos = moved.upper.pos + shift;
        moved.lower.pos = moved.lower.pos + shift;
        moved.hand.pos = moved.hand.pos + shift;
        const ArmJoints d = pose_arm_natural(moved, nullptr, far, {}, st, 1.0f);
        CHECK(length(d.hand.pos - far) < 0.05f * reach);  // the hand on the controller
        CHECK(near(length(d.lower.pos - d.upper.pos), lu, 1e-3f) && near(length(d.hand.pos - d.lower.pos), ll, 1e-2f));
        const ArmJoints held = pose_arm_natural(a, nullptr, far, {}, st, 1.0f);
        CHECK(length(held.hand.pos - far) > 0.4f * reach);  // without: held to the shoulder's reach
        CHECK(length(detached_shift(a.upper.pos, a.upper.pos + Vec3{0, -10, -5}, reach, reach)) == 0);  // within reach
        CHECK(near(length(detached_shift(a.upper.pos, a.upper.pos + Vec3{0, 0, -reach * 4}, reach, reach)), reach, 1e-3f));
        CHECK(length(detached_shift(a.upper.pos, Vec3{NAN, 0, 0}, reach, reach)) == 0);
        CHECK(detached_limit(st.wristLimit, kPi, 0) == st.wristLimit && detached_limit(st.wristLimit, kPi, 1) == kPi);
        CHECK(near(detached_limit(1.0f, 3.0f, 0.5f), 2.0f, 1e-6f) && detached_limit(1.0f, 3.0f, 7) == 3.0f);
        // the wrist limit opened: the hand points where the controller does, beyond the normal 80 degrees
        ArmStyle open = st;
        open.wristLimit = kPi;
        const ArmJoints w = pose_arm_natural(a, nullptr, {14, 85, -20}, {0, 0, 1}, open, 1.0f);
        CHECK(near(rotate(w.hand.rot, local), Vec3{0, 0, 1}, 1e-3f));
    }
    // an empty hand's roll from level (ArmStyle::levelUp): the same hand however the animation rolls it about the
    // forearm (Link turned, his run cycle); level with no controller roll; the controller's roll on top
    {
        const Vec3 fwdDir{0, 0, -1};
        ArmStyle lv = st;
        lv.levelUp = level_hand_up(a.hand.rot, local, fwdDir);
        CHECK(near(dot(lv.levelUp, local), 0.0f, 1e-3f));
        const ArmJoints h0 = pose_arm_natural(a, nullptr, {14, 85, -20}, fwdDir, lv, 1.0f);
        const Vec3 axisNow = normalize(a.hand.pos - a.lower.pos);
        for (float roll : {0.7f, -1.9f, 2.8f}) {
            ArmJoints rolled = a;
            rolled.hand.rot = normalize(axis_angle(axisNow, roll) * a.hand.rot);
            // without: the animation's roll comes through
            CHECK(angle_between(pose_arm_natural(rolled, nullptr, {14, 85, -20}, fwdDir, st, 1.0f).hand.rot, r.hand.rot) > 0.3f);
            const ArmJoints h = pose_arm_natural(rolled, nullptr, {14, 85, -20}, fwdDir, lv, 1.0f);
            CHECK(angle_between(h.hand.rot, h0.hand.rot) < 1e-3f);
        }
        const Vec3 f0 = rotate(h0.hand.rot, local);
        CHECK(near(roll_from_level(f0, rotate(h0.hand.rot, lv.levelUp)), 0.0f, 1e-3f));
        lv.twist = 0.6f;
        const ArmJoints h1 = pose_arm_natural(a, nullptr, {14, 85, -20}, fwdDir, lv, 1.0f);
        CHECK(near(rotate(h1.hand.rot, local), f0, 1e-3f));
        CHECK(near(roll_from_level(f0, rotate(h1.hand.rot, lv.levelUp)), 0.6f, 1e-3f));
    }
    // an empty hand held rigidly to its controller (ArmStyle::rigid): it turns exactly as the controller does, whatever
    // the animation's roll; pointing straight down, a turn of the body turns it by that much and no more (the roll from
    // level had spun it there)
    {
        const Vec3 fwdDir{0, 0, -1};
        ArmStyle rg = st;
        rg.wristLimit = kPi;  // (the wrist's limit off: the controller's turn alone)
        rg.rigid = true;
        rg.ctrlToHand = controller_to_hand(level_hand(a.hand.rot, local, fwdDir), fwdDir);
        const Quat level = controller_level(fwdDir);
        rg.ctrl = level;
        const ArmJoints h0 = pose_arm_natural(a, nullptr, {14, 85, -20}, fwdDir, rg, 1.0f);
        CHECK(near(rotate(h0.hand.rot, local), fwdDir, 1e-3f));  // level and forward: the hand points forward
        ArmJoints rolled = a;
        rolled.hand.rot = normalize(axis_angle(normalize(a.hand.pos - a.lower.pos), 1.9f) * a.hand.rot);
        CHECK(angle_between(pose_arm_natural(rolled, nullptr, {14, 85, -20}, fwdDir, rg, 1.0f).hand.rot, h0.hand.rot) < 1e-3f);
        // pointing down, then the body (and the controller with it) turned 30 degrees about the vertical
        const Quat down = normalize(axis_angle({1, 0, 0}, -kPi / 2) * level);
        rg.ctrl = down;
        const ArmJoints d0 = pose_arm_natural(a, nullptr, {14, 85, -20}, rotate(down, {0, 0, -1}), rg, 1.0f);
        rg.ctrl = normalize(yaw_quat(0.52f) * down);
        const ArmJoints d1 = pose_arm_natural(a, nullptr, {14, 85, -20}, rotate(rg.ctrl, {0, 0, -1}), rg, 1.0f);
        CHECK(near(angle_between(d1.hand.rot, d0.hand.rot), 0.52f, 2e-2f));
    }
    tw.twist = 5.0f;  // clamped
    CHECK(near(angle_between(pose_arm_natural(a, nullptr, {14, 85, -20}, {0, 0, -1}, tw, 1.0f).hand.rot, r.hand.rot), st.twistLimit, 1e-3f));
    // invalid target, zero weight: the animation
    CHECK(near(pose_arm_natural(a, &clav, {NAN, 0, 0}, {}, st, 1.0f).hand.pos, a.hand.pos));
    CHECK(near(pose_arm_natural(a, &clav, target, {}, st, 0.0f).hand.pos, a.hand.pos));
    // controller roll: level 0, rolled right +, pointing straight up has no roll
    CHECK(near(controller_roll(Quat{}), 0));
    CHECK(near(controller_roll(axis_angle({0, 0, -1}, 0.5f)), 0.5f, 1e-3f));
    CHECK(near(controller_roll(yaw_quat(1.2f) * axis_angle({0, 0, -1}, -0.4f)), -0.4f, 1e-3f));
    CHECK(controller_roll(axis_angle({1, 0, 0}, kPi / 2)) == 0);
    CHECK(near(limit_angle({0, 0, 1}, {1, 0, 0}, 0.3f), rotate(axis_angle({0, 1, 0}, -0.3f), Vec3{1, 0, 0}), 1e-3f));
}

// a controller's pose through a short tracking gap (vr_tracking.h)
static void test_tracking_hold() {
    PoseHold h;
    Pose out;
    bool held = false;
    Pose a;
    a.position = {0.1f, 1.2f, -0.3f};
    CHECK(!hold_pose(h, false, false, a, 0.0, 2.0, out));            // nothing seen yet
    CHECK(hold_pose(h, true, true, a, 1.0, 2.0, out, &held) && !held && near(out.position, a.position));
    Pose b;
    b.position = {9, 9, 9};
    b.orientation = axis_angle({0, 1, 0}, 0.5f);
    // position lost, orientation still valid: the last position with the fresh orientation
    CHECK(hold_pose(h, false, true, b, 1.5, 2.0, out, &held) && held && near(out.position, a.position));
    CHECK(angle_between(out.orientation, b.orientation) < 1e-4f);
    // both lost within the hold: the last valid pose
    CHECK(hold_pose(h, false, false, b, 2.9, 2.0, out, &held) && held && near(out.position, a.position));
    // a longer loss: untracked
    CHECK(!hold_pose(h, false, false, b, 3.5, 2.0, out, &held) && !held);
    // tracked again: fresh at once
    CHECK(hold_pose(h, true, true, b, 3.6, 2.0, out, &held) && !held && near(out.position, b.position));

    // the tracked bit (track_pose): a valid but untracked position (the runtime's estimate out of view) is a gap once the
    // hand has been tracked; normal tracking passes through unfiltered; back from a gap it blends, without a jump
    {
        PoseHold t;
        Pose p0, est, back;
        p0.position = {0.2f, 1.1f, -0.4f};
        est.position = {0.9f, 0.5f, 0.3f};  // drifted far off
        est.orientation = axis_angle({0, 1, 0}, 0.4f);
        back.position = {0.25f, 1.1f, -0.35f};
        CHECK(track_pose(t, true, true, true, p0, 0.0, 2.0, out, &held) && !held && near(out.position, p0.position));
        CHECK(track_pose(t, true, true, true, p0, 0.01, 2.0, out, &held) && near(out.position, p0.position));  // unfiltered
        // estimated: the last tracked position, the fresh orientation
        CHECK(track_pose(t, true, false, true, est, 0.5, 2.0, out, &held) && held && near(out.position, p0.position));
        CHECK(angle_between(out.orientation, est.orientation) < 1e-4f);
        // estimated for longer than the hold: the estimate (the best there is), not dropped; blended to it from the held
        // pose (no jump there either)
        CHECK(track_pose(t, true, false, true, est, 2.5, 2.0, out, &held) && !held && near(out.position, p0.position, 1e-4f));
        CHECK(track_pose(t, true, false, true, est, 2.65, 2.0, out, &held) && !held && near(out.position, est.position));
        // tracked again after a held stretch: blends from what was shown, done within kRecoverSeconds
        PoseHold u;
        track_pose(u, true, true, true, p0, 0.0, 2.0, out);
        track_pose(u, true, false, true, est, 0.2, 2.0, out, &held);
        CHECK(held && near(out.position, p0.position));
        CHECK(track_pose(u, true, true, true, back, 0.3, 2.0, out, &held) && !held);
        CHECK(near(out.position, p0.position, 1e-4f));  // the first tracked read starts where the held one was
        track_pose(u, true, true, true, back, 0.35, 2.0, out);
        CHECK(length(out.position - p0.position) > 0 && length(out.position - back.position) > 0);  // on the way
        track_pose(u, true, true, true, back, 0.41, 2.0, out);
        CHECK(near(out.position, back.position));  // there
        // a runtime that never reports the tracked bit: valid is enough, as before
        PoseHold v;
        CHECK(track_pose(v, true, false, true, est, 0.0, 2.0, out, &held) && !held && near(out.position, est.position));
        CHECK(track_pose(v, true, false, true, p0, 0.1, 2.0, out, &held) && !held && near(out.position, p0.position));
        // invalid: held, then dropped after the hold
        CHECK(track_pose(v, false, false, false, est, 1.0, 2.0, out, &held) && held && near(out.position, p0.position));
        CHECK(!track_pose(v, false, false, false, est, 3.0, 2.0, out, &held));
    }

    // the head's jumps (head_out_of_reach): the PSVR2 run of 2026-10-31, 1.44 m in 6 ms, 1.25 m of it down and 0.72 m
    // across, still there 0.47 s later, is still held then (it was taken, and the view sank through the floor)
    {
        const Vec3 last{0, 1.6f, 0}, sunk{0.72f, 1.6f - 1.25f, 0};
        CHECK(!head_out_of_reach({0.01f, 1.6f, 0}, last, 0.011, -1));  // a normal read
        CHECK(head_out_of_reach(sunk, last, 0.006, -1));                 // the jump
        CHECK(head_out_of_reach(sunk, last, 0.476, 0.47));               // 0.47 s later: still held
        CHECK(head_out_of_reach(sunk, last, 5.0, 4.99));
        CHECK(!head_out_of_reach({0.05f, 1.55f, 0.02f}, last, 0.48, 0.47));  // back near the last good one
        // across, a drifted estimate snapping back 1.2 m is taken once the reach has grown to it (as before)
        const Vec3 snapped{1.2f, 1.6f, 0};
        CHECK(head_out_of_reach(snapped, last, 0.011, -1));
        CHECK(head_out_of_reach(snapped, last, 0.2, 0.19));
        CHECK(!head_out_of_reach(snapped, last, 0.4, 0.39));
        // down within the reach at the jump (a crouch while held): taken
        CHECK(!head_out_of_reach({0.3f, 1.25f, 0}, last, 0.6, 0.5));
        // up, an estimate that drifted down snapping back 1.2 m: taken once the reach has grown to it
        const Vec3 drifted{0, 0.4f, 0}, found{0, 1.6f, 0};
        CHECK(head_out_of_reach(found, drifted, 0.2, 0.19));
        CHECK(!head_out_of_reach(found, drifted, 0.4, 0.39));
        // never a head in the room (2026-11-18, Sony's SteamVR driver before its tracking locked: 43 m out): the jump
        // to the real head is taken at once; a jump from the room out to there is still held
        const Vec3 placeholder{30.32f, 8.19f, 29.57f}, real{-0.05f, 0.83f, -0.75f};
        CHECK(!head_out_of_reach(real, placeholder, 0.011, -1));
        CHECK(!head_out_of_reach(real, placeholder, 1.0, 0.99));
        CHECK(head_out_of_reach(placeholder, real, 0.011, -1));
        CHECK(head_out_of_reach(placeholder, real, 5.0, 4.99));

        // back from it the view eases (head_ease): all of the offset at first, half halfway, none after
        const Vec3 off{0, 1.0f, 0};
        CHECK(near(head_ease(off, 10.0, 10.0), off));
        CHECK(near(head_ease(off, 10.0, 10.0 + kHeadEaseSeconds / 2), off * 0.5f, 1e-4f));
        CHECK(near(head_ease(off, 10.0, 10.0 + kHeadEaseSeconds), Vec3{}));
        CHECK(near(head_ease(off, -1, 10.0), Vec3{}));
    }

    // the floor limit (hold_above_floor): a view lower than the floor is held at it, a higher one left as it is
    {
        Vec3 low{1, -30, 2}, high{1, 80, 2};
        CHECK(hold_above_floor(low, 15.0f) && near(low, Vec3{1, 15, 2}));
        CHECK(!hold_above_floor(high, 15.0f) && near(high, Vec3{1, 80, 2}));
        CHECK(!hold_above_floor(low, -INFINITY));
        // in the water (above_water): swimming, the floor rises to kViewAboveWater over the surface; a surface under his
        // feet, too far over them, or unread leaves the floor as it was
        CHECK(near(above_water(15.0f, 0.0f, 100.0f), 100.0f + kViewAboveWater));
        CHECK(near(above_water(-INFINITY, 0.0f, 100.0f), 100.0f + kViewAboveWater));
        CHECK(near(above_water(15.0f, 0.0f, -5.0f), 15.0f));
        CHECK(near(above_water(15.0f, 0.0f, kWaterReach + 1.0f), 15.0f));
        CHECK(near(above_water(15.0f, 0.0f, -INFINITY), 15.0f));
        CHECK(near(above_water(200.0f, 0.0f, 100.0f), 200.0f));  // (a higher floor stays)
        // through the head controller: the sunk view held at the floor, nothing else changed
        HeadController h;
        Pose head;
        head.position = {0, 1.6f, 0};
        const Vec3 eyes{0, 120, 0};
        h.recenter(head, 0, 1);
        Pose sunk = head;
        sunk.position.y -= 1.25f;
        const Pose free = h.first_person(sunk, eyes, 0, 1.0f, 0, 1.0f, 100.0f, 0);
        CHECK(near(free.position.y, -5.0f, 0.01f));  // 125 units below his eyes at 120: under his feet at 0
        const Pose held = h.first_person(sunk, eyes, 0, 1.0f, 0, 1.0f, 100.0f, 0, 15.0f);
        CHECK(near(held.position.y, 15.0f, 0.01f) && near(held.position.x, free.position.x, 0.01f));
        CHECK(h.take_stats().floorHeld == 1);
    }
}

// the right stick down (crouch) and the grips (closing the hands): thresholds with hysteresis; the old ZR grip
static void test_stick_down_and_grip() {
    StickDown d;
    CHECK(!d.update(0, -0.1f) && !d.update(0.05f, -0.3f));   // drift and a light push: nothing
    CHECK(!d.update(0, 0.9f) && !d.update(0.9f, 0) && !d.update(-0.9f, 0));  // up, right, left: nothing
    CHECK(!d.update(0.8f, -0.7f));                              // more sideways than down (a turn): nothing
    CHECK(d.update(0.1f, -0.7f));                               // down: pressed
    CHECK(d.update(0.1f, -0.5f));                               // eased back a little: still held
    CHECK(!d.update(0, -0.3f));                                 // back towards the centre: released
    CHECK(!d.update(0, -0.5f));                                 // between the thresholds: stays released
    GripLatch g;
    CHECK(!g.update(0.3f) && g.update(0.7f) && g.update(0.5f) && !g.update(0.4f) && !g.update(0.55f));
    Bindings b;
    b.button[int(Action::OffGrip)] = pad::kZR;                  // as saved before format 2
    migrate_bindings(b, 1);
    CHECK(b.button[int(Action::OffGrip)] == 0);
    b.button[int(Action::OffGrip)] = pad::kZR;                  // chosen again under format 2: kept
    migrate_bindings(b, 2);
    CHECK(b.button[int(Action::OffGrip)] == pad::kZR);
    CHECK(Bindings{}.button[int(Action::RightStickDown)] == pad::kZR && Bindings{}.button[int(Action::OffGrip)] == 0);
    b.button[int(Action::MainTrigger)] = pad::kA;               // as saved before format 10: cleared (the item wheel)
    migrate_bindings(b, 9);
    CHECK(b.button[int(Action::MainTrigger)] == 0 && Bindings{}.button[int(Action::MainTrigger)] == 0);
    b.button[int(Action::MainTrigger)] = pad::kA;               // chosen again under format 10: kept
    migrate_bindings(b, 10);
    CHECK(b.button[int(Action::MainTrigger)] == pad::kA);
    // the sword tilt: before format 6 it was from the fist (another angle): the new default; from format 6 a chosen
    // value stays. The swing speeds: the old tip defaults become the hand's, chosen values stay
    Config old;
    old.gripPitchDegrees = 60;
    old.swingStartSpeed = 2.6f;
    old.swingEndSpeed = 1.2f;
    migrate_config(old, 5);
    CHECK(old.gripPitchDegrees == 20.0f && Config{}.gripPitchDegrees == 20.0f);
    CHECK(old.swingStartSpeed == 1.6f && old.swingEndSpeed == 0.8f);
    old.gripPitchDegrees = -40;
    migrate_config(old, 2);
    CHECK(old.gripPitchDegrees == 20.0f);
    old.gripPitchDegrees = 35;
    old.swingStartSpeed = 3.0f;
    migrate_config(old, 5);
    CHECK(old.gripPitchDegrees == 20.0f && old.swingStartSpeed == 3.0f);
    old.gripPitchDegrees = 35;
    migrate_config(old, 6);
    CHECK(old.gripPitchDegrees == 35.0f);
}

// the view toggle: one toggle per short right click, released; never while held, nor with the recentre gesture
static void test_view_toggle() {
    ClickToggle t;
    const float dt = 1.0f / 90.0f;
    CHECK(!t.update(true, false, dt) && !t.update(true, false, dt));  // pressed: nothing yet
    CHECK(t.update(false, false, dt));                                 // released: one toggle
    CHECK(!t.update(false, false, dt));                                // and no more
    bool fired = false;
    for (int i = 0; i < 90; ++i) fired |= t.update(true, false, dt);   // held a second
    CHECK(!fired && !t.update(false, false, dt));                      // a held click never toggles
    CHECK(!t.update(true, true, dt) && !t.update(false, false, dt));   // with the left click: the recentre gesture
    CHECK(!t.update(true, false, dt) && !t.update(true, true, dt) && !t.update(false, false, dt));  // left joins later
    t.reset();
    CHECK(!t.update(false, false, dt));
}

// the sword's state: swings only while held, the draw's slash without hits, a failed draw gives up, the shoulder
// reach with hysteresis
// the first-person eyes from the game's eye point (only while his head faces forward); the hearts on the arm: shown
// while looked at (hysteresis, fade), and placed so the heart row has its width and both eyes see it at its depth
static void test_sword_state() {
    const float dt = 1.0f / 30.0f;
    SwordMachine m;
    CHECK(m.sheathed() && !m.can_swing());
    m.update(false, false, false, dt);
    CHECK(m.state == SwordState::Sheathed);               // nothing asked: stays sheathed
    m.update(false, false, true, dt);
    CHECK(m.state == SwordState::Drawing && !m.can_swing());
    m.update(true, true, false, dt);                      // in the hand, the draw's slash set
    CHECK(m.state == SwordState::Held && m.can_swing() && !m.hits_allowed());
    for (int i = 0; i < 30; ++i) m.update(true, false, false, dt);
    CHECK(m.hits_allowed());                              // after the draw's slash: real attacks hit
    m.update(true, true, false, dt);
    CHECK(m.state == SwordState::Attacking && m.hits_allowed());
    m.update(true, false, false, dt);
    CHECK(m.state == SwordState::Held);
    m.update(false, false, false, dt);
    CHECK(m.state == SwordState::Sheathing && !m.can_swing());
    for (int i = 0; i < 30; ++i) m.update(false, false, false, dt);
    CHECK(m.state == SwordState::Sheathed);
    m.update(false, false, true, dt);
    for (int i = 0; i < 60; ++i) m.update(false, false, false, dt);
    CHECK(m.state == SwordState::Sheathed);               // a draw that never reached the hand gives up
    ShoulderReach r;
    CHECK(!r.update({0.4f, -0.3f, -0.3f}, 1));            // in front, low: no
    CHECK(r.update({0.15f, -0.05f, 0.1f}, 1));            // over the right shoulder: yes
    CHECK(r.update({0.15f, -0.05f, 0.1f + 0.3f}, 1));     // a little beyond the entry: still in (hysteresis)
    CHECK(!r.update({0.15f, 0.4f, 0.4f}, 1));             // well away: out
    CHECK(!r.update({-0.15f, -0.05f, 0.1f}, 1));          // over the other shoulder: not this hand's
    // only behind the body's front (the front of the neck and the chest are the handheld GamePad's): in front of the
    // shoulder, inside the reach's sphere, no; behind it yes; out again a little ahead of the front (hysteresis)
    {
        ShoulderReach f;
        CHECK(!f.update({0.05f, -0.15f, -0.03f}, 1));       // the front of the neck: the GamePad's
        CHECK(!f.update({0.04f, -0.10f, -0.05f}, 1));       // (nearer the middle than the shoulder: the plane as before)
        // (2026-11-24, easier over the shoulder: the owner's choice) the top and front of the shoulder itself, up to
        // 10 cm in front of the head's plane: the reach
        CHECK(f.update({0.15f, -0.10f, -0.05f}, 1));        // the front of the shoulder
        CHECK(f.update({0.15f, -0.05f, -0.12f}, 1));        // a little further forward again: still in (hysteresis)
        CHECK(!f.update({0.15f, -0.05f, -0.16f}, 1));       // past it: out
        ShoulderReach g;
        CHECK(!g.update({0.15f, -0.05f, -0.12f}, 1));       // 12 cm ahead of the plane: not in
        CHECK(g.update({0.15f, -0.05f, 0.02f}, 1));         // over it, behind the plane: in, as ever
        ShoulderReach lf;
        CHECK(!lf.update({-0.15f, -0.08f, -0.06f}, 1));     // the other shoulder's front: not this hand's
        ShoulderReach b;
        CHECK(!b.update({0.15f, -0.30f, 0.12f}, 1));        // behind, below the armpit (the GamePad's): no
        CHECK(b.update({0.15f, -0.18f, 0.12f}, 1));         // behind, above it: yes
        CHECK(b.update({0.15f, -0.24f, 0.12f}, 1));         // a little lower again: still in
        CHECK(!b.update({0.15f, -0.28f, 0.12f}, 1));        // past the hysteresis: out
        CHECK(near(kShoulderBottom, vr::handheld::HandheldConfig{}.zoneTop));  // one armpit line for both
        // the GamePad's zone leaves out the same place: the shoulder's front now too, the neck's front not
        CHECK(at_back_of_shoulders({0.15f, -0.08f, -0.06f}) && at_back_of_shoulders({-0.15f, -0.08f, -0.06f}) &&
              at_back_of_shoulders({0.15f, -0.05f, 0.02f}) && !at_back_of_shoulders({0.0f, -0.12f, -0.05f}));
        CHECK(!vr::handheld::in_grab_zone(vr::handheld::HandheldConfig{}, {0.15f, -0.08f, -0.06f}, 1));
        CHECK(vr::handheld::in_grab_zone(vr::handheld::HandheldConfig{}, {0.02f, -0.20f, -0.08f}, 1));  // the neck's foot
        CHECK(vr::handheld::in_grab_zone(vr::handheld::HandheldConfig{}, {0.10f, -0.19f, -0.08f}, 1));  // the collarbone's front
        ShoulderReach cb;
        CHECK(!cb.update({0.10f, -0.19f, -0.08f}, 1));          // (not the reach's)
        // the item wheel's shoulder (the off hand's pull): the same
        ItemWheel w;
        WheelInput wi;
        wi.allowed = wi.tracked = wi.emptyHanded = true;
        wi.side = -1;
        wi.shoulderOpens = false;                                 // (the pull: the last used item)
        wi.dt = 0.05f;
        wi.hand = {-0.6f, -0.3f, -0.4f};
        w.update(wi);                                             // (away first: armed)
        wi.hand = {-0.15f, -0.08f, -0.06f};
        wi.grip = true;
        bool pulled = false;
        for (int i = 0; i < 6; ++i) pulled = pulled || w.update(wi).pulled;
        CHECK(pulled);
        ItemWheel ws;
        wi.hand = {-0.6f, -0.3f, -0.4f};
        wi.grip = false;
        ws.update(wi);
        wi.hand = {-0.02f, -0.12f, -0.05f};
        wi.grip = true;
        pulled = false;
        for (int i = 0; i < 6; ++i) pulled = pulled || ws.update(wi).pulled;
        CHECK(!pulled);                                           // the front of the neck: the GamePad's, not the pull
    }
}

static void test_filters() {
    CHECK(near(follow(0, 10, 1.0f, 0), 10));
    const float a = follow(0, 10, 0.1f, 0.25f);
    const float b = follow(follow(0, 10, 0.05f, 0.25f), 10, 0.05f, 0.25f);
    CHECK(a > 0 && a < 10 && near(a, b, 1e-4f));  // two half steps = one step
}

// the wrist displays: one pane per element is the wrist's (docs/VR_WRIST_HUD.md, "One display of each element")
// the wrist HUD (vr_wrist_hud.h, docs/VR_WRIST_HUD.md): what it shows and where it goes
static void test_wrist_hud() {
    // hearts by quarters, as the save keeps life: 3 hearts and a quarter of 5
    CHECK(heart_count(20) == 5 && heart_count(12) == 3 && heart_count(15) == 3 && heart_count(80) == 20 && heart_count(0) == 0);
    CHECK(heart_quarters(13, 0) == 4 && heart_quarters(13, 2) == 4 && heart_quarters(13, 3) == 1 && heart_quarters(13, 4) == 0);
    CHECK(heart_quarters(0, 0) == 0 && heart_quarters(80, 19) == 4);
    // the panels' parts of the picture do not overlap and fit in it
    for (int a = 0; a < kWristPanels; ++a) {
        const WristRect& r = kWristRects[a];
        CHECK(r.x >= 0 && r.y >= 0 && r.x + r.w <= int(kWristHudWidth) && r.y + r.h <= int(kWristHudHeight));
        for (int b = a + 1; b < kWristPanels; ++b) {
            const WristRect& o = kWristRects[b];
            CHECK(r.y + r.h <= o.y || o.y + o.h <= r.y || r.x + r.w <= o.x || o.x + o.w <= r.x);
        }
    }
    // placement in the grip's frame (identity grip at the origin): the hearts face out of the back of the left hand
    // (-X), the items out of its palm (+X), the rupees out of the back of the right hand (+X); up along the forearm
    // towards the fingers (-Z); right-handed (not mirrored); placed towards the elbow and off the wrist
    const Pose grip{};
    const WristPlacement at{0.07f, 0.035f};
    struct Want { WristPanel panel; Vec3 out; };
    // (the rupees under the right wrist, its palm -X; the magic on top of it, its back +X)
    for (const Want& w : {Want{kWristHearts, {-1, 0, 0}}, Want{kWristItems, {1, 0, 0}}, Want{kWristRupees, {-1, 0, 0}},
                          Want{kWristMagic, {1, 0, 0}}}) {
        const Pose p = wrist_panel_pose(grip, w.panel, at);
        const Vec3 x = rotate(p.orientation, {1, 0, 0}), y = rotate(p.orientation, {0, 1, 0}), z = rotate(p.orientation, {0, 0, 1});
        CHECK(near(z, w.out, 1e-4f) && near(y, Vec3{0, 0, -1}, 1e-4f));
        CHECK(near(cross(x, y), z, 1e-4f));  // right-handed: the text reads left to right
        CHECK(near(p.position, Vec3{0, 0, 0.07f} + w.out * 0.035f, 1e-5f));
    }
    // the magic on the right wrist and the hearts on the left read the same way when both backs face up: palms down
    // (left: +X down to the floor... its back -X up; right: its back +X up), each panel's x points to the wearer's right
    {
        const Pose left{yaw_quat(0) * axis_angle({0, 0, 1}, -kPi / 2), {}};   // the left hand rolled: its -X up
        const Pose right{axis_angle({0, 0, 1}, kPi / 2), {}};                 // the right hand rolled: its +X up
        const Pose h = wrist_panel_pose(left, kWristHearts, at), r = wrist_panel_pose(right, kWristMagic, at);
        CHECK(near(rotate(h.orientation, {0, 0, 1}), Vec3{0, 1, 0}, 1e-4f) && near(rotate(r.orientation, {0, 0, 1}), Vec3{0, 1, 0}, 1e-4f));
        CHECK(near(rotate(h.orientation, {1, 0, 0}), rotate(r.orientation, {1, 0, 0}), 1e-4f));  // the same reading direction
    }
    // a grip somewhere: the panel moves and turns with it
    {
        const Pose g{axis_angle({0, 1, 0}, 0.7f), {0.3f, 1.1f, -0.4f}};
        const Pose p = wrist_panel_pose(g, kWristMagic, at);
        CHECK(near(p.position, g.position + rotate(g.orientation, Vec3{0.035f, 0, 0.07f}), 1e-5f));
        // the magic bar: the whole panel once Link has magic (the first meter or doubled); filled by what is left
        CHECK(magic_bar_length(0) == 0 && magic_bar_length(16) == 1.0f && magic_bar_length(32) == 1.0f);
        CHECK(magic_bar_fill(8, 16) == 0.5f && magic_bar_fill(0, 32) == 0 && magic_bar_fill(40, 32) == 1.0f && magic_bar_fill(5, 0) == 0);
        CHECK(near(rotate(p.orientation, {0, 0, 1}), rotate(g.orientation, {1, 0, 0}), 1e-4f));
    }
    // level and turned to the eyes (the hearts and rupees): faces the head, its x horizontal, right-handed; from above
    // its x is the head's right
    for (const Vec3& headAt : {Vec3{0.1f, 1.6f, 0.2f}, Vec3{-0.3f, 1.2f, -0.1f}}) {
        const Vec3 panelAt{0.05f, 1.05f, -0.3f};
        const Quat q = level_facing(panelAt, headAt, {1, 0, 0});
        const Vec3 x = rotate(q, {1, 0, 0}), y = rotate(q, {0, 1, 0}), z = rotate(q, {0, 0, 1});
        CHECK(near(z, normalize(headAt - panelAt), 1e-4f) && std::fabs(x.y) < 1e-4f && y.y > 0);
        CHECK(near(cross(x, y), z, 1e-4f));
    }
    {
        const Quat q = level_facing({0, 1, -0.2f}, {0, 1.5f, -0.2f}, {0, 0, -1});  // straight below the eyes
        CHECK(near(rotate(q, {1, 0, 0}), Vec3{0, 0, -1}, 1e-4f) && near(rotate(q, {0, 0, 1}), Vec3{0, 1, 0}, 1e-4f));
    }
    // shown while it faces the eyes: within 45 degrees to show, 60 to stay; not from behind or far away
    const Pose face{{}, {0, 0, -0.4f}};  // facing +Z, the eyes at the origin
    CHECK(wrist_panel_facing(face, {0, 0, 0}, false));
    CHECK(!wrist_panel_facing(face, {0, 0, -0.8f}, true));                     // its back
    const Vec3 at50{std::sin(0.87f) * 0.4f, 0, -0.4f + std::cos(0.87f) * 0.4f};  // 50 degrees off its face
    CHECK(!wrist_panel_facing(face, at50, false) && wrist_panel_facing(face, at50, true));
    CHECK(!wrist_panel_facing(face, {0, 0, 1.0f}, true));                      // too far
}

static void test_item_wheel() {
    // ---- the inventory: owned items only, no bags (their contents are pages), no swords, bottles as their contents
    WheelSave s;
    s.items[0] = 0x20;   // telescope
    s.items[4] = 0x24;   // the Spoils Bag
    s.items[12] = 0x35;  // bow with fire and ice arrows
    s.items[13] = 0x31;  // bombs
    s.items[14] = 0x57;  // a bottled fairy
    s.items[15] = 0x50;  // an empty bottle
    s.items[19] = 0x3E;  // (a sword where none belongs: never offered)
    s.beast[0] = 0x45, s.beastNum[0] = 3;  // three skull necklaces
    s.bait[0] = 0x82, s.baitNum[0] = 5;    // all-purpose bait, but no Bait Bag: not offered
    s.arrows = 30, s.bombs = 0;
    s.buttons[1] = 13;  // the bombs on Y
    std::vector<WheelPageItems> pages = wheel_pages(s);
    CHECK(pages.size() == 2);
    CHECK(pages[0].page == WheelPage::Items && pages[1].page == WheelPage::Spoils);
    const auto& items = pages[0].entries;
    CHECK(items.size() == 5);  // telescope, bow, bombs, fairy, empty bottle
    CHECK(items[0].item == 0x20 && items[0].key == 0 && items[0].count == -1 && items[0].button == -1);
    CHECK(items[1].item == 0x35 && items[1].count == 30 && !items[1].empty && items[1].detail == "Fire and Ice Arrows");
    CHECK(items[2].item == 0x31 && items[2].count == 0 && items[2].empty && items[2].button == 1);
    CHECK(items[3].item == 0x57 && items[3].key == 14 && std::string(item_name(items[3].item)) == "Fairy");
    for (const auto& p : pages)
        for (const auto& e : p.entries) CHECK(!sword_or_shield(e.item) && !bag_item(e.item));
    CHECK(pages[1].entries.size() == 1 && pages[1].entries[0].key == 0x18 && pages[1].entries[0].count == 3);
    // the Bait Bag owned: its page; an empty save: nothing at all
    s.items[11] = 0x2C;
    pages = wheel_pages(s);
    CHECK(pages.size() == 3 && pages[2].page == WheelPage::Bait && pages[2].entries[0].key == 0x24 && pages[2].entries[0].count == 5);
    CHECK(wheel_pages(WheelSave{}).empty());
    // the sails are not on the wheel (asked for in the headset)
    {
        WheelSave sail;
        sail.items[1] = 0x78;
        CHECK(wheel_pages(sail).empty());
        sail.items[1] = 0x77;
        CHECK(wheel_pages(sail).empty());
    }
    // the layout: the title's band above the ring; the icons inside it, apart, as large as fit
    for (int n : {1, 4, 9, 16, 17}) {
        const WheelLayout l = wheel_layout(768.0f, n);
        CHECK(l.ring <= 384.0f - kWheelTitleBand && l.icon >= 12.0f);
        CHECK(l.centres + l.icon * kWheelChosenScale <= l.ring);  // the chosen icon inside the ring
        if (n > 1) CHECK(2.0f * l.centres * std::sin(kPi / float(n)) >= 2.0f * l.icon);  // neighbours apart
    }

    // ---- the game's assignment: the key on the button; a button that held it takes the button's old key
    const uint8_t before[3] = {0x00, 0x0D, 0xFF};  // telescope on X, bombs on Y, nothing on R
    ButtonKeys k = assign_button(before, 0, 0x0D);  // the bombs on X: the telescope moves to Y
    CHECK(k.keys[0] == 0x0D && k.keys[1] == 0x00 && k.keys[2] == 0xFF);
    k = assign_button(before, 2, 0x0E);  // a bottle on R: the others stay
    CHECK(k.keys[0] == 0x00 && k.keys[1] == 0x0D && k.keys[2] == 0x0E);
    k = assign_button(before, 0, 0x00);  // already there: nothing changes
    CHECK(k.keys[0] == 0x00 && k.keys[1] == 0x0D);

    // ---- the gesture (body frame from the head: x right, y up, z back; the off hand on the left)
    const float dt = 1.0f / 60.0f;
    const Vec3 shoulder = ItemWheel::shoulder(-1), side{-0.25f, -0.45f, 0.0f}, front{-0.1f, -0.3f, -0.35f};
    auto input = [&](Vec3 hand) {
        WheelInput in;
        in.allowed = true, in.tracked = true, in.hand = hand, in.side = -1, in.dt = dt, in.grip = true;
        return in;
    };
    auto run = [&](ItemWheel& w, Vec3 hand, int frames, WheelEvent* last = nullptr) {
        WheelEvent any;
        for (int i = 0; i < frames; ++i) {
            const WheelEvent e = w.update(input(hand));
            any.opened |= e.opened, any.committed |= e.committed, any.cancelled |= e.cancelled;
        }
        if (last) *last = any;
    };
    // (2026-11-22) the shoulder's pull, vr.shoulderItemWheel off: held at the shoulder, one pull, the wheel never opens;
    // again only after the hand has left the shoulder
    {
        ItemWheel pw;
        pw.set_pages({5});
        auto pull = [&](Vec3 hand, int frames, bool grip = true) {
            int pulls = 0;
            bool opened = false;
            for (int i = 0; i < frames; ++i) {
                WheelInput pin = input(hand);
                pin.shoulderOpens = false;
                pin.grip = grip;
                const WheelEvent pe = pw.update(pin);
                pulls += pe.pulled;
                opened |= pe.opened;
            }
            return std::make_pair(pulls, opened);
        };
        CHECK(pull(shoulder, 3).first == 0);                     // passing through: nothing
        pull(side, 5);
        CHECK(pull(shoulder, 3, false).first == 0);              // no grip: nothing
        pull(side, 5);
        const auto held = pull(shoulder, 60);
        CHECK(held.first == 1 && !held.second && !pw.open());   // held: one pull, no wheel
        pull(side, 40);                                          // left the shoulder (past the cooldown)
        CHECK(pull(shoulder, 30).first == 1);                    // again
        // which button: the one holding the last item; none holding it: -1 (put back first); none used: the fallback
        const uint8_t xyr[3] = {0x20, 0x27, kNoItem};            // bow on X, hookshot on Y, nothing on R
        CHECK(last_item_button(xyr, 0x27, 0, kNoItem) == 1);
        CHECK(last_item_button(xyr, 0x31, 0, kNoItem) == -1);    // taken off its button
        CHECK(last_item_button(xyr, 0x27, 0, 0x27) == -1);       // Link holds it already
        CHECK(last_item_button(xyr, kNoItem, 0, kNoItem) == 0);  // none used yet: X's item
        CHECK(last_item_button(xyr, kNoItem, 2, kNoItem) == -1); // and R holds nothing
    }
    ItemWheel w;
    w.set_pages({5, 1});
    WheelEvent e;
    // passing through the shoulder (a few frames) opens nothing
    run(w, shoulder, 3, &e);
    run(w, side, 5);
    CHECK(!e.opened && w.phase() == WheelPhase::Idle);
    // held there: it opens once
    run(w, shoulder, 20, &e);
    CHECK(e.opened && w.phase() == WheelPhase::Selecting);
    // the stick: one step per push, repeats while held, the selection stays when it is let go
    WheelInput in = input(shoulder);
    in.stickX = 0.9f;
    w.update(in);
    CHECK(w.index() == 1);
    for (int i = 0; i < int(ItemWheel::kRepeatFirst / dt) - 2; ++i) w.update(in);
    CHECK(w.index() == 1);  // not yet repeating
    for (int i = 0; i < 6; ++i) w.update(in);
    CHECK(w.index() == 2);  // the first repeat
    in.stickX = 0;
    for (int i = 0; i < 30; ++i) w.update(in);
    CHECK(w.index() == 2);
    in.stickX = -0.9f;
    w.update(in);
    CHECK(w.index() == 1);
    in.stickX = 0, in.stickY = -0.9f;  // down: the next page
    w.update(in);
    CHECK(w.page() == 1 && w.index() == 0);
    in.stickY = 0;
    w.update(in);
    in.stickY = 0.9f;  // up: back (wraps)
    w.update(in);
    CHECK(w.page() == 0);
    in.stickY = 0;
    w.update(in);
    // a small push inside the dead zone does nothing
    in.stickX = 0.4f;
    for (int i = 0; i < 60; ++i) w.update(in);
    CHECK(w.index() == 0);
    // the hand forward: committed once, closed; then the cooldown
    run(w, Vec3{-0.3f, -0.4f, -0.1f}, 3);  // on the way (out of the shoulder, not yet in front)
    CHECK(w.phase() == WheelPhase::Committing);
    run(w, front, 1, &e);
    CHECK(e.committed && w.phase() == WheelPhase::Cooldown);
    run(w, front, 60, &e);
    CHECK(!e.opened && !e.committed);
    // back to the shoulder: it opens again (the hand has left it since)
    run(w, shoulder, 20, &e);
    CHECK(e.opened);
    // the hand dropped to the side (not to the front): cancelled after the commit window, nothing chosen
    run(w, side, int(ItemWheel::kCommitWindow / dt) + 5, &e);
    CHECK(e.cancelled && !e.committed);
    // tracking lost while choosing: cancelled, never committed
    run(w, side, 30);
    run(w, shoulder, 20, &e);
    CHECK(e.opened);
    WheelInput lost = input(front);
    lost.tracked = false;
    e = w.update(lost);
    CHECK(e.cancelled && !e.committed);
    // play stops allowing it (an event, a menu, Link falls): cancelled
    run(w, side, 30);
    run(w, shoulder, 20, &e);
    CHECK(e.opened);
    WheelInput blocked = input(shoulder);
    blocked.allowed = false;
    e = w.update(blocked);
    CHECK(e.cancelled);
    // the right stick clicked: cancelled
    run(w, side, 30);
    run(w, shoulder, 20, &e);
    CHECK(e.opened);
    WheelInput click = input(shoulder);
    click.cancel = true;
    e = w.update(click);
    CHECK(e.cancelled && !e.committed);
    // the sword hand at its own shoulder (its draw): the wheel does not open
    run(w, side, 30);
    for (int i = 0; i < 30; ++i) {
        WheelInput both = input(shoulder);
        both.swordReaching = true;
        CHECK(!w.update(both).opened);
    }
    // not allowed (third person, a menu): it never opens
    ItemWheel n;
    n.set_pages({3});
    for (int i = 0; i < 30; ++i) {
        WheelInput no = input(shoulder);
        no.allowed = false;
        CHECK(!n.update(no).opened);
    }
    // the sword hand's trigger while Link holds nothing: a press opens it (wherever the off hand is), the stick chooses,
    // letting go commits; with something in hand, or held from before, it opens nothing; the stick's click cancels
    {
        auto trig = [&](bool held, bool empty = true) {
            WheelInput t = input(side);
            t.grip = false, t.trigger = held, t.triggerHand = true, t.emptyHanded = empty;
            return t;
        };
        ItemWheel tw;
        tw.set_pages({5});
        CHECK(!tw.update(trig(true, false)).opened);  // the sword out: nothing
        tw.update(trig(false));
        CHECK(!tw.update(trig(true, false)).opened);
        CHECK(!tw.update(trig(true)).opened);         // put away while held: not a new press
        tw.update(trig(false));
        CHECK(tw.update(trig(true)).opened && tw.by_trigger());
        WheelInput t = trig(true);
        t.stickX = 0.9f;
        CHECK(!tw.update(t).committed && tw.index() == 1);
        for (int i = 0; i < 30; ++i) CHECK(!tw.update(trig(true)).committed);  // held: still choosing
        e = tw.update(trig(false));
        CHECK(e.committed && tw.index() == 1 && tw.phase() == WheelPhase::Cooldown);
        for (int i = 0; i < 30; ++i) tw.update(trig(false));
        CHECK(tw.update(trig(true)).opened);
        t = trig(true);
        t.cancel = true;
        e = tw.update(t);
        CHECK(e.cancelled && !e.committed);
        for (int i = 0; i < 30; ++i) tw.update(trig(false));
        CHECK(tw.update(trig(true)).opened);
        t = trig(true);
        t.triggerHand = false;  // the sword hand lost: cancelled, not committed
        e = tw.update(t);
        CHECK(e.cancelled && !e.committed);
    }
    // ---- choosing by hand (vr.itemWheelHand): the item under the hand's point, slices of the ring, kept near an edge
    {
        const float size = 0.42f, m = size / float(kWheelPixels);
        auto at = [&](int i, int n, float share = 1.0f, float z = 0.0f) {  // on item i's centre (share of its radius)
            const WheelLayout l = wheel_layout(float(kWheelPixels), n);
            float x, y;
            ring_position(i, n, l.centres * share, x, y);
            return Vec3{x * m, -y * m, z};  // (picture y down; the wheel's frame y up)
        };
        for (int n : {1, 2, 5, 8, 16}) {
            for (int i = 0; i < n; ++i) CHECK(wheel_hover(at(i, n), size, n, -1) == i);  // every item can be chosen
            CHECK(wheel_hover(Vec3{0, 0, 0}, size, n, -1) == -1);                       // the middle: none
            CHECK(wheel_hover(at(0, n, 1.0f, 0.35f), size, n, -1) == -1);               // well in front: none
            CHECK(wheel_hover(at(0, n, 1.0f, -0.3f), size, n, -1) == -1);               // far behind: none
            CHECK(wheel_hover(at(0, n, 1.0f, 0.15f), size, n, -1) == 0);                // near in front: counts
            CHECK(wheel_hover(Vec3{0.5f, 0.5f, 0}, size, n, -1) == -1);                 // off the picture
            CHECK(wheel_hover(Vec3{NAN, 0, 0}, size, n, -1) == -1);
        }
        // as seen (2026-11-23, the headset: "I had to push my hand too far forward"): the eyes 50 cm in front of the
        // wheel; a fingertip only 20 cm out from the eyes, over an item as seen, chooses it (it was 30 cm or more before
        // anything counted); the same line further out lands on the same place; a fingertip at the eyes, or behind them,
        // chooses nothing; far through the wheel nothing
        {
            const Vec3 eye{0.0f, 0.14f, 0.50f};
            for (int n : {5, 8, 16})
                for (int i = 0; i < n; ++i) {
                    const Vec3 target = at(i, n);  // (an item's centre on the wheel's face)
                    for (float out : {0.15f, 0.20f, 0.35f, 0.50f, 0.60f}) {
                        const Vec3 tip = eye + (target - eye) * (out / 0.50f);  // (the fingertip on the line, `out` along it)
                        Vec3 seen;
                        CHECK(wheel_seen_point(eye, tip, seen) && near(seen, target, 1e-4f));
                        CHECK(wheel_hover(seen, size, n, -1) == i);
                    }
                }
            Vec3 seen;
            CHECK(!wheel_seen_point(eye, eye + Vec3{0.05f, -0.1f, -0.03f}, seen));  // (at the eyes: not out in front)
            CHECK(!wheel_seen_point(eye, eye + Vec3{0.0f, -0.2f, 0.10f}, seen));    // (behind the eyes)
            CHECK(!wheel_seen_point(eye, Vec3{0.0f, 0.0f, -0.40f}, seen));          // (far through the wheel)
            CHECK(!wheel_seen_point(Vec3{0, 0, -0.2f}, Vec3{0, 0, -0.5f}, seen));   // (the eyes behind its face)
            // a small move near the body sweeps the wheel: 4 cm across at 20 cm out moves 10 cm on the wheel
            Vec3 a1, a2;
            CHECK(wheel_seen_point(eye, eye + Vec3{0.0f, -0.05f, -0.20f}, a1) &&
                  wheel_seen_point(eye, eye + Vec3{0.04f, -0.05f, -0.20f}, a2) && near(a2.x - a1.x, 0.10f, 1e-3f));
        }
        // closer and sooner (2026-11-23, the owner: "bring the item wheel closer ... right now they need to reach to far
        // to get there, so make it not just closer but let the interaction happen sooner"): opened 0.35 m ahead (0.5
        // before), its size and its offsets with the distance (the same part of the view, nearer); a fingertip 5 cm out
        // from the eyes counts (8 cm before); the middle's no-item part 30 % of the icons' circle (45 %); an item's slice
        // past the gold ring too; a hand resting low still chooses nothing
        {
            CHECK(near(wheel_size_by_hand(0.5f), 0.42f, 1e-6f) && near(wheel_size_by_hand(0.35f), 0.42f * 0.7f, 1e-6f));
            CHECK(near(wheel_size_by_hand(0.1f), wheel_size_by_hand(kWheelHandMin), 1e-6f));  // (clamped)
            const Vec3 o5 = wheel_offset_by_hand(0.5f, 1.0f), o35 = wheel_offset_by_hand(0.35f, -1.0f);
            CHECK(near(o5, Vec3{0.06f, -0.14f, -0.5f}, 1e-6f) && near(o35, Vec3{-0.042f, -0.098f, -0.35f}, 1e-6f));
            CHECK(near(Config{}.itemWheelDistance, 0.35f, 1e-6f));
            const float s35 = wheel_size_by_hand(0.35f), m35 = s35 / float(kWheelPixels);
            auto at35 = [&](int i, int n, float share) {
                const WheelLayout l = wheel_layout(float(kWheelPixels), n);
                float x, y;
                ring_position(i, n, l.centres * share, x, y);
                return Vec3{x * m35, -y * m35, 0.0f};
            };
            const Vec3 eye = -wheel_offset_by_hand(0.35f, 0.0f);  // (the eyes, in the wheel's frame)
            for (int n : {5, 8, 16})
                for (int i = 0; i < n; ++i) {
                    const Vec3 target = at35(i, n, 1.0f);
                    Vec3 seen;
                    // 5 cm out along the line from the eyes
                    const Vec3 tip = eye + normalize(target - eye) * 0.05f;
                    CHECK(wheel_seen_point(eye, tip, seen) && wheel_hover(seen, s35, n, -1) == i);
                    // nearer the middle (35 % of the icons' circle) and past the gold ring (1.45 times it): that item
                    CHECK(wheel_hover(at35(i, n, 0.35f), s35, n, -1) == i);
                    CHECK(wheel_hover(at35(i, n, 1.45f), s35, n, -1) == i);
                    CHECK(wheel_hover(at35(i, n, 3.0f), s35, n, -1) == -1);  // (far off the picture: none)
                }
            // a hand resting low (40 cm under the eyes, 25 cm out): nothing
            Vec3 seen;
            CHECK(!wheel_seen_point(eye, eye + Vec3{0.0f, -0.40f, -0.25f}, seen) || wheel_hover(seen, s35, 8, -1) == -1);
            CHECK(wheel_hover(Vec3{0, 0, 0}, s35, 8, -1) == -1);  // (the middle: none)
            // saved settings at the old default take the new one; a distance chosen since stays
            Config old;
            old.itemWheelDistance = 0.5f;
            migrate_config(old, 31);
            CHECK(near(old.itemWheelDistance, 0.35f, 1e-6f));
            old.itemWheelDistance = 0.6f;
            migrate_config(old, 31);
            CHECK(near(old.itemWheelDistance, 0.6f, 1e-6f));
        }
        // a hand on the line between items 0 and 1 of 8: kept on the one it came from either way (no flicker); well past
        // the margin, the other one
        const int n = 8;
        const WheelLayout l = wheel_layout(float(kWheelPixels), n);
        auto angle = [&](float a) { return Vec3{l.centres * m * std::sin(a), l.centres * m * std::cos(a), 0}; };
        const float slice = 2.0f * kPi / float(n);
        CHECK(wheel_hover(angle(slice * 0.52f), size, n, -1) == 1);
        CHECK(wheel_hover(angle(slice * 0.52f), size, n, 0) == 0);
        CHECK(wheel_hover(angle(slice * 0.48f), size, n, 1) == 1);
        CHECK(wheel_hover(angle(slice * 0.75f), size, n, 0) == 1);
        CHECK(wheel_hover(angle(-slice * 0.3f), size, n, 0) == 0);  // wrapping past the top
        CHECK(wheel_hover(angle(-slice * 0.6f), size, n, -1) == n - 1);

        // the gesture by hand, opened by the trigger: nothing chosen at first; the hand onto an item chooses it; the
        // stick's left / right no longer change it (up / down still the page); let go over it: committed with it; let go
        // in the middle: cancelled, nothing equipped
        auto trig = [&](bool held, Vec3 p, bool tracked = true) {
            WheelInput t = input(side);
            t.grip = false, t.trigger = held, t.triggerHand = true, t.emptyHanded = true;
            t.pointing = true, t.pointerTracked = tracked, t.pointer = p, t.wheelSize = size;
            return t;
        };
        ItemWheel hw;
        hw.set_pages({n, 3});
        hw.update(trig(false, Vec3{}));
        CHECK(hw.update(trig(true, Vec3{})).opened && hw.pointing() && hw.index() == -1);
        CHECK(!hw.update(trig(true, at(3, n))).committed && hw.index() == 3);
        WheelInput t = trig(true, at(3, n));
        t.stickX = 0.9f;
        hw.update(t);
        CHECK(hw.index() == 3);  // the stick's left / right: nothing
        hw.update(trig(true, at(5, n)));
        CHECK(hw.index() == 5);
        e = hw.update(trig(false, at(5, n)));
        CHECK(e.committed && hw.index() == 5 && hw.phase() == WheelPhase::Cooldown);
        for (int i = 0; i < 30; ++i) hw.update(trig(false, Vec3{}));
        CHECK(hw.update(trig(true, Vec3{})).opened && hw.index() == -1);
        hw.update(trig(true, at(2, n)));
        hw.update(trig(true, Vec3{}));  // back to the middle: none chosen
        CHECK(hw.index() == -1);
        e = hw.update(trig(false, Vec3{}));
        CHECK(e.cancelled && !e.committed);
        // the page by the stick's up / down: nothing chosen on the new page until the hand is over an item there
        for (int i = 0; i < 30; ++i) hw.update(trig(false, Vec3{}));
        hw.update(trig(true, Vec3{}));
        hw.update(trig(true, at(1, n)));
        t = trig(true, Vec3{});
        t.stickY = -0.9f;
        hw.update(t);
        CHECK(hw.page() == 1 && hw.index() == -1);
        hw.update(trig(true, at(1, 3)));
        CHECK(hw.index() == 1);
        // the hand's tracking lost: nothing chosen (a let go then equips nothing)
        hw.update(trig(true, at(1, 3), false));
        CHECK(hw.index() == -1);
        CHECK(hw.update(trig(false, at(1, 3), false)).cancelled);

        // by hand, opened at the shoulder with the grip: let go of the grip over an item equips it (no forward pull);
        // let go at the shoulder (over no item): cancelled
        auto grip = [&](bool held, Vec3 hand, Vec3 p) {
            WheelInput g = input(hand);
            g.grip = held, g.pointing = true, g.pointerTracked = true, g.pointer = p, g.wheelSize = size;
            return g;
        };
        ItemWheel gw;
        gw.set_pages({n});
        for (int i = 0; i < 20; ++i) e = gw.update(grip(true, shoulder, Vec3{1, 1, 1}));
        CHECK(gw.open() && gw.pointing() && gw.index() == -1);
        for (int i = 0; i < 5; ++i) e = gw.update(grip(true, front, at(4, n)));
        CHECK(!e.committed && gw.phase() == WheelPhase::Selecting && gw.index() == 4);  // in front: not taken by itself
        e = gw.update(grip(false, front, at(4, n)));
        CHECK(e.committed && gw.index() == 4);
        for (int i = 0; i < 40; ++i) gw.update(grip(false, side, Vec3{1, 1, 1}));
        for (int i = 0; i < 20; ++i) gw.update(grip(true, shoulder, Vec3{1, 1, 1}));
        CHECK(gw.open());
        e = gw.update(grip(false, shoulder, Vec3{1, 1, 1}));
        CHECK(e.cancelled && !e.committed);
    }
    // the right shoulder for a left-handed player's off hand
    ItemWheel r;
    r.set_pages({3});
    run(r, ItemWheel::shoulder(1), 20, &e);
    CHECK(!e.opened);  // measured against the left shoulder: not there
    bool opened = false;
    for (int i = 0; i < 20; ++i) {
        WheelInput right = input(ItemWheel::shoulder(1));
        right.side = 1;
        opened |= r.update(right).opened;
    }
    CHECK(opened);
    // the grip: the hand over the shoulder alone opens nothing; let go at the shoulder it closes without a choice; let
    // go during the pull forward it still chooses
    {
        ItemWheel gw;
        gw.set_pages({4});
        bool openedNoGrip = false;
        for (int i = 0; i < 30; ++i) {
            WheelInput ng = input(shoulder);
            ng.grip = false;
            openedNoGrip |= gw.update(ng).opened;
        }
        CHECK(!openedNoGrip && gw.phase() == WheelPhase::Idle);
        run(gw, side, 5);
        run(gw, shoulder, 20, &e);
        CHECK(e.opened);
        WheelInput let = input(shoulder);
        let.grip = false;
        e = gw.update(let);
        CHECK(e.cancelled && !e.committed);
        run(gw, side, 40);
        run(gw, shoulder, 20, &e);
        CHECK(e.opened);
        WheelEvent pulled;
        for (Vec3 h : {Vec3{-0.3f, -0.4f, -0.1f}, front}) {
            WheelInput p = input(h);
            p.grip = false;  // let go as the arm pulls forward
            const WheelEvent pe = gw.update(p);
            pulled.committed |= pe.committed, pulled.cancelled |= pe.cancelled;
        }
        CHECK(pulled.committed && !pulled.cancelled);
    }
    // the forward pull takes the item out (presses its button), except what a press would use up or start
    CHECK(wheel_presses_button(0x20) && wheel_presses_button(0x27) && wheel_presses_button(0x31) &&
          wheel_presses_button(0x50) && wheel_presses_button(0x29) && wheel_presses_button(0x2F));
    CHECK(!wheel_presses_button(0x51) && !wheel_presses_button(0x57) && !wheel_presses_button(0x82) &&
          !wheel_presses_button(0x45) && !wheel_presses_button(0x98) && !wheel_presses_button(0x21));
    // the ring: the first item at the top, the next clockwise
    float x, y;
    ring_position(0, 4, 100, x, y);
    CHECK(std::fabs(x) < 1e-3f && std::fabs(y + 100) < 1e-3f);
    ring_position(1, 4, 100, x, y);
    CHECK(std::fabs(x - 100) < 1e-3f && std::fabs(y) < 1e-3f);
}

static void test_zoom_magnification() {
    // the telescope and the Picto Boxes: the game narrows the subject camera's field of view to 0.444 of the normal
    // on entry (dCamera_c::subjectCamera: m39C = fovy * 0.44444445), then the zoom (x1 to x9) narrows it further
    const float normal = 60.0f;
    const float entry = 2.0f * std::atan(std::tan(normal * 0.5f * kPi / 180.0f) * 0.44444445f) * 180.0f / kPi;
    CHECK(near(zoom_magnification(normal, normal), 1.0f));
    CHECK(near(zoom_magnification(normal, entry), 2.25f, 1e-3f));  // 1 / 0.444: the Picto Box's x1, true scale in its window
    CHECK(zoom_magnification(normal, 10.0f) > zoom_magnification(normal, 20.0f));  // narrower: more
    CHECK(near(zoom_magnification(normal, 0.5f), 1.0f));   // out of range: none
    CHECK(near(zoom_magnification(normal, 90.0f), 1.0f));  // wider than normal: never below 1
    CHECK(near(zoom_magnification(normal, 1.1f), 16.0f));  // capped
    CHECK(near(zoom_magnification(0.0f, 30.0f), 1.0f));    // no normal yet: none
}

static void test_pointing_aim() {
    // dCamera_c::CalcSubjectAngle's conventions, measured on the hookshot: the yaw is the view's heading (0 along +Z),
    // the pitch the negative of its elevation (its -12743 looked up 70 degrees)
    int16_t pitch = 1, yaw = 1;
    CHECK(pointing_aim({0, 0, 1}, 12743, pitch, yaw));
    CHECK(yaw == 0 && pitch == 0);
    CHECK(pointing_aim({1, 0, 0}, 12743, pitch, yaw));
    CHECK(yaw == 0x4000 && pitch == 0);
    CHECK(pointing_aim({0, 0, -1}, 12743, pitch, yaw));
    CHECK(yaw == int16_t(0x8000) || yaw == 0x7FFF);
    CHECK(pointing_aim({0, 1, 1}, 12743, pitch, yaw));  // up 45 degrees
    CHECK(pitch == -0x2000 && yaw == 0);
    CHECK(pointing_aim({0, -1, 1}, 12743, pitch, yaw));  // down 45 degrees
    CHECK(pitch == 0x2000);
    CHECK(pointing_aim({0, 1, 0.01f}, 12743, pitch, yaw));  // straight up: held at the game's limit
    CHECK(pitch == -12743);
    CHECK(!pointing_aim({0, 0, 0}, 12743, pitch, yaw));
    CHECK(!pointing_aim({NAN, 0, 1}, 12743, pitch, yaw));
}

static void test_laser() {
    Pose p;
    float len = 0, size = 0;
    // a beam 2 m ahead (-Z) of a hand, the eye above and behind it
    const Vec3 from{0, 1.2f, -0.3f}, to{0, 1.2f, -2.3f}, eye{0, 1.6f, 0};
    CHECK(laser_beam_pose(from, to, eye, p, len));
    CHECK(near(len, 2.0f, 1e-4f));
    CHECK(near(p.position, {0, 1.2f, -1.3f}));
    CHECK(near(rotate(p.orientation, {0, 1, 0}), {0, 0, -1}));          // +Y along the beam
    const Vec3 face = rotate(p.orientation, {0, 0, 1});                 // +Z towards the eye, square to the beam
    CHECK(near(dot(face, {0, 0, -1}), 0.0f, 1e-4f) && face.y > 0.99f);
    CHECK(!laser_beam_pose(from, from, eye, p, len));                   // no length
    CHECK(!laser_beam_pose(from, {NAN, 0, 0}, eye, p, len));
    CHECK(laser_beam_pose({0, 0, 0}, {0, 0, -1}, {0, 0, 1}, p, len));   // looking along it: still a quad
    CHECK(near(rotate(p.orientation, {0, 1, 0}), {0, 0, -1}));
    // the dot faces the eye and grows with the distance
    CHECK(laser_dot_pose({0, 1.6f, -4}, eye, p, size));
    CHECK(near(rotate(p.orientation, {0, 0, 1}), {0, 0, 1}));
    CHECK(near(size, 4 * kLaserDotPerMetre, 1e-5f));
    float nearSize = 0;
    CHECK(laser_dot_pose({0, 1.6f, -1}, eye, p, nearSize) && nearSize < size);
    CHECK(laser_dot_pose({0, 5.6f, 0}, eye, p, size));                  // straight above: still a pose
    CHECK(!laser_dot_pose(eye, eye, p, size));
}

// the sailing views (vr_sail_view.h, docs/VR_SAILING_VIEWS.md): the mode cycle, when the boat's views may be chosen, the
// anchors on the boat, and the head-tracked view from them (HeadController::boat_view_pose)
static void test_sailing_views() {
    // 0. a Baba Bud (vr_bud_view.h): from first person, third person in the bud and its launch; first person again on
    // the Deku Leaf's glide or a landing; nothing from third person or outside normal play; a click hands it back
    {
        BudView b;
        CHECK(b.step(0x4, true, true) == BudSwitch::None);                 // (standing: nothing)
        CHECK(b.step(kProcVomitReady, true, false) == BudSwitch::None);    // (not normal play: no switch)
        CHECK(b.step(kProcVomitReady, true, true) == BudSwitch::ToThird);  // stepping in: third person
        CHECK(b.step(kProcVomitWait, false, true) == BudSwitch::None);     // inside
        CHECK(b.step(kProcVomitJump, false, true) == BudSwitch::None);     // shot out
        CHECK(b.step(kProcFall, false, true) == BudSwitch::None);          // falling from it
        CHECK(b.step(kProcVomitJump, false, false) == BudSwitch::None);    // (an event meanwhile: it waits)
        CHECK(b.step(0x93, false, true) == BudSwitch::ToFirst);            // the leaf's glide: first person
        CHECK(!b.active && b.step(0x93, true, true) == BudSwitch::None);
        BudView land;
        land.step(kProcVomitWait, true, true);
        CHECK(land.step(kProcVomitLand, false, true) == BudSwitch::ToFirst);  // landing from it
        BudView third;
        CHECK(third.step(kProcVomitReady, false, true) == BudSwitch::None);   // (third person already: nothing)
        BudView clicked;
        clicked.step(kProcVomitWait, true, true);
        clicked.cancel();                                                      // (the player clicked the stick)
        CHECK(clicked.step(0x25, false, true) == BudSwitch::None);
    }
    // 1. normal play: first and third person only
    {
        ViewCycle v;
        CHECK(v.mode == ViewMode::FirstPerson && !v.third_person());
        CHECK(v.click(false) == ViewMode::ThirdPerson && v.third_person());
        CHECK(v.click(false) == ViewMode::FirstPerson);
        for (int i = 0; i < 9; ++i) CHECK(!boat_view_mode(v.click(false)));
    }
    // 2. sailing: third person, the neck view (when it is on), the Free Roam Camera, wrapping round; 10. one click,
    // one mode (no skipping, nothing stale)
    {
        ViewCycle v;
        const ViewMode all[] = {ViewMode::ThirdPerson, ViewMode::Neck, ViewMode::FreeRoam, ViewMode::FirstPerson};
        const ViewMode noNeck[] = {ViewMode::ThirdPerson, ViewMode::FreeRoam, ViewMode::FirstPerson};
        static_assert(kFreeRoamView, "the Free Roam Camera is offered while sailing");
        // (a click in the neck view after sailing ended: third person first, then first person)
        ViewCycle n{ViewMode::Neck};
        CHECK(n.click(false) == ViewMode::FirstPerson);
        for (int lap = 0; lap < 3; ++lap) {
            if (kNeckView)
                for (ViewMode m : all) CHECK(v.click(true) == m);
            else
                for (ViewMode m : noNeck) CHECK(v.click(true) == m);
        }
        CHECK(!v.update(true) && v.mode == ViewMode::FirstPerson);
        for (ViewMode m : {ViewMode::FreeRoam, ViewMode::Neck}) CHECK(boat_view_mode(m));
        for (ViewMode m : {ViewMode::FirstPerson, ViewMode::ThirdPerson}) CHECK(!boat_view_mode(m));
    }
    // 3. leaving the boat (or sailing ending any other way) in one of its views: third person at once, then the
    // normal two again; first and third person are never changed by it
    for (ViewMode start : {ViewMode::FreeRoam, ViewMode::Neck}) {
        ViewCycle v{start};
        CHECK(v.update(false) && v.mode == ViewMode::ThirdPerson && v.third_person());
        CHECK(!v.update(false));
        CHECK(v.click(false) == ViewMode::FirstPerson);
        ViewCycle w{start};
        CHECK(w.click(false) == ViewMode::FirstPerson);  // a click after sailing ended starts from third person
    }
    for (ViewMode start : {ViewMode::FirstPerson, ViewMode::ThirdPerson}) {
        ViewCycle v{start};
        CHECK(!v.update(false) && !v.update(true) && v.mode == start);
    }
    // 4.-6. the conditions: all of them, or not sailing
    SailState ok;
    ok.ship = ok.riding = ok.greatSea = ok.playCamera = true;
    ok.shipMode = 1;
    CHECK(sailing_eligible(ok) && !std::strcmp(sail_blocker(ok), "sailing"));
    // sailing, and the boat's tools at sea: the cannon (9), the salvage arm (10) and its lift (11) keep the boat's views
    // (they had ended them, 2026-11-06)
    for (uint8_t m : {0, 1, 2, 9, 10, 11}) {
        SailState s = ok;
        s.shipMode = m;
        CHECK(sailing_eligible(s));
        ViewCycle v{ViewMode::FreeRoam};
        CHECK(!v.update(sailing_eligible(s)) && v.mode == ViewMode::FreeRoam);
        ViewCycle w{ViewMode::ThirdPerson};
        CHECK(w.click(sailing_eligible(s)) == ViewMode::Neck);
    }
    // getting on and off, events, talking, a tornado, warps, a whirlpool, being thrown
    for (uint8_t m : {3, 4, 5, 6, 7, 8, 12, 13, 14, 15, 16, 0xFF}) {
        SailState s = ok;
        s.shipMode = m;
        CHECK(!sailing_eligible(s));
    }
    // Link in a God Hand (his jump off the boat: its getting-off modes, then on again as he lands, or thrown): the
    // Free Roam Camera stays (the headset, 2026-11-22: each grab of him had ended it); events, talks, tornados, warps,
    // a whirlpool still end it
    for (uint8_t m : {0, 1, 2, 3, 4, 5, 6, 9, 10, 11, 16}) {
        SailState s = ok;
        s.godHandLink = true;
        s.shipMode = m;
        CHECK(sailing_eligible(s));
        ViewCycle v{ViewMode::FreeRoam};
        CHECK(!v.update(sailing_eligible(s)) && v.mode == ViewMode::FreeRoam);
    }
    for (uint8_t m : {7, 8, 12, 13, 14, 15, 0xFF}) {
        SailState s = ok;
        s.godHandLink = true;
        s.shipMode = m;
        CHECK(!sailing_eligible(s));
    }
    {
        SailState s = ok;
        s.playCamera = false;  // 4. a cutscene, an event, a talk
        CHECK(!sailing_eligible(s));
        ViewCycle v{ViewMode::FreeRoam};
        CHECK(v.update(sailing_eligible(s)) && v.mode == ViewMode::ThirdPerson);
        // conducting on the boat (2026-11-29): its event and its song list (a menu) keep the boat's view, and offer none
        s = ok;
        s.conducting = true;
        s.playCamera = false;
        s.menu = true;
        for (ViewMode m : {ViewMode::Neck, ViewMode::FreeRoam}) {
            ViewCycle k{m};
            CHECK(!k.update(boat_view_kept(s), s.riding) && k.mode == m);
        }
        ViewCycle third{ViewMode::ThirdPerson}, first{ViewMode::FirstPerson};
        CHECK(!third.update(boat_view_kept(s), s.riding) && third.mode == ViewMode::ThirdPerson);
        CHECK(!first.update(boat_view_kept(s), s.riding) && first.mode == ViewMode::FirstPerson);
        CHECK(!sailing_eligible(s) && !boat_controls(s) && !boat_hop(s));
        s.conducting = false;
        CHECK(!boat_view_kept(s));
        s.conducting = true;
        s.shipMode = 13;  // (a warp)
        CHECK(!boat_view_kept(s));
        s = ok;
        s.menu = true;  // 5. a menu
        CHECK(!sailing_eligible(s) && !std::strcmp(sail_blocker(s), "a menu"));
        ViewCycle w{ViewMode::Neck};
        CHECK(w.update(sailing_eligible(s)) && w.mode == ViewMode::ThirdPerson);
        // (2026-11-12) the menu closed, still on the boat: the boat's view taken back (Neck and Free Roam alike)
        for (ViewMode m : {ViewMode::Neck, ViewMode::FreeRoam}) {
            ViewCycle r{m};
            CHECK(r.update(sailing_eligible(s), s.riding) && r.mode == ViewMode::ThirdPerson && r.resume_pending());
            CHECK(!r.resume(false, true) && r.mode == ViewMode::ThirdPerson && r.resume_pending());  // menu still open
            CHECK(r.resume(true, true) && r.mode == m && !r.resume_pending());                     // sailing again
        }
        {
            ViewCycle r{ViewMode::Neck};
            r.update(false, true);
            CHECK(!r.resume(false, false) && !r.resume_pending());  // off the boat meanwhile: forgotten
            ViewCycle c{ViewMode::Neck};
            c.update(false, true);
            c.click(false);  // the player switched view meanwhile: theirs
            CHECK(!c.resume_pending() && !c.resume(true, true));
            ViewCycle g{ViewMode::FreeRoam};
            g.update(false, false);  // sailing ended off the boat: nothing to take back
            CHECK(!g.resume_pending());
        }
        s = ok;
        s.zoomView = true;
        CHECK(!sailing_eligible(s));
        s = ok;
        s.riding = false;  // 6. not on the boat yet (or any more)
        CHECK(!sailing_eligible(s));
        s = ok;
        s.greatSea = false;  // not the open world
        CHECK(!sailing_eligible(s));
        // the stages with the boat's views: the Great Sea and the Tower of the Gods (asked for, 2026-11-20); not others
        CHECK(boat_view_stage("sea") && boat_view_stage("Siren"));
        CHECK(!boat_view_stage("M_NewD2") && !boat_view_stage("sea_T") && !boat_view_stage("") && !boat_view_stage(nullptr));
        s = ok;
        s.ship = false;
        CHECK(!sailing_eligible(s));
        // getting on: third person clicked while boarding offers no boat view
        s = ok;
        s.shipMode = 3;
        ViewCycle b{ViewMode::ThirdPerson};
        CHECK(b.click(sailing_eligible(s)) == ViewMode::FirstPerson);
    }
    // the boat's controls (A also the hop, the left grip makes the left stick the D-pad): on the boat in normal play, in
    // every view and with its tools out; never off the boat, in a menu, an event or the telescope
    {
        CHECK(boat_controls(ok));
        for (uint8_t m : {0, 1, 2, 3, 6, 9, 10, 11}) {  // (getting on or off too: Link rides it)
            SailState s = ok;
            s.shipMode = m;
            CHECK(boat_controls(s));
        }
        SailState s = ok;
        s.greatSea = false;  // a boat elsewhere is still the boat
        CHECK(boat_controls(s));
        s = ok;
        s.riding = false;
        CHECK(!boat_controls(s));
        s = ok;
        s.ship = false;
        CHECK(!boat_controls(s));
        s = ok;
        s.menu = true;
        CHECK(!boat_controls(s));
        s = ok;
        s.playCamera = false;
        CHECK(!boat_controls(s));
        s = ok;
        s.zoomView = true;
        CHECK(!boat_controls(s));
        CHECK(!boat_controls(SailState{}));
        // A's hop only while sailing: at the tiller, steering, paddling; not the cannon, the salvage arm, getting on or off
        for (uint8_t m : {0, 1, 2}) {
            SailState h = ok;
            h.shipMode = m;
            CHECK(boat_hop(h));
        }
        for (uint8_t m : {3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 16, 0xFF}) {
            SailState h = ok;
            h.shipMode = m;
            CHECK(!boat_hop(h));
        }
        {
            SailState h = ok;
            h.riding = false;
            CHECK(!boat_hop(h));
            h = ok;
            h.menu = true;
            CHECK(!boat_hop(h));
        }
        // a weapon out in a boat view: first person (the boomerang 0x8B, the hookshot 0x8C, the bow 0x8D); the telescope,
        // the cannon, the salvage arm and sailing itself keep the view; first and third person never change
        for (uint32_t p : {0x8Bu, 0x8Cu, 0x8Du}) {
            CHECK(boat_weapon_proc(p));
            CHECK(boat_view_to_first_person(ViewMode::Neck, p) && boat_view_to_first_person(ViewMode::FreeRoam, p));
            CHECK(!boat_view_to_first_person(ViewMode::FirstPerson, p) && !boat_view_to_first_person(ViewMode::ThirdPerson, p));
        }
        for (uint32_t p : {0x86u, 0x88u, 0x89u, 0x8Au, 0x8Eu, 0x8Fu, 0x90u, 0x7Du})
            CHECK(!boat_weapon_proc(p) && !boat_view_to_first_person(ViewMode::FreeRoam, p) &&
                  !boat_view_to_first_person(ViewMode::Neck, p));
        // the item wheel: first person and the Red Lion's view, not third person or Free Roam
        CHECK(wheel_view(ViewMode::FirstPerson) && wheel_view(ViewMode::Neck));
        CHECK(!wheel_view(ViewMode::ThirdPerson) && !wheel_view(ViewMode::FreeRoam));
        // the triggers fire the bow in third person only, in play, with the bow out (with its arrows: 0x27, 0x35, 0x36)
        for (uint16_t bow : {uint16_t(0x27), uint16_t(0x35), uint16_t(0x36)}) {
            CHECK(triggers_fire_bow(true, true, bow));
            CHECK(!triggers_fire_bow(false, true, bow) && !triggers_fire_bow(true, false, bow));
        }
        CHECK(!triggers_fire_bow(true, true, kItemHookshot) && !triggers_fire_bow(true, true, kItemBoomerang) &&
              !triggers_fire_bow(true, true, 0x100));
        // the bow's string by its shape: the two joints at one place, not the limb nearest the hand
        {
            Vec3 p[12];
            for (int j = 0; j < 12; ++j) p[j] = {float(j) * 10.0f, float(j % 3) * 7.0f, 0};
            p[6] = p[11] = {50, 0, -30};  // (the string's middle, both halves)
            const Vec3 hand{20, 10, 0};   // nearer the limbs (joints 1 to 3) than the string
            int a = -1, b = -1;
            CHECK(bow_string_pair(p, 12, hand, a, b) && ((a == 11 && b == 6) || (a == 6 && b == 11)));
            p[11] = {200, 0, 0};          // no pair: none found (the nearest joint's search is the fallback)
            CHECK(!bow_string_pair(p, 12, hand, a, b) && a < 0);
            p[0] = p[1] = {0, 0, 0};      // (the root never counts)
            p[0] = p[1];
            CHECK(!bow_string_pair(p, 12, hand, a, b));
        }
        // the item an aiming procedure aims (its hand and laser): the boomerang's and hookshot's whatever is equipped
        CHECK(aimed_item(0x8B, 0x100) == kItemBoomerang && aimed_item(0x8B, kItemBoomerang) == kItemBoomerang);
        CHECK(aimed_item(0x80, 0x100) == kItemBoomerang && aimed_item(0x81, 0) == kItemBoomerang);
        CHECK(aimed_item(0x8C, 0x100) == kItemHookshot && aimed_item(0x83, 0x100) == kItemHookshot);
        CHECK(aimed_item(0x8D, 0x36) == 0x36 && aimed_item(0x88, 0x100) == 0x100);
        CHECK(fixed_item_side(aimed_item(0x8B, 0x100)) == 0);  // (the left hand, as the boomerang's own)
        // the boat's boomerang: flying (no laser), and taken out again once caught, not when put away unthrown
        CHECK(boat_boomerang_flying(0x8B, 0x100) && !boat_boomerang_flying(0x8B, kItemBoomerang) &&
              !boat_boomerang_flying(0x89, 0x100));
        {
            BoatBoomerangCatch k;
            CHECK(!k.step(0x8B, kItemBoomerang));  // held, aimed
            CHECK(!k.step(0x8B, 0x100));           // thrown: flying
            CHECK(!k.step(0x8B, 0x100));
            CHECK(k.step(0x89, 0x100));            // caught: put away by the game, taken out again
            CHECK(!k.step(0x89, 0x100));           // once
            CHECK(!k.step(0x8B, kItemBoomerang));  // taken out again
            CHECK(!k.step(0x89, 0x100));           // put away unthrown (A or B): not again
            CHECK(!k.step(0x8B, 0x100));
            CHECK(k.step(0x88, 0x100));            // (steering after the catch counts too)
            BoatBoomerangCatch m;
            CHECK(!m.step(0x8B, 0x100) && !m.step(0x90, 0x100));  // getting off meanwhile: nothing
        }
        // the bow's first-person aim on land (0x94) and on the boat (0x8D) alike; Link's boat procedures (0x86 to 0x91)
        CHECK(bow_aim_proc(0x94) && bow_aim_proc(0x8D));
        for (uint32_t p : {0x8Bu, 0x8Cu, 0x95u, 0x83u, 0x80u, 0x88u, 0u})
            CHECK(!bow_aim_proc(p));
        for (uint32_t p = 0x86; p <= 0x91; ++p) CHECK(ship_ride_proc(p));
        for (uint32_t p : {0x85u, 0x92u, 0x94u, 4u, 0x80u, 0x83u}) CHECK(!ship_ride_proc(p));
        // the left grip's D-pad: on the boat in any view, or third person in normal play; never first person off it
        CHECK(left_grip_dpad(true, false, false) && left_grip_dpad(true, true, true));
        CHECK(left_grip_dpad(false, true, true));
        CHECK(!left_grip_dpad(false, true, false));   // (third person in an event, a menu, conducting)
        CHECK(!left_grip_dpad(false, false, true) && !left_grip_dpad(false, false, false));  // (first person)
        // which grip: the right, on the boat and in third person on foot; the left grip guards on foot only
        CHECK(dpad_grip_side(true) == 1 && dpad_grip_side(false) == 1);
        CHECK(left_grip_guards(false, true, true) && !left_grip_guards(true, true, true));
        CHECK(!left_grip_guards(false, true, false) && !left_grip_guards(false, false, true));
        // the stick as the D-pad: its strongest direction past half a push
        CHECK(boat_dpad(0, 1) == BoatDpad::Up && boat_dpad(0, -1) == BoatDpad::Down);
        CHECK(boat_dpad(-1, 0) == BoatDpad::Left && boat_dpad(1, 0) == BoatDpad::Right);
        CHECK(boat_dpad(0.6f, 0.3f) == BoatDpad::Right && boat_dpad(-0.3f, -0.6f) == BoatDpad::Down);
        CHECK(boat_dpad(0.5f, 0.5f) == BoatDpad::Up);  // (a tie: up or down)
        CHECK(boat_dpad(0.3f, 0.3f) == BoatDpad::None && boat_dpad(0, 0) == BoatDpad::None);
        CHECK(boat_dpad(0, 0.49f) == BoatDpad::None && boat_dpad(0, 0.5f) == BoatDpad::Up);
        CHECK(boat_dpad(std::nanf(""), 1) == BoatDpad::None && boat_dpad(1, INFINITY) == BoatDpad::None);
        // the Free Roam Camera: Link not drawn there in play; the label not shown
        CHECK(free_roam_hides_link(ViewMode::FreeRoam, true) == kFreeRoamHidesLink);  // (Link shown there since 2026-11-22)
        CHECK(!free_roam_hides_link(ViewMode::FreeRoam, false));  // (an event, a talk: the game's camera, Link seen)
        for (ViewMode m : {ViewMode::FirstPerson, ViewMode::ThirdPerson, ViewMode::Neck})
            CHECK(!free_roam_hides_link(m, true));
        static_assert(!kFreeRoamLabel, "the Free Roam label is not shown (2026-11-06)");
    }
    // the boat's frame: the same rotation as its model's base matrix (Y, then X, then Z), headings as Link's
    {
        const Quat q = boat_rotation(0, kPi / 2, 0);
        CHECK(near(rotate(q, {0, 0, 1}), heading_dir(kPi / 2), 1e-5f));
        const Quat pitch = boat_rotation(0.2f, 0, 0);  // +x: the bow down (the right-handed rotation about +x)
        CHECK(rotate(pitch, {0, 0, 1}).y < 0);
        // yaw outermost: a pitched, rolled, turned boat's bow still points along its heading on the floor
        const Vec3 bow = rotate(boat_rotation(0.2f, 1.0f, 0.1f), {0, 0, 1});
        CHECK(near(game_heading(bow), 1.0f, 1e-4f));
    }
    // 7. the anchors follow the boat: translation, turning, pitching; blended between steps as its model
    {
        BoatFrames f;
        CHECK(!f.valid);
        f.sample(0x100, 10, {{1000, 0, 2000}, 0, 0, 0});
        const Vec3 local{30, 100, 50};
        CHECK(near(f.to_world(local, 0.5f), Vec3{1030, 100, 2050}, 1e-3f));
        f.sample(0x100, 11, {{1100, 0, 2000}, 0, int16_t(0x4000), 0});  // moved 100 along x, turned a quarter
        CHECK(near(f.position(0.5f), Vec3{1050, 0, 2000}, 1e-3f));
        CHECK(near(f.heading(0.5f), kPi / 4, 1e-4f));
        CHECK(near(f.heading(1.0f), kPi / 2, 1e-4f));
        // turned a quarter: the boat's +z (the bow) is the world's +x, its +x (left) the world's -z
        CHECK(near(f.to_world({0, 0, 50}, 1.0f), Vec3{1150, 0, 2000}, 1e-2f));
        CHECK(near(f.to_world({30, 0, 0}, 1.0f), Vec3{1100, 0, 1970}, 1e-2f));
        f.sample(0x100, 11, {{1120, 0, 2000}, 0, int16_t(0x4000), 0});  // the same step again: only the latest
        CHECK(near(f.prev.pos, Vec3{1000, 0, 2000}) && near(f.cur.pos, Vec3{1120, 0, 2000}));
        // pitched: a point up the mast leans with the boat
        f.sample(0x100, 12, {{0, 0, 0}, int16_t(0x0800), 0, 0});
        f.sample(0x100, 13, {{0, 0, 0}, int16_t(0x0800), 0, 0});
        CHECK(f.to_world({0, 100, 0}, 1.0f).z > 1.0f);  // the bow down: the top leans towards the bow
        // headings across the wrap blend the short way
        f.sample(0x100, 14, {{0, 0, 0}, 0, int16_t(0x7F00), 0});
        f.sample(0x100, 15, {{0, 0, 0}, 0, int16_t(-0x7F00), 0});
        CHECK(std::fabs(std::fabs(f.heading(0.5f)) - kPi) < 1e-3f);
        // 11. another boat (a new scene, the old one gone): no blend from the old one
        f.sample(0x200, 16, {{5000, 0, 0}, 0, 0, 0});
        CHECK(f.ship == 0x200 && near(f.position(0.5f), Vec3{5000, 0, 0}));
        f.reset();
        CHECK(!f.valid && f.ship == 0);
    }
    // the geometry: believed only when it is a boat; kept once it holds still; anchors placed from it
    {
        BoatGeometry g;
        CHECK(plausible_boat(g));
        BoatGeometry bad = g;
        bad.head.z = g.mast.z;  // the head not ahead of the mast
        CHECK(!plausible_boat(bad));
        bad = g;
        bad.mast.x = NAN;
        CHECK(!plausible_boat(bad));
        BoatMeasure m;
        CHECK(!m.geometry().measured);
        const BoatGeometry real{{0, 25, 40}, {0, 230, 210}, {0, 15, -110}, false};
        for (int i = 0; i < kBoatSettleSteps - 1; ++i) CHECK(!m.add(0x100, real));
        CHECK(m.add(0x100, real) && m.geometry().measured && near(m.geometry().head, real.head));
        CHECK(!m.add(0x100, real));  // kept once
        // moving geometry (the mast being raised) is not kept
        BoatMeasure moving;
        for (int i = 0; i < 3 * kBoatSettleSteps; ++i) {
            BoatGeometry r = real;
            r.mast.y += float(i);
            CHECK(!moving.add(0x100, r));
        }
        // 11. another boat: measured again
        CHECK(!m.add(0x200, real) && !m.geometry().measured);
        // the neck view's anchor: ahead of the head (in front of the horns) and above it, facing the bow
        const SailAnchor neck = sail_anchor(ViewMode::Neck, real);
        CHECK(neck.local.z >= real.head.z && neck.local.y > real.head.y && near(neck.yaw, 0));
        CHECK(length(neck.local - real.head) > 40);  // clear of the head
        for (ViewMode mo : {ViewMode::FirstPerson, ViewMode::ThirdPerson, ViewMode::FreeRoam})
            CHECK(near(sail_anchor(mo, real).local, Vec3{}));
        // 12. the Free Roam Camera: it begins above and behind the boat's middle, facing the bow
        const FreeRoamOffsets& o = kFreeRoam;
        const Vec3 focus = free_roam_focus(real);
        FreeRoamCamera f;
        const float start = f.distance;
        CHECK(near(start, std::sqrt(o.back * o.back + o.up * o.up)) && f.slideX == 0 && f.slideZ == 0);
        CHECK(near(f.local(real), focus + Vec3{0, o.up, -o.back}, 1e-2f));
        CHECK(f.local(real).z < real.seat.z && f.local(real).y > real.head.y);  // behind Link, above the figurehead
        // the left trigger zooms in (towards the boat's middle, along the same line), the right one out; the harder,
        // the faster; a resting trigger and both at once do nothing
        f.update(1.0f, 0.0f, 0, 0, 0.1f);
        CHECK(near(f.distance, start - o.zoomPerSecond * 0.1f, 1e-2f));
        const Vec3 along = normalize(f.local(real) - focus);
        CHECK(near(along, normalize(Vec3{0, o.up, -o.back}), 1e-4f));
        f.reset();
        f.update(0.0f, 1.0f, 0, 0, 0.1f);
        CHECK(near(f.distance, start + o.zoomPerSecond * 0.1f, 1e-2f));
        f.reset();
        f.update(0.55f, 0.0f, 0, 0, 0.1f);
        CHECK(f.distance < start && f.distance > start - o.zoomPerSecond * 0.1f);
        f.reset();
        f.update(o.triggerDeadZone * 0.5f, 0.0f, 0, 0, 0.1f);
        CHECK(near(f.distance, start));
        f.update(1.0f, 1.0f, 0, 0, 0.1f);
        CHECK(near(f.distance, start));
        // the zoom's ends: never into the boat, never out of sight
        for (int i = 0; i < 200; ++i) f.update(1.0f, 0.0f, 0, 0, 0.1f);
        CHECK(near(f.distance, o.minDistance) && length(f.local(real) - focus) >= o.minDistance - 1e-2f);
        for (int i = 0; i < 200; ++i) f.update(0.0f, 1.0f, 0, 0, 0.1f);
        CHECK(near(f.distance, o.maxDistance));
        // the right stick slides it to the view's right (the boat's -X), and up on it forward along the boat (+Z, past
        // Link), down back; its height and the zoom unchanged; limited
        f.reset();
        f.update(0, 0, 1.0f, 0.0f, 0.1f);
        CHECK(near(f.local(real) - (focus + Vec3{0, o.up, -o.back}), Vec3{-o.slidePerSecond * 0.1f, 0, 0}, 1e-2f));
        f.update(0, 0, 0.0f, 1.0f, 0.1f);
        CHECK(near(f.slideZ, o.slidePerSecond * 0.1f) && near(f.distance, start));
        CHECK(near(f.local(real), focus + Vec3{-o.slidePerSecond * 0.1f, o.up, -o.back + o.slidePerSecond * 0.1f}, 1e-2f));
        {
            FreeRoamCamera past;  // pushed up long enough: ahead of Link's seat, at the same height
            for (int i = 0; i < 20; ++i) past.update(0, 0, 0.0f, 1.0f, 0.1f);
            CHECK(past.local(real).z > real.seat.z && near(past.local(real).y, FreeRoamCamera{}.local(real).y));
            FreeRoamCamera back;  // down: further behind
            back.update(0, 0, 0.0f, -1.0f, 0.1f);
            CHECK(back.local(real).z < FreeRoamCamera{}.local(real).z);
        }
        f.update(0, 0, -1.0f, -1.0f, 0.2f);
        CHECK(near(f.slideX, -o.slidePerSecond * 0.1f) && near(f.slideZ, -o.slidePerSecond * 0.1f));
        for (int i = 0; i < 200; ++i) f.update(0, 0, 1.0f, 1.0f, 0.1f);
        CHECK(near(f.slideX, o.slideLimit) && near(f.slideZ, o.slideLimit));
        // nothing for no time, a bad time or bad input
        const FreeRoamCamera was = f;
        f.update(1.0f, 0.0f, 1.0f, 1.0f, 0.0f);
        f.update(1.0f, 0.0f, 1.0f, 1.0f, std::nanf(""));
        f.update(std::nanf(""), std::nanf(""), std::nanf(""), std::nanf(""), 0.1f);
        CHECK(near(f.distance, was.distance) && near(f.slideX, was.slideX) && near(f.slideZ, was.slideZ));
        // leaving it and coming back: it starts again from its first place
        f.reset();
        CHECK(near(f.distance, start) && f.slideX == 0 && f.slideZ == 0);
        // it follows the boat's position and turn but not its pitch or roll (the horizon level, no bobbing)
        BoatFrames bf;
        bf.sample(0x100, 1, {{1000, 50, -300}, int16_t(0x0800), int16_t(0x4000), int16_t(-0x0600)});
        const Vec3 local = f.local(real);
        const Vec3 w = boat_level_to_world(bf, local, 1.0f);
        const float yaw = s16_to_radians(int16_t(0x4000));
        CHECK(near(w, Vec3{1000, 50, -300} + rotate(yaw_quat(yaw), local), 1e-2f));
        CHECK(near(w.y, 50 + local.y, 1e-2f));  // pitched and rolled, the camera's height is the level one
        BoatFrame flat = bf.cur;
        flat.ax = flat.az = 0;
        BoatFrames level;
        level.sample(0x100, 1, flat);
        CHECK(near(boat_level_to_world(level, local, 1.0f), w, 1e-2f));
    }
    // 8. the head on the boat: 6DoF, untouched; the head controller's own mapping (first person) not changed
    {
        HeadController h;
        const Pose start{yaw_quat(0.4f), {0.1f, 1.5f, -0.2f}};
        h.recenter(start, 0.3f, 0x1234);
        const WorldMapping before = h.mapping();
        h.begin_boat_view(start, int(ViewMode::Neck));
        CHECK(h.boat_view() == int(ViewMode::Neck) && !h.game_camera());
        const Vec3 anchor{5000, 300, -2000};
        const float heading = 1.2f;
        const float scale = 100.0f;
        // at the start: at the anchor, looking along the heading
        Pose p = h.boat_view_pose(start, anchor, heading, 1.0f, scale);
        CHECK(near(p.position, anchor, 1e-2f));
        CHECK(near(game_heading(rotate(p.orientation, {0, 0, -1})), heading, 1e-4f));
        // leaning forward, sideways, up and down: by the world scale
        const Vec3 leanBy{0.2f, -0.1f, 0.05f};
        const Pose lean{start.orientation, start.position + leanBy};
        p = h.boat_view_pose(lean, anchor, heading, 1.0f, scale);
        CHECK(near(length(p.position - anchor), length(leanBy) * scale, 1e-2f));
        CHECK(near(p.position.y - anchor.y, -10.0f, 1e-2f));
        // looking round and up: the head's own rotation relative to its start, exactly
        const Quat turned = normalize(yaw_quat(0.4f + 0.7f) * axis_angle({1, 0, 0}, 0.3f));
        const Pose looked = h.boat_view_pose({turned, start.position}, anchor, heading, 1.0f, scale);
        const Quat rel = normalize(conjugate(h.boat_view_pose(start, anchor, heading, 1.0f, scale).orientation) *
                                   looked.orientation);
        const Quat want = normalize(conjugate(start.orientation) * turned);
        CHECK(std::fabs(rel.x * want.x + rel.y * want.y + rel.z * want.z + rel.w * want.w) > 0.99999f);
        // the boat turning turns the view by as much, about the anchor; its position follows the anchor
        const Pose q1 = h.boat_view_pose(lean, anchor, heading + 0.5f, 1.0f, scale);
        CHECK(near(game_heading(rotate(q1.orientation, {0, 0, -1})), heading + 0.5f, 1e-4f));
        CHECK(near(length(q1.position - anchor), length(leanBy) * scale, 1e-2f));
        const Pose q2 = h.boat_view_pose(lean, anchor + Vec3{100, 0, 0}, heading, 1.0f, scale);
        CHECK(near(q2.position - p.position, Vec3{100, 0, 0}, 1e-2f));
        // the right stick's turn (the neck view, as in first person): the view turns by as much about the anchor, the
        // head still at it; turning back undoes it; the first-person mapping is not turned
        {
            HeadController n = h;
            n.boat_turn(0.3f);
            const Pose tp = n.boat_view_pose(start, anchor, heading, 1.0f, scale);
            CHECK(near(tp.position, anchor, 1e-2f));
            CHECK(near(game_heading(rotate(tp.orientation, {0, 0, -1})), wrap_radians(heading + 0.3f), 1e-4f));
            n.boat_turn(-0.3f);
            CHECK(near(game_heading(rotate(n.boat_view_pose(start, anchor, heading, 1.0f, scale).orientation, {0, 0, -1})),
                       heading, 1e-4f));
            CHECK(near(n.mapping().heading, before.heading));
            // a new boat view begins unturned
            n.boat_turn(1.0f);
            n.begin_boat_view(start, int(ViewMode::Neck));
            CHECK(near(game_heading(rotate(n.boat_view_pose(start, anchor, heading, 1.0f, scale).orientation, {0, 0, -1})),
                       heading, 1e-4f));
            // (2026-11-26, the Free Roam Camera with the Cyclos Hands on turns about the head; off, it faces the bow
            // again) the turns taken back: as it began, the head still at the anchor; nothing to take back the second time
            HeadController f = h;
            f.begin_boat_view(start, int(ViewMode::FreeRoam));
            f.boat_turn(0.7f);
            f.boat_turn(0.4f);
            CHECK(near(f.boat_view_pose(start, anchor, heading, 1.0f, scale).position, anchor, 1e-2f));
            CHECK(f.boat_turn_reset() && !f.boat_turn_reset());
            const Pose back = f.boat_view_pose(start, anchor, heading, 1.0f, scale);
            CHECK(near(game_heading(rotate(back.orientation, {0, 0, -1})), heading, 1e-4f) && near(back.position, anchor, 1e-2f));
        }
        // the first-person mapping and calibration are not touched
        CHECK(h.calibrated() && h.calibrated_for(0x1234));
        CHECK(near(h.mapping().heading, before.heading) && near(h.mapping().origin, before.origin));
        // a click ends the boat view; the game's camera (third person) ends it too
        CHECK(h.end_game_camera() && h.boat_view() == 0 && !h.end_game_camera());
        h.begin_boat_view(start, int(ViewMode::FreeRoam));
        h.begin_game_camera(0.0f);
        CHECK(h.boat_view() == 0 && h.game_camera());
        // a new boat view begins from where the head is then
        h.begin_boat_view(lean, int(ViewMode::FreeRoam));
        CHECK(near(h.boat_view_pose(lean, anchor, heading, 1.0f, scale).position, anchor, 1e-2f));
    }
    // 9. stereo: in every boat view the two eyes keep their separation and lie along the view's own right axis
    {
        HeadController h;
        const Pose head{normalize(yaw_quat(-0.6f) * axis_angle({1, 0, 0}, -0.2f)), {0, 1.6f, 0}};
        const float ipd = 0.064f, scale = 100.0f;
        const Vec3 eyeL = head.position + rotate(head.orientation, {-ipd / 2, 0, 0});
        const Vec3 eyeR = head.position + rotate(head.orientation, {ipd / 2, 0, 0});
        const BoatGeometry g;
        for (ViewMode m : {ViewMode::FreeRoam, ViewMode::Neck}) {
            h.begin_boat_view(head, int(m));
            const SailAnchor a = m == ViewMode::FreeRoam ? SailAnchor{FreeRoamCamera{}.local(g), 0} : sail_anchor(m, g);
            const Vec3 at = a.local + Vec3{400, 0, 900};
            const float hd = 0.8f + a.yaw;
            const Pose c = h.boat_view_pose(head, at, hd, 1.0f, scale);
            const Pose l = h.boat_view_pose({head.orientation, eyeL}, at, hd, 1.0f, scale);
            const Pose r = h.boat_view_pose({head.orientation, eyeR}, at, hd, 1.0f, scale);
            CHECK(near(length(r.position - l.position), ipd * scale, 1e-2f));
            CHECK(near((l.position + r.position) * 0.5f, c.position, 1e-2f));
            CHECK(near(normalize(r.position - l.position), rotate(c.orientation, {1, 0, 0}), 1e-3f));
        }
    }
}

// VR upscaling (docs/VR_UPSCALING.md): the choice per device, and the settings saved and read back
static void test_upscaling() {
    using namespace vr::upscale;
    Caps quest; quest.superResolution = true; quest.shaderPass = true; quest.standalone = true;
    Caps frame; frame.shaderPass = true; frame.standalone = true;  // Steam Frame: SteamVR, no Meta layer settings
    Caps pc; pc.shaderPass = true;                    // a PC on AMD or Intel (no DLSS)
    Caps rtx = pc; rtx.dlss = true;                   // a PC whose NVIDIA RTX GPU runs DLSS
    // auto, the best the device offers, one upscaler only: Super Resolution on a Quest, DLSS on an RTX PC, SGSR1 on
    // the Frame or a PC without DLSS when upscaled, else the blit
    auto a = choose(Mode::Auto, quest, 1.75f);
    CHECK(a.cas && !a.superResolution && !a.sgsr1 && !a.dlss);  // (2026-11-11: CAS on a Quest)
    {
        Caps questNoPass = quest; questNoPass.shaderPass = false;  // (no shader pass: the compositor's)
        CHECK(choose(Mode::Auto, questNoPass, 1.75f).superResolution);
    }
    a = choose(Mode::Auto, frame, 1.75f);  // (2026-11-11: CAS on the Frame too, upscaled or not)
    CHECK(a.cas && !a.sgsr1 && !a.superResolution && !a.dlss);
    a = choose(Mode::Auto, frame, 1.0f);
    CHECK(a.cas && !a.sgsr1 && !a.superResolution && !a.dlss);
    a = choose(Mode::Auto, rtx, 1.5f);
    CHECK(a.dlss && !a.sgsr1 && !a.superResolution);
    a = choose(Mode::Auto, pc, 1.5f);
    CHECK(a.sgsr1 && !a.dlss);
    a = choose(Mode::Auto, pc, 1.0f);
    CHECK(!a.sgsr1 && !a.dlss && !a.superResolution);
    // SGSR2 by choice only (never auto): with motion vectors SGSR2 (SGSR1 the fallback for an eye without motion);
    // without them SGSR1
    Caps temporalQuest = frame; temporalQuest.temporal = true;
    a = choose(Mode::Sgsr2, temporalQuest, 1.75f);
    CHECK(a.sgsr2 && a.sgsr1 && !a.superResolution && !a.dlss);
    a = choose(Mode::Sgsr2, frame, 1.75f);  // no motion pass: SGSR1
    CHECK(!a.sgsr2 && a.sgsr1);
    CHECK(!choose(Mode::Auto, temporalQuest, 1.75f).sgsr2);
    Caps noShader = temporalQuest; noShader.shaderPass = false;
    CHECK(!choose(Mode::Sgsr2, noShader, 1.75f).sgsr2 && !choose(Mode::Sgsr2, noShader, 1.75f).sgsr1);
    // FSR 1 by choice only: where the renderer draws its passes, alone (no other upscaler with it)
    a = choose(Mode::Fsr1, frame, 1.75f);
    CHECK(a.fsr1 && !a.sgsr1 && !a.sgsr2 && !a.superResolution && !a.dlss);
    CHECK(choose(Mode::Fsr1, pc, 1.5f).fsr1 && choose(Mode::Fsr1, quest, 1.5f).fsr1);
    CHECK(!choose(Mode::Fsr1, noShader, 1.5f).fsr1);
    for (const Caps& k : {quest, frame, pc, rtx, temporalQuest}) CHECK(!choose(Mode::Auto, k, 1.75f).fsr1);
    // a saved "dlss" (no longer offered) runs as Auto
    CHECK(choose(Mode::Dlss, rtx, 1.5f).dlss);
    CHECK(!choose(Mode::Dlss, pc, 1.5f).dlss && choose(Mode::Dlss, pc, 1.5f).sgsr1);
    CHECK(!choose(Mode::Dlss, quest, 1.5f).dlss && choose(Mode::Dlss, quest, 1.5f).cas);
    // CAS by choice anywhere the renderer draws its pass, alone
    CHECK(choose(Mode::Cas, pc, 1.5f).cas && choose(Mode::Cas, frame, 1.5f).cas && !choose(Mode::Cas, noShader, 1.5f).cas);
    CHECK(!choose(Mode::Cas, quest, 1.5f).superResolution && !choose(Mode::Cas, quest, 1.5f).sgsr1);
    CHECK(!choose(Mode::Auto, pc, 1.5f).cas && !choose(Mode::Auto, rtx, 1.5f).cas);
    // manual choices, and their fallbacks where the device lacks them
    CHECK(choose(Mode::Sgsr1, quest, 1.5f).sgsr1 && !choose(Mode::Sgsr1, quest, 1.5f).superResolution);
    CHECK(choose(Mode::Sgsr1, pc, 1.0f).sgsr1);
    Caps noPass = frame; noPass.shaderPass = false;
    CHECK(!choose(Mode::Sgsr1, noPass, 1.5f).sgsr1);
    CHECK(choose(Mode::SuperResolution, quest, 1.5f).superResolution);
    CHECK(!choose(Mode::SuperResolution, frame, 1.5f).superResolution && !choose(Mode::SuperResolution, frame, 1.5f).sgsr1);
    for (Mode m : {Mode::Off}) for (const Caps& k : {quest, frame, pc}) {
        const auto c = choose(m, k, 2.0f);
        CHECK(!c.sgsr1 && !c.superResolution);
    }
    // every choice gives a reason for the log and the status line
    for (Mode m : {Mode::Auto, Mode::Off, Mode::Sgsr1, Mode::SuperResolution, Mode::Dlss, Mode::Sgsr2, Mode::Fsr1, Mode::Cas})
        for (const Caps& k : {quest, frame, pc, rtx, temporalQuest}) CHECK(choose(m, k, 1.5f).why && *choose(m, k, 1.5f).why);
    // settings: default auto and sharpness 2; saved and read back; the sharpness clamped to 1..2
    vr::Config c;
    CHECK(c.upscaler == (vr::kPcVrBuild ? Mode::Off : Mode::Auto) &&
          c.upscaleSharpness == (vr::kSteamFrameBuild ? 1.5f : 2.0f));  // (PC VR: off; the Steam Frame: 1.5)
    for (Mode m : {Mode::Off, Mode::Sgsr1, Mode::SuperResolution, Mode::Dlss, Mode::Sgsr2, Mode::Fsr1, Mode::Cas, Mode::Auto}) {
        vr::Config w; w.upscaler = m; w.upscaleSharpness = 1.25f;
        vr::Config r;
        for (const auto& kv : vr::to_kv(w)) vr::from_kv(r, kv.first, kv.second);
        CHECK(r.upscaler == m && std::fabs(r.upscaleSharpness - 1.25f) < 1e-4f);
    }
    vr::Config r;
    CHECK(vr::from_kv(r, "vr.upscaleSharpness", "9") && r.upscaleSharpness == 2.0f);
    CHECK(c.fsrSharpness == 0.2f);
    CHECK(vr::from_kv(r, "vr.fsrSharpness", "5") && r.fsrSharpness == 2.0f);
    CHECK(vr::from_kv(r, "vr.fsrSharpness", "-1") && r.fsrSharpness == 0.0f);
    CHECK(!vr::from_kv(r, "vr.upscaler", "dlss5") && r.upscaler == vr::Config{}.upscaler);
}

// VR frame synthesis (docs/VR_FRAME_SYNTHESIS.md): the backend per runtime, the depth planes recovered from the game's
// projection, and the motion pass's values turned into the runtimes' convention (current - previous, Vulkan NDC)
// the camera's motion for the pixels the motion pass left at zero (vr::framesynth::camera_fill): world points seen by an
// eye of a turning and moving head, against the same points projected by the frame before's camera
static void test_camera_fill() {
    using namespace vr;
    const float deg = 3.14159265f / 180.0f;
    auto turn = [&](float yaw, float pitch) {
        return normalize(Quat{0, std::sin(yaw * deg / 2), 0, std::cos(yaw * deg / 2)} *
                         Quat{std::sin(pitch * deg / 2), 0, 0, std::cos(pitch * deg / 2)});
    };
    const Fov f{-45.9f * deg, 32.2f * deg, 35.9f * deg, -47.0f * deg};
    const float l = std::tan(f.left), r = std::tan(f.right), up = std::tan(f.up), down = std::tan(f.down);
    const float nearZ = 3, e = -3.24f;
    const Pose prev{turn(40, -5), {100, 50, -200}}, cur{turn(44, -3), {104, 51, -190}};
    for (float farZ : {160000.0f, std::numeric_limits<float>::infinity()}) {
        framesynth::CameraFill c;
        CHECK(framesynth::camera_fill(cur, prev, e, f, nearZ, farZ, c));
        for (float z : {60.0f, 900.0f, 100000.0f})
            for (float u : {0.2f, 0.5f, 0.8f})
                for (float v : {0.3f, 0.7f}) {
                    const float tx = l + (r - l) * u, ty = up + (down - up) * v;
                    const Vec3 world = cur.position + rotate(cur.orientation, Vec3{tx * z + e, ty * z, -z});
                    const Vec3 q = rotate(conjugate(prev.orientation), world - prev.position) - Vec3{e, 0, 0};
                    const float px = (q.x / -q.z - l) / (r - l) * 2 - 1, py = (up - q.y / -q.z) / (up - down) * 2 - 1;
                    const float depth = (1 / z - 1 / nearZ) / ((std::isinf(farZ) ? 0.0f : 1 / farZ) - 1 / nearZ);
                    float x = 0, y = 0;
                    framesynth::camera_fill_motion(c, u, v, depth, x, y);
                    CHECK(std::fabs(x - (u * 2 - 1 - px)) < 1e-3f && std::fabs(y - (v * 2 - 1 - py)) < 1e-3f);
                }
    }
    framesynth::CameraFill c;
    float x = 1, y = 1;
    CHECK(framesynth::camera_fill(cur, cur, e, f, nearZ, 160000.0f, c));  // a still camera: no motion
    framesynth::camera_fill_motion(c, 0.3f, 0.6f, 0.99f, x, y);
    CHECK(std::fabs(x) < 1e-5f && std::fabs(y) < 1e-5f);
    CHECK(!framesynth::camera_fill({turn(80, 0), {}}, {turn(40, 0), {}}, e, f, nearZ, 160000.0f, c));  // a snap turn
    CHECK(c.invNear == 0);
    framesynth::camera_fill_motion(c, 0.3f, 0.6f, 0.99f, x, y);
    CHECK(x == 0 && y == 0);
}
static void test_frame_synthesis() {
    using namespace vr::framesynth;
    Caps quest; quest.ext = quest.fb = quest.depth = true; quest.standalone = true;   // Meta's runtime
    Caps frame; frame.ext = frame.fb = frame.depth = true; frame.standalone = true;   // SteamVR on the Steam Frame
    Caps pcSteam; pcSteam.depth = true;                                               // SteamVR on a PC: depth only
    Caps none;                                                                        // a runtime with neither
    CHECK(choose(Mode::Auto, quest).backend == Backend::ExtFrameSynthesis);           // the EXT before FB
    Caps fbOnly = quest; fbOnly.ext = false;
    CHECK(choose(Mode::Auto, fbOnly).backend == Backend::FbSpaceWarp);
    CHECK(choose(Mode::Auto, frame).backend == Backend::ExtFrameSynthesis);
    auto c = choose(Mode::Auto, pcSteam);
    CHECK(c.backend == Backend::None && c.depth);
    c = choose(Mode::Auto, none);
    CHECK(c.backend == Backend::None && !c.depth);
    Caps pcBoth = pcSteam; pcBoth.ext = true;                                         // a PC runtime with the EXT: auto keeps depth
    CHECK(choose(Mode::Auto, pcBoth).backend == Backend::None && choose(Mode::Auto, pcBoth).depth);
    CHECK(choose(Mode::On, pcBoth).backend == Backend::ExtFrameSynthesis);
    Caps noMotion = quest; noMotion.motion = false;                                   // no motion vectors: depth only
    CHECK(choose(Mode::On, noMotion).backend == Backend::None && choose(Mode::On, noMotion).depth);
    for (const Caps& k : {quest, frame, pcSteam, none}) {
        const auto off = choose(Mode::Off, k);
        CHECK(off.backend == Backend::None && !off.depth && off.why && *off.why);
        CHECK(choose(Mode::Auto, k).why && *choose(Mode::Auto, k).why);
    }
    // planes: projections built from known planes give them back; clip z -1..1 and 0..1; an infinite far plane
    auto projection = [](float n, float f, bool halfZ, float* p) {
        for (int i = 0; i < 16; ++i) p[i] = 0;
        p[0] = 1.2f, p[5] = 1.5f, p[14] = -1.0f;
        if (std::isinf(f)) { p[10] = -1.0f; p[11] = halfZ ? -n : -2.0f * n; }
        else if (halfZ) { p[10] = -f / (f - n); p[11] = -f * n / (f - n); }
        else { p[10] = -(f + n) / (f - n); p[11] = -2.0f * f * n / (f - n); }
    };
    for (bool halfZ : {false, true})
        for (float f : {1000.0f, 50000.0f, std::numeric_limits<float>::infinity()}) {
            float p[16], n = 0, fz = 0;
            projection(10.0f, f, halfZ, p);
            CHECK(planes(p, halfZ, n, fz));
            CHECK(std::fabs(n - 10.0f) < 1e-2f);
            CHECK(std::isinf(f) ? std::isinf(fz) : std::fabs(fz - f) / f < 1e-3f);
            // the depth these planes give at a point matches the projection's (0 at near, 1 at far)
            const float z = -300.0f;
            const float clipZ = p[10] * z + p[11], ndc = clipZ / -z;
            const float depth = halfZ ? ndc : ndc * 0.5f + 0.5f;
            const float expected = std::isinf(f) ? 1.0f - 10.0f / 300.0f : (fz / (fz - n)) * (1.0f - n / 300.0f);
            CHECK(std::fabs(depth - expected) < 1e-4f);
        }
    float bad[16] = {};
    float n = 0, fz = 0;
    CHECK(!planes(bad, false, n, fz));
    // motion: a point seen in two frames of a full 6DoF head move (turned and moved); the motion pass stores
    // (prev - cur) * 0.5 of the game's clip xy; the game's clip y is up and its viewport flips it to the picture
    const float prevClip[2] = {0.30f, -0.20f}, curClip[2] = {0.10f, 0.25f};
    const float stored[2] = {(prevClip[0] - curClip[0]) * 0.5f, (prevClip[1] - curClip[1]) * 0.5f};
    float sx = 0, sy = 0;
    motion_scale(true, sx, sy);
    // Vulkan NDC (y down) of the same points through the flipping viewport: x as clip, y negated
    const float prevVk[2] = {prevClip[0], -prevClip[1]}, curVk[2] = {curClip[0], -curClip[1]};
    CHECK(std::fabs(stored[0] * sx - (curVk[0] - prevVk[0])) < 1e-6f);
    CHECK(std::fabs(stored[1] * sy - (curVk[1] - prevVk[1])) < 1e-6f);
    motion_scale(false, sx, sy);  // a viewport that does not flip: Vulkan NDC y is clip y
    CHECK(std::fabs(stored[1] * sy - (curClip[1] - prevClip[1])) < 1e-6f);
    // a still point: no motion
    CHECK(0.0f * sx == 0.0f);
    // settings: off by default; saved and read back
    vr::Config d;
    CHECK(d.frameSynthesis == Mode::Off);  // (off by default on PC VR and the Steam Frame; Auto on a Quest, run time only)
    {  // (2026-12-03: Head movement smoothing, the turn's near-field hold and movement smoothing removed; an old value in a
       // settings file is ignored)
        vr::Config hr;
        CHECK(!vr::from_kv(hr, "vr.headSmoothing", "1"));
        CHECK(!vr::from_kv(hr, "vr.movementSmoothing", "1"));
        CHECK(!vr::from_kv(hr, "vr.turnNearHold", "1"));
    }
    for (Mode m : {Mode::Off, Mode::On, Mode::Auto}) {
        vr::Config w; w.frameSynthesis = m;
        vr::Config r;
        for (const auto& kv : vr::to_kv(w)) vr::from_kv(r, kv.first, kv.second);
        CHECK(r.frameSynthesis == m);
    }
    vr::Config r;
    CHECK(!vr::from_kv(r, "vr.frameSynthesis", "maybe") && r.frameSynthesis == d.frameSynthesis);
    {
        // VR dynamic resolution (vr_dynres.h, docs/VR_DYNAMIC_RESOLUTION.md): off by default; profiles; standalone
        // headsets only with multiview off; saved and read back; Custom clamped
        namespace dv = vr::dynres_vr;
        CHECK(vr::Config{}.dynamicResolution == dv::Mode::Off);
        const dv::Device pc{false, true}, quest{true, false}, frameMultiview{true, true}, turnipMultiview{true, true, true};
        CHECK(!dv::choose(dv::Mode::Off, {}, pc).on);
        const auto q = dv::choose(dv::Mode::Quality, {}, pc);
        CHECK(q.on && q.profile.minScale == 0.875f && q.profile.maxScale == 1.0f && q.profile.gpuTarget == 0.90f);
        const auto b = dv::choose(dv::Mode::Balanced, {}, quest);
        CHECK(b.on && b.profile.minScale == 0.75f && b.profile.gpuTarget == 0.85f);
        CHECK(dv::choose(dv::Mode::Performance, {}, pc).profile.minScale == 0.625f);
        CHECK(!dv::choose(dv::Mode::Balanced, {}, frameMultiview).on);  // multiview, Qualcomm's driver: off
        CHECK(dv::choose(dv::Mode::Balanced, {}, turnipMultiview).on);   // multiview, Mesa Turnip (Frame Native): on
        CHECK(dv::choose(dv::Mode::Balanced, {}, pc).on);                // (a PC with multiview: on)
        // standalone: the profiles top out at the fixed factor (0.75x), Custom keeps its range; a PC is not capped
        {
            dv::Device frame075{true, true, true, 0.75f}, pc075{false, true, false, 0.75f};
            const auto pf = dv::choose(dv::Mode::Performance, {}, frame075).profile;
            CHECK(pf.maxScale == 0.75f && pf.minScale == 0.625f);
            const auto qf = dv::choose(dv::Mode::Quality, {}, frame075).profile;
            CHECK(qf.maxScale == 0.75f && qf.minScale == 0.75f);  // (the minimum never above the maximum)
            dv::Custom full;
            full.minScale = 0.625f; full.maxScale = 1.0f;
            CHECK(dv::choose(dv::Mode::Custom, full, frame075).profile.maxScale == 1.0f);
            CHECK(dv::choose(dv::Mode::Performance, {}, pc075).profile.maxScale == 1.0f);
            dv::Device frame1{true, false, false, 1.0f};  // (a fixed factor of 1: as before)
            CHECK(dv::choose(dv::Mode::Balanced, {}, frame1).profile.maxScale == 1.0f);
        }
        dv::Custom wild;
        wild.minScale = 0.2f; wild.maxScale = 3.0f; wild.gpuTargetPercent = 120.0f; wild.settleSeconds = 0.0f;
        const auto cw = dv::choose(dv::Mode::Custom, wild, pc).profile;
        CHECK(cw.minScale == 0.5f && cw.maxScale == 1.0f && cw.gpuTarget == 0.98f && cw.settleSeconds == 0.5f);
        dv::Custom crossed;
        crossed.minScale = 0.9f; crossed.maxScale = 0.6f;
        const auto cc = dv::choose(dv::Mode::Custom, crossed, pc).profile;
        CHECK(cc.maxScale == 0.6f && cc.minScale == 0.6f);  // the minimum never above the maximum
        for (dv::Mode m : {dv::Mode::Off, dv::Mode::Quality, dv::Mode::Balanced, dv::Mode::Performance, dv::Mode::Custom}) {
            vr::Config w; w.dynamicResolution = m; w.dynresMin = 0.625f; w.dynresGpuTarget = 80.0f; w.dynresSettle = 6.0f;
            vr::Config rr;
            for (const auto& kv : vr::to_kv(w)) vr::from_kv(rr, kv.first, kv.second);
            CHECK(rr.dynamicResolution == m && rr.dynresMin == 0.625f && rr.dynresGpuTarget == 80.0f && rr.dynresSettle == 6.0f);
        }
        vr::Config rr;
        CHECK(!vr::from_kv(rr, "vr.dynamicResolution", "turbo") && rr.dynamicResolution == dv::Mode::Off);
        CHECK(vr::from_kv(rr, "vr.dynresGpuTarget", "200") && rr.dynresGpuTarget == 98.0f);  // clamped
    }
    // vr.eyeCrop: off by default (each eye's own projection has nothing to crop); Auto crops except SteamVR on Windows;
    // saved and read back
    CHECK(d.eyeCrop == vr::EyeCrop::Off);
    CHECK(!vr::eye_crop_on(vr::EyeCrop::Auto, false, true));   // SteamVR on Windows: as drawn
    CHECK(vr::eye_crop_on(vr::EyeCrop::Auto, false, false));   // VDXR, Meta's runtime: cropped
    CHECK(vr::eye_crop_on(vr::EyeCrop::Auto, true, true));     // Linux: cropped
    CHECK(vr::eye_crop_on(vr::EyeCrop::On, false, true) && !vr::eye_crop_on(vr::EyeCrop::Off, true, false));
    for (vr::EyeCrop m : {vr::EyeCrop::On, vr::EyeCrop::Off, vr::EyeCrop::Auto}) {
        vr::Config w; w.eyeCrop = m;
        vr::Config back;
        for (const auto& kv : vr::to_kv(w)) vr::from_kv(back, kv.first, kv.second);
        CHECK(back.eyeCrop == m);
    }
}

// ---- the handheld GamePad (vr_handheld.h, docs/VR_HANDHELD_GAMEPAD.md)
namespace hh = vr::handheld;
// one holster step: hand h at body-frame point p (the other hand idle far away), grip held or not
static hh::HolsterEvent hh_step(hh::Holster& hs, const hh::HandheldConfig& c, int h, Vec3 p, bool grip,
                                Vec3 vel = {}, bool busy = false, float dt = 1.0f / 90) {
    hh::HolsterInput in;
    in.allowed = true;
    in.tracked[0] = in.tracked[1] = true;
    in.hand[0] = {-0.25f, 0.0f, -0.45f};  // (the other hand idle out of the grab zone: at eye height, ahead)
    in.hand[1] = {0.25f, 0.0f, -0.45f};
    in.hand[h] = p;
    in.velocity[h] = vel;
    in.grip[h] = grip;
    in.busy[h] = busy;
    in.dt = dt;
    // (a hand arriving: with the device not out, each step without the grip comes onto its place from 40 cm in front,
    // where the hands are held, as a real reach does: the holster takes a grip only on a reach onto the body)
    if (!grip && (hs.phase() == hh::Phase::Holstered || hs.phase() == hh::Phase::Reaching)) {
        hh::HolsterInput from = in;
        from.hand[h] = p + Vec3{0, 0, -0.40f};
        hs.update(from, c);
    }
    return hs.update(in, c);
}
static void hh_draw(hh::Holster& hs, const hh::HandheldConfig& c, int h, int side) {
    const Vec3 hip = hh::hip_offset(c, side);
    hh_step(hs, c, h, hip, false);
    hh_step(hs, c, h, hip, true);
    for (int i = 1; i <= 12; ++i) hh_step(hs, c, h, hip + Vec3{0.03f * float(side), 0.02f * float(i), -0.01f * float(i)}, true);
}
static void test_handheld() {
    hh::HandheldConfig c;
    // ---- 15. defaults and invalid values
    {
        const hh::HandheldConfig s = hh::sanitize(c);
        CHECK(s.enabled && s.holster && s.touch && s.haptics);
        CHECK(near(s.reachRadius, 0.16f) && near(s.pullDistance, 0.04f) && near(s.scale, 1.0f));  // (4 cm since 2026-11-23)
        CHECK(s.leftHip.x < 0 && s.rightHip.x > 0 && near(s.leftHip.y, s.rightHip.y));
        hh::HandheldConfig bad;
        bad.scale = 9.0f;
        bad.reachRadius = -1.0f;
        bad.pullDistance = NAN;
        bad.leftHip = {NAN, 0, 0};
        bad.touchSensitivity = INFINITY;
        bad.gripRotation = 400.0f;
        const hh::HandheldConfig f = hh::sanitize(bad);
        CHECK(near(f.scale, 1.6f) && near(f.reachRadius, 0.06f) && near(f.pullDistance, 0.04f));
        CHECK(near(f.leftHip, c.leftHip) && near(f.touchSensitivity, 1.0f) && near(f.gripRotation, 90.0f));
        const hh::DeviceSize d = hh::device_size(f);
        CHECK(near(d.width, 0.272f * 1.6f) && near(d.screenWidth / d.screenHeight, 854.0f / 480.0f, 1e-3f));
        CHECK(d.screenWidth < d.width && d.screenHeight < d.height);
    }
    // ---- 1, 2. retrieval with either hand, from either hip; 7. attached to that hand
    for (int h = 0; h < 2; ++h)
        for (int side : {-1, 1}) {
            hh::Holster hs;
            const Vec3 hip = hh::hip_offset(c, side);
            CHECK(hh_step(hs, c, h, hip + Vec3{0, 0.05f, 0}, false).reached);
            CHECK(hs.phase() == hh::Phase::Reaching && hs.hand() == h && hs.hip() == side);
            CHECK(!hs.owns(h));  // reaching alone takes nothing from the hand
            hh_step(hs, c, h, hip, true);
            // grabbed, but the grip is still the game's until the pull starts (the boat's grip D-pad keeps working)
            CHECK(hs.phase() == hh::Phase::Grabbed && !hs.owns(h) && !hs.owns(1 - h));
            bool drawn = false;
            for (int i = 1; i <= 12 && !drawn; ++i)
                drawn = hh_step(hs, c, h, hip + Vec3{0.02f * float(side), 0.02f * float(i), -0.008f * float(i)}, true).drawn;
            CHECK(drawn && hs.phase() == hh::Phase::Held && hs.held() && hs.owns(h));
            // held without the grip (it stays in the hand: the grip is free again)
            hh_step(hs, c, h, {0.0f, -0.25f, -0.35f}, false);
            CHECK(hs.phase() == hh::Phase::Held);
        }
    // the device on the hand: always readable, whatever the wrist does (faces the head, upright to the view, not
    // mirrored), the screen's centre to the inside of the holding hand
    {
        const Pose head{axis_angle({0, 1, 0}, 0.4f) * axis_angle({0, 0, 1}, 0.15f), {0.05f, 1.6f, 0.1f}};  // turned, rolled
        const Vec3 headUp = rotate(head.orientation, {0, 1, 0}), headRight = rotate(head.orientation, {1, 0, 0});
        int bad = 0;
        for (int side : {-1, 1})
            for (float a : {0.0f, 1.2f, 2.5f, -1.9f, 3.1f})       // the wrist turned every which way, upside down too
                for (Vec3 at : {Vec3{-0.15f, 1.25f, -0.25f}, Vec3{0.25f, 1.1f, -0.3f}, Vec3{0.0f, 1.5f, -0.45f}}) {
                    const Pose grip{normalize(axis_angle(normalize(Vec3{0.3f, 1.0f, -0.5f}), a) * axis_angle({1, 0, 0}, a * 0.7f)), at};
                    const Pose p = hh::held_pose(c, grip, side, head);
                    const Vec3 face = rotate(p.orientation, {0, 0, 1}), up = rotate(p.orientation, {0, 1, 0});
                    const Vec3 toHead = normalize(head.position - p.position);
                    if (dot(face, toHead) < 0.999f) ++bad;                       // facing the eyes squarely
                    if (dot(up, normalize(headUp - toHead * dot(headUp, toHead))) < 0.999f) ++bad;  // upright to the view
                    if (dot(rotate(p.orientation, {1, 0, 0}), headRight) < 0.3f) ++bad;  // the viewer's right: not mirrored
                    // the screen's centre to the inside: towards the viewer's right of a left hand, left of a right one
                    const float across = dot(p.position - grip.position, rotate(p.orientation, {1, 0, 0}));
                    if (side < 0 ? across < 0.1f : across > -0.1f) ++bad;
                }
        CHECK(bad == 0);
        // a tilt asked for: the top tilted back from the eyes, the face up a little
        hh::HandheldConfig tilt = c;
        tilt.gripRotation = 30.0f;
        const Pose flat{Quat{}, {0, 1.6f, 0}};
        const Pose t = hh::held_pose(tilt, {Quat{}, {-0.12f, 1.6f, -0.4f}}, -1, flat);
        CHECK(near(dot(rotate(t.orientation, {0, 0, 1}), normalize(flat.position - t.position)), std::cos(30.0f * kPi / 180), 2e-3f));
        CHECK(rotate(t.orientation, {0, 0, 1}).y > 0.3f);
    }
    // (2026-11-25: "sometimes ... it comes out upside down") taken at the waist anywhere, in front of the eyes, straight
    // below them, behind them (the hips, the lower back) or at either side, the head turned too: the turn it comes out at
    // is always the same way, its top forward and up, its face towards the player (never the other way round)
    {
        int bad = 0;
        for (float yaw : {0.0f, 0.7f, -1.2f})
            for (float pitch : {0.0f, -0.6f}) {  // (looking ahead, and down at the waist)
                const Pose head{normalize(axis_angle({0, 1, 0}, yaw) * axis_angle({1, 0, 0}, pitch)), {0, 1.6f, 0}};
                const Vec3 f = normalize(rotate(axis_angle({0, 1, 0}, yaw), {0, 0, -1}));
                const Vec3 r = normalize(rotate(axis_angle({0, 1, 0}, yaw), {1, 0, 0}));
                for (float ahead : {0.12f, 0.0f, -0.08f, -0.15f})
                    for (float across : {-0.3f, 0.0f, 0.3f})
                        for (int side : {-1, 1}) {
                            const Vec3 at = head.position + f * ahead + r * across + Vec3{0, -0.6f, 0};
                            const Pose p = hh::held_pose(c, {axis_angle({0, 0, 1}, 2.0f), at}, side, head);
                            const Vec3 top = rotate(p.orientation, {0, 1, 0}), face = rotate(p.orientation, {0, 0, 1});
                            if (!(dot(top, f) > 0.1f && top.y > -0.05f)) ++bad;  // top forward (and not down)
                            if (!(face.y > 0.5f && dot(face, f) < 0.05f)) ++bad;  // face up towards the eyes, not away
                        }
            }
        CHECK(bad == 0);
    }
    // ---- 3. cancelled: the grip let go before it was out
    {
        hh::Holster hs;
        const Vec3 hip = hh::hip_offset(c, 1);
        hh_step(hs, c, 1, hip, false);
        hh_step(hs, c, 1, hip, true);
        hh_step(hs, c, 1, hip + Vec3{0, 0.02f, 0}, true);  // (half the 4 cm pull)
        CHECK(hs.phase() == hh::Phase::Drawing && hs.progress() > 0.2f && hs.progress() < 1.0f);
        const auto e = hh_step(hs, c, 1, hip + Vec3{0, 0.025f, 0}, false);
        CHECK(e.cancelled && hs.phase() == hh::Phase::Holstered && !hs.owns(1));
        // (2026-11-23, the headset: grips let go before the pull, then refused) the same hand's next grip there is
        // taken at once: no wait, no new reach (Holster::kReachCredit)
        hh::HolsterInput again;
        again.allowed = true;
        again.tracked[0] = again.tracked[1] = true;
        again.dt = 1.0f / 90;
        again.hand[0] = {-0.25f, 0.0f, -0.45f};
        again.hand[1] = hip + Vec3{0, 0.025f, 0};
        hs.update(again, c);  // (still, the grip open)
        again.grip[1] = true;
        hs.update(again, c);
        CHECK(hs.phase() == hh::Phase::Grabbed && hs.hand() == 1);
    }
    // ---- 3b. (the headset, 2026-11-22: "I can't grab tablet with right hand") the left hand resting at the side, in the
    // whole-body zone (reaching), the right comes in and grips: the right takes it; and both arriving at once, the one
    // pressing its grip is taken
    {
        hh::Holster hs;
        const Vec3 leftHip = hh::hip_offset(c, -1), rightHip = hh::hip_offset(c, 1);
        hh::HolsterInput in;
        in.allowed = true;
        in.tracked[0] = in.tracked[1] = true;
        in.dt = 1.0f / 90.0f;
        in.hand[0] = {-0.3f, 0.3f, -0.5f};
        in.hand[1] = {0.3f, 0.3f, -0.5f};  // (out in front, away from the body)
        hs.update(in, c);
        in.hand[0] = leftHip;              // (the left reaches down to the side)
        hs.update(in, c);
        CHECK(hs.phase() == hh::Phase::Reaching && hs.hand() == 0);
        in.hand[1] = rightHip;
        hs.update(in, c);
        CHECK(hs.hand() == 0);  // (no press yet: the left still the one reaching)
        in.grip[1] = true;
        hs.update(in, c);
        CHECK(hs.phase() == hh::Phase::Grabbed && hs.hand() == 1);
        hh::Holster both;
        hh::HolsterInput b2 = in;
        b2.grip[0] = false, b2.grip[1] = false;
        b2.hand[0] = leftHip, b2.hand[1] = rightHip;
        hh::HolsterInput first = b2;
        first.hand[0] = first.hand[1] = {0.3f, 0.3f, -0.5f};
        first.hand[0].x = -0.3f;
        both.update(first, c);
        b2.grip[1] = true;  // (both arrive, the right pressing)
        both.update(b2, c);
        CHECK(both.phase() == hh::Phase::Grabbed && both.hand() == 1);
    }
    // ---- 3c. (the headset, 2026-11-23: "tablet comes out all the time now and time grip is pressed ... there need to be
    // a reach in motion") a hand resting in the zone doesn't take it with its grip; one that leaves and comes back in
    // does, its grip pressed soon after (kReachWindow)
    {
        hh::Holster hs;
        hh::HolsterInput in;
        in.allowed = true;
        in.tracked[0] = in.tracked[1] = true;
        in.dt = 1.0f / 30.0f;
        const Vec3 hip = hh::hip_offset(c, 1), away{0.35f, 0.3f, -0.55f};
        in.hand[0] = {-0.35f, 0.3f, -0.55f};
        in.hand[1] = hip;
        for (int i = 0; i < 60; ++i) hs.update(in, c);  // (2 s resting at the side: past kReachWindow)
        CHECK(!hh::in_grab_zone(c, away, 1) && !hh::in_grab_zone(c, away, -1));
        in.grip[1] = true;
        hs.update(in, c);
        CHECK(hs.phase() != hh::Phase::Grabbed);  // a grip at rest: nothing
        in.grip[1] = false;
        in.hand[1] = away;
        hs.update(in, c);
        hs.update(in, c);
        in.hand[1] = hip;                          // the reach in
        hs.update(in, c);
        in.grip[1] = true;
        hs.update(in, c);
        CHECK(hs.phase() == hh::Phase::Grabbed && hs.hand() == 1);
        // in, then the grip only after kReachWindow: nothing
        hh::Holster late;
        hh::HolsterInput l2 = in;
        l2.grip[1] = false;
        l2.hand[1] = away;
        late.update(l2, c);
        l2.hand[1] = hip;
        for (int i = 0; i < 55; ++i) late.update(l2, c);  // (1.83 s in: past kReachWindow)
        l2.grip[1] = true;
        late.update(l2, c);
        CHECK(late.phase() != hh::Phase::Grabbed);
    }
    // ---- 3c2. (the headset, 2026-11-23: "just standing there and holding grip brings it out ... the hit box need to be
    // behind the hands enough to where the human's body would be") the zone is the body: a hand held out in front is off
    // it; a hand resting on the body (at the side) doesn't take it with its grip; held out in front, then brought onto
    // the side and gripping, at the pad's 30 reads a second: taken
    {
        hh::Holster hs;
        hh::HolsterInput in;
        in.allowed = true;
        in.tracked[0] = in.tracked[1] = true;
        in.dt = 1.0f / 30.0f;
        const Vec3 front{0.15f, -0.45f, -0.35f}, hip = hh::hip_offset(c, 1);
        CHECK(!hh::in_grab_zone(c, front, 1) && hh::in_grab_zone(c, hip, 1));  // (in front: off the body; the hip on it)
        in.hand[0] = {-0.35f, 0.3f, -0.55f};
        in.hand[1] = hip;
        for (int i = 0; i < 60; ++i) hs.update(in, c);  // (2 s resting at the side)
        in.grip[1] = true;
        hh::HolsterEvent e = hs.update(in, c);
        CHECK(hs.phase() != hh::Phase::Grabbed && e.refusedHand == 1 && std::strstr(e.refused, "no reach"));
        in.grip[1] = false;
        in.hand[1] = front;  // (out in front, where hands are held)
        for (int i = 0; i < 15; ++i) hs.update(in, c);
        e = hs.update(in, c);
        for (int i = 1; i <= 9; ++i) {  // (0.3 s onto the side)
            in.hand[1] = lerp(front, hip, float(i) / 9.0f);
            hs.update(in, c);
        }
        in.grip[1] = true;
        e = hs.update(in, c);
        CHECK(hs.phase() == hh::Phase::Grabbed && hs.hand() == 1 && e.refusedHand < 0);
        // (the headset, the misses: the hand on the body over a second, then moved 10 cm along it and gripping) taken;
        // a hand on the body moving 3 cm (at rest): not
        {
            hh::Holster m;
            hh::HolsterInput mi = in;
            mi.grip[1] = false;
            mi.hand[1] = hip;
            for (int i = 0; i < 75; ++i) m.update(mi, c);  // (2.5 s on the body)
            for (int i = 1; i <= 6; ++i) {
                mi.hand[1] = hip + Vec3{0, 0.10f * float(i) / 6.0f, 0};  // (up the side 10 cm)
                m.update(mi, c);
            }
            mi.grip[1] = true;
            m.update(mi, c);
            CHECK(m.phase() == hh::Phase::Grabbed);
            hh::Holster r;
            mi.grip[1] = false;
            mi.hand[1] = hip;
            for (int i = 0; i < 75; ++i) r.update(mi, c);
            mi.hand[1] = hip + Vec3{0, 0.03f, 0};
            r.update(mi, c);
            mi.grip[1] = true;
            const hh::HolsterEvent re = r.update(mi, c);
            CHECK(r.phase() != hh::Phase::Grabbed && re.refusedHand == 1);
        }
        // gripping in front, off the body: nothing (not even a refusal: not the GamePad's)
        hh::Holster f;
        hh::HolsterInput fi = in;
        fi.grip[1] = false;
        fi.hand[1] = front;
        f.update(fi, c);
        fi.grip[1] = true;
        e = f.update(fi, c);
        CHECK(f.phase() == hh::Phase::Holstered && e.refusedHand < 0);
    }
    // ---- 3d. (2026-11-23: "it should only function when god mode is on" in third person and the boat's views) the
    // views' own grip controls first: taken there only with the God Hands on; a draw under way when it stops being
    // allowed is let go
    {
        CHECK(hh::taken_in_view(false, false) && hh::taken_in_view(false, true));  // first person on foot
        CHECK(!hh::taken_in_view(true, false) && hh::taken_in_view(true, true));   // third person, the boat
        // (2026-11-25) the boat's Free Roam Camera takes it with the Cyclos Hands off too; third person still doesn't
        CHECK(hh::taken_in_view(true, false, true) && hh::taken_in_view(true, true, true));
        // (2026-11-25, "link can't pull out the tablet" in first person on the boat) first person on the boat takes it as
        // on land, the Cyclos Hands off (a reach first: a resting grip stays the boat's D-pad); third person still doesn't
        CHECK(hh::taken_in_view(true, false, false, true));
        CHECK(!hh::taken_in_view(true, false, false, false));
        // the sail and the tiller are no item in his hands while he sails; a boat weapon (bow, boomerang, hookshot) is,
        // and so is the cannon or the salvage arm (no sailing mode then)
        CHECK(hh::sail_in_hands(true, false));
        CHECK(!hh::sail_in_hands(true, true));
        CHECK(!hh::sail_in_hands(false, false));
        // (the headset, 2026-11-25: gripping for Link with the hands held low in front took the tablet: the seated lap is
        // where the hands point from) with the Cyclos Hands on, the lap doesn't count: the tablet is reached for on the
        // body, as standing in first person on land; seated with them off it does
        CHECK(hh::lap_counts(true, false));
        CHECK(!hh::lap_counts(true, true));
        CHECK(!hh::lap_counts(false, false));
        // the Cyclos Hands shown for the tablet: out of the holster in Free Roam play with the hands off; gone once put away
        CHECK(hh::hands_for_tablet(true, false, hh::Phase::Held) && hh::hands_for_tablet(true, false, hh::Phase::Drawing) &&
              hh::hands_for_tablet(true, false, hh::Phase::Grabbed) && hh::hands_for_tablet(true, false, hh::Phase::Returning));
        CHECK(!hh::hands_for_tablet(true, false, hh::Phase::Holstered) && !hh::hands_for_tablet(true, false, hh::Phase::Reaching));
        CHECK(!hh::hands_for_tablet(false, false, hh::Phase::Held));  // not outside the Free Roam Camera
        CHECK(!hh::hands_for_tablet(true, true, hh::Phase::Held));    // turned on: shown as the Cyclos Hands already
        // (2026-11-26, "King of Red Lion Boat View ... pull out the Tablet like in free roam boat view") both boat views
        // (update_handheld's boatView: boat_view_mode) take it with the Cyclos Hands off, the hands shown while it is out;
        // third person (grips its controls') doesn't
        for (ViewMode m : {ViewMode::FreeRoam, ViewMode::Neck}) {
            CHECK(hh::taken_in_view(true, false, boat_view_mode(m)));
            CHECK(hh::hands_for_tablet(boat_view_mode(m), false, hh::Phase::Held));
            CHECK(!hh::hands_for_tablet(boat_view_mode(m), false, hh::Phase::Holstered));
        }
        CHECK(!hh::taken_in_view(true, false, boat_view_mode(ViewMode::ThirdPerson)));
        CHECK(!hh::hands_for_tablet(boat_view_mode(ViewMode::ThirdPerson), false, hh::Phase::Held));
        hh::Holster hs;
        hh::HolsterInput in;
        in.allowed = false;
        in.tracked[0] = in.tracked[1] = true;
        in.dt = 1.0f / 30.0f;
        const Vec3 hip = hh::hip_offset(c, 1), away{0.35f, 0.3f, -0.55f};
        in.hand[0] = {-0.35f, 0.3f, -0.55f};
        in.hand[1] = away;
        hs.update(in, c);
        in.hand[1] = hip;
        hs.update(in, c);
        in.grip[1] = true;
        hs.update(in, c);
        CHECK(hs.phase() == hh::Phase::Holstered);  // a reach and grip, not allowed: nothing
        hh::Holster d;
        in.allowed = true;
        in.grip[1] = false;
        in.hand[1] = away;
        d.update(in, c);
        in.hand[1] = hip;
        d.update(in, c);
        in.grip[1] = true;
        d.update(in, c);
        CHECK(d.phase() == hh::Phase::Grabbed);
        in.allowed = false;  // (God Hands off mid-draw)
        const hh::HolsterEvent e = d.update(in, c);
        CHECK(e.cancelled && d.phase() == hh::Phase::Holstered);
    }
    // ---- 3e. (2026-11-23) pointing at the screen: the finger's line through its face, the hand near, in front
    {
        const hh::DeviceSize d = hh::device_size(c);
        const Pose screen{axis_angle({1, 0, 0}, -0.4f), {0.0f, 1.1f, -0.35f}};
        auto at = [&](Vec3 p) { return transform(screen, p); };
        auto dir = [&](Vec3 v) { return rotate(screen.orientation, normalize(v)); };
        CHECK(hh::finger_points_at(screen, d, at({0, 0, 0.15f}), dir({0, 0, -1}), false));            // straight at it
        CHECK(hh::finger_points_at(screen, d, at({0.05f, 0.02f, 0.10f}), dir({-0.3f, 0, -1}), false)); // at a part of it
        CHECK(!hh::finger_points_at(screen, d, at({0, 0, 0.15f}), dir({0, 1, 0}), false));            // along it, not at it
        CHECK(!hh::finger_points_at(screen, d, at({0, 0, 0.15f}), dir({0, 0, 1}), false));            // away from it
        CHECK(!hh::finger_points_at(screen, d, at({d.screenWidth, 0, 0.10f}), dir({0, 0, -1}), false));  // beside it
        CHECK(!hh::finger_points_at(screen, d, at({0, 0, 0.60f}), dir({0, 0, -1}), false));           // too far out
        CHECK(!hh::finger_points_at(screen, d, at({0, 0, -0.05f}), dir({0, 0, -1}), false));          // behind its face
        // 65 degrees off its face: not to start, but kept once pointing
        const Vec3 tilt{0, std::sin(65.0f * kPi / 180.0f), -std::cos(65.0f * kPi / 180.0f)};
        CHECK(!hh::finger_points_at(screen, d, at({0, -0.05f, 0.05f}), dir(tilt), false));
        CHECK(hh::finger_points_at(screen, d, at({0, -0.05f, 0.05f}), dir(tilt), true));
    }
    // ---- 3f. (2026-11-23: "Both fingers pointers need to be able to be used at the same time and just alternate based
    // off players hand rotation") the hand's turn picks the leading pointer; a touch goes on by the other while the
    // leading one has left the screen
    {
        const hh::DeviceSize d = hh::device_size(c);
        const Pose screen{Quat{}, {0, 1.1f, -0.35f}};
        auto at = [&](float x, float y, float z) { return transform(screen, {x, y, z}); };
        const float rel = 0.02f;
        const Vec3 handOn = at(0.02f, 0, 0.004f), handOff = at(0.02f, 0, 0.05f), tipOn = at(0.03f, 0.01f, 0.003f),
                   tipOff = at(0.03f, 0.01f, 0.06f), tipBeside = at(d.screenWidth, 0, 0.0f);
        using P = hh::Pointer;
        CHECK(hh::pick_pointer(screen, d, handOff, tipOff, false, false, rel) == P::Hand);   // not touching: the turn picks
        CHECK(hh::pick_pointer(screen, d, handOff, tipOff, true, false, rel) == P::Finger);
        CHECK(hh::pick_pointer(screen, d, handOn, tipOff, true, true, rel) == P::Hand);     // pointing, but the hand is on it
        CHECK(hh::pick_pointer(screen, d, handOff, tipOn, false, true, rel) == P::Finger);  // turned flat, the tip still on it
        CHECK(hh::pick_pointer(screen, d, handOn, tipOn, true, true, rel) == P::Finger);    // both on it: the turn's
        CHECK(hh::pick_pointer(screen, d, handOff, tipBeside, true, true, rel) == P::Finger);  // neither on it: the turn's (let go)
    }
    // ---- 4. thresholds: the grab zone (the whole body but the back of the shoulders, standing or sitting back), a
    // hand passing fast, a busy hand, a tiny pull
    {
        // on the body (2026-11-23: a real body's torso and hips, vr_handheld.h kBodyVolume, its skin kBodySkin): the
        // chest's front, the ribs at the side, the collarbone's front, the waist, the stomach, the hip, a hand at the
        // side of the hip, the thigh, the lower back; on either side
        const Vec3 inside[] = {{0.05f, -0.30f, -0.10f}, {0.24f, -0.30f, 0.0f}, {0.10f, -0.19f, -0.08f}, {0.20f, -0.55f, 0.0f},
                               {0.05f, -0.55f, -0.12f}, {0.20f, -0.62f, 0.02f}, {0.27f, -0.75f, 0.0f}, {0.20f, -0.88f, -0.05f},
                               {0.05f, -0.55f, 0.18f}};
        for (const Vec3& p : inside)
            for (int side : {-1, 1}) CHECK(hh::in_grab_zone(c, {p.x * float(side), p.y, p.z}, side));
        // off it: the hands held out in front (where they rest), out to the side past the body, the back of the shoulders
        // (the sword's draw, the item), above the collarbone, the head, in front of the face, below the knees
        CHECK(hh::in_grab_zone(c, {0.45f, -0.55f, 0.0f}, 1) && hh::in_grab_zone(c, {0.55f, -0.75f, 0.05f}, 1));  // (twice as wide)
        const Vec3 outside[] = {{0.15f, -0.45f, -0.35f}, {0.25f, -0.55f, -0.30f}, {0.05f, -0.30f, -0.25f}, {0.62f, -0.55f, 0.0f},
                                {0.15f, -0.08f, 0.12f}, {0.20f, -0.10f, 0.0f}, {0.0f, 0.0f, -0.10f}, {0.10f, -0.15f, -0.40f},
                                {0.20f, -1.10f, 0.0f}};
        for (const Vec3& p : outside) CHECK(!hh::in_grab_zone(c, p, 1));
        CHECK(!hh::in_grab_zone(c, {0.20f, -0.6f, 0.0f}, -1));
        // the middle line: either side's (the left is tried first), a hand a little over it only its own side's
        CHECK(hh::in_grab_zone(c, {0.0f, -0.4f, -0.1f}, -1) && hh::in_grab_zone(c, {0.0f, -0.4f, -0.1f}, 1));
        CHECK(!hh::in_grab_zone(c, {0.08f, -0.4f, -0.1f}, -1) && hh::in_grab_zone(c, {0.08f, -0.4f, -0.1f}, 1));
        // nowhere both the GamePad's and the sword's or the item's shoulder (entering): a 2 cm grid over the upper body
        {
            int both = 0, grid = 0;
            for (int ix = -25; ix <= 25; ++ix)
                for (int iy = -25; iy <= 5; ++iy)
                    for (int iz = -25; iz <= 25; ++iz) {
                        const Vec3 p{0.02f * float(ix), 0.02f * float(iy), 0.02f * float(iz)};
                        for (int side : {-1, 1}) {
                            ShoulderReach a, b;
                            if (hh::in_grab_zone(c, p, side) && (a.update(p, -1) || b.update(p, 1))) ++both;
                        }
                        ++grid;
                    }
            CHECK(both == 0 && grid > 10000);
        }
        // a bigger zone reaches further out; a smaller one less far
        hh::HandheldConfig big = c, small = c;
        big.zoneScale = 1.5f;
        small.zoneScale = 0.5f;
        CHECK(hh::in_grab_zone(big, {0.70f, -0.75f, 0.0f}, 1) && !hh::in_grab_zone(c, {0.70f, -0.75f, 0.0f}, 1));
        CHECK(!hh::in_grab_zone(small, {0.45f, -0.75f, 0.0f}, 1) && hh::in_grab_zone(c, {0.45f, -0.75f, 0.0f}, 1));
        hh::Holster hs;
        const Vec3 armpit{-0.20f, -0.26f, 0.0f}, seated{0.20f, -0.62f, 0.02f};  // (the hip: standing)
        CHECK(!hh_step(hs, c, 0, armpit, false, {2.0f, 0, 0}).reached);  // swinging past
        CHECK(!hh_step(hs, c, 0, armpit, false, {}, true).reached);      // busy (holding something)
        CHECK(hh_step(hs, c, 0, armpit, false).reached && hs.hip() == -1);  // just below the armpit
        // hysteresis: out again only past the zone's margin (a little past its outer side: still reaching); up into
        // the back of the shoulder: out at once (the sword's draw and the item's reach are there)
        {  // (moved straight there, not through the helper's arrival from in front)
            hh::HolsterInput m;
            m.allowed = true;
            m.tracked[0] = m.tracked[1] = true;
            m.dt = 1.0f / 90;
            m.hand[1] = {0.25f, 0.0f, -0.45f};
            m.hand[0] = {-0.58f, -0.26f, 0.0f};  // (just past the zone's side: within the margin)
            hs.update(m, c);
            CHECK(hs.phase() == hh::Phase::Reaching);
            m.hand[0] = {-0.62f, -0.26f, 0.0f};
            hs.update(m, c);
            CHECK(hs.phase() == hh::Phase::Holstered);
        }
        for (int i = 0; i < 40; ++i) hh_step(hs, c, 0, {-0.25f, 0.0f, -0.45f}, false);  // (the cooldown: none, never taken)
        CHECK(hh_step(hs, c, 0, armpit, false).reached);
        hh_step(hs, c, 0, armpit + Vec3{0, 0.06f, 0.02f}, false);
        CHECK(hs.phase() == hh::Phase::Holstered);
        // at the hip, taken with the right hand
        hh::Holster r;
        hh_step(r, c, 1, seated, false);
        hh_step(r, c, 1, seated, true);
        CHECK(r.phase() == hh::Phase::Grabbed && near(r.grab_point(), seated));
        bool drawn = false;
        for (int i = 1; i <= 10 && !drawn; ++i) drawn = hh_step(r, c, 1, seated + Vec3{0, 0.015f * i, -0.01f * i}, true).drawn;
        CHECK(drawn && r.held() && r.owns(1));
        // a small wiggle after the grab stays grabbed, not drawn (and the grip stays the game's)
        hh::Holster g;
        hh_step(g, c, 0, armpit, false);
        hh_step(g, c, 0, armpit, true);
        hh_step(g, c, 0, armpit + Vec3{0.003f, 0.003f, 0}, true);
        CHECK(g.phase() == hh::Phase::Grabbed && !g.owns(0));
        // the pull counts whichever way the hand goes (forward out of the side, too)
        hh_step(g, c, 0, armpit + Vec3{0, 0, -0.03f}, true);
        CHECK(g.phase() == hh::Phase::Drawing && g.owns(0));
        // higher sensitivity: a shorter pull draws it
        hh::HandheldConfig sens = c;
        sens.sensitivity = 2.0f;
        hh::Holster q;
        const Vec3 hip = hh::hip_offset(c, -1);
        hh_step(q, sens, 0, hip, false);
        hh_step(q, sens, 0, hip, true);
        CHECK(hh_step(q, sens, 0, hip + Vec3{0, 0.065f, 0}, true).drawn);
    }
    // the shoulders too (the God Hands' views): behind either shoulder takes it, and the whole body as in every other
    // view (2026-11-23: "let the players grab the tablet if they reach in on their own physical body too")
    {
        hh::HandheldConfig sh = c;
        sh.shoulders = true;
        for (int side : {-1, 1}) {
            const float x = 0.16f * float(side);
            CHECK(hh::in_grab_zone(sh, {x, -0.05f, 0.15f}, side));        // behind the shoulder
            CHECK(hh::in_grab_zone(sh, {x * 0.8f, 0.05f, 0.25f}, side));  // over it, reaching back
            CHECK(hh::in_grab_zone(sh, {0.22f * float(side), -0.62f, 0.02f}, side));  // the hip: the body's zone too
            for (const Vec3 p : {Vec3{x, -0.2f, -0.45f}, Vec3{0.3f * float(side), -0.4f, -0.1f}, Vec3{x, 0.3f, -0.2f}})
                CHECK(hh::in_grab_zone(sh, p, side) == hh::in_grab_zone(c, p, side));  // (elsewhere as the body's zone)
        }
        hh::Holster hs;
        CHECK(hh_step(hs, sh, 0, {-0.16f, -0.05f, 0.15f}, false).reached && hs.hip() == -1);
        hh_step(hs, sh, 0, {-0.16f, -0.05f, 0.15f}, true);
        bool drawn = false;
        for (int i = 1; i <= 12 && !drawn; ++i) drawn = hh_step(hs, sh, 0, {-0.16f, -0.05f, 0.15f - 0.02f * i}, true).drawn;
        CHECK(drawn && hs.held());  // pulled forward over the shoulder
    }
    // held rigidly once out: moving the head doesn't move the device; moving and turning the hand moves and turns it
    // with it, as one object; at the moment it comes out it is the readable pose
    {
        const Pose head0{Quat{}, {0, 1.6f, 0}};
        const Pose grip0{axis_angle({1, 0, 0}, -0.6f), {-0.15f, 1.25f, -0.35f}};
        const Pose readable = hh::held_pose(c, grip0, -1, head0);
        const Quat attach = hh::attach_rotation(grip0, readable);
        const Pose a0 = hh::attached_pose(c, grip0, -1, attach);
        CHECK(near(a0.position, readable.position, 1e-5f) && angle_between(a0.orientation, readable.orientation) < 1e-3f);
        // the head turns and moves side to side: hh::attached_pose doesn't depend on it at all; held_pose did
        const Pose head1{axis_angle({0, 1, 0}, 0.5f), {0.12f, 1.58f, 0.03f}};
        const Pose wobble = hh::held_pose(c, grip0, -1, head1);
        CHECK(length(wobble.position - readable.position) > 0.005f);  // (what moved the tablet before)
        // the hand moves 10 cm and turns 30 degrees: the device follows rigidly (its place against the hand unchanged)
        const Pose grip1{normalize(axis_angle({0, 1, 0}, 0.52f) * grip0.orientation), grip0.position + Vec3{0.1f, 0.02f, 0}};
        const Pose a1 = hh::attached_pose(c, grip1, -1, attach);
        CHECK(near(transform(inverse(grip1), a1.position), transform(inverse(grip0), a0.position), 1e-5f));
        CHECK(angle_between(normalize(conjugate(grip1.orientation) * a1.orientation),
                            normalize(conjugate(grip0.orientation) * a0.orientation)) < 1e-3f);
    }
    // ---- 5. the holster follows the body's turn; 6. stays with the head through locomotion
    {
        const Vec3 head{0.1f, 1.6f, -0.2f};
        for (float yaw : {0.0f, 1.0f, -2.5f}) {
            const Pose hp = hh::holster_pose(c, head, yaw, 1);
            // the hip, in the body frame, is the same whatever the turn
            CHECK(near(hh::body_from_tracking(head, yaw, hp.position), hh::hip_offset(c, 1), 1e-4f));
            // the right hip is on the body's right
            CHECK(dot(hp.position - head, rotate(yaw_quat(yaw), {1, 0, 0})) > 0.1f);
            // its screen faces out to that side
            CHECK(dot(rotate(hp.orientation, {0, 0, 1}), rotate(yaw_quat(yaw), {1, 0, 0})) > 0.8f);
        }
        // moving the head (walking in the room; artificial locomotion moves the world, not the tracking space) moves
        // the holster by as much: no drift
        const Pose a = hh::holster_pose(c, head, 0.4f, -1), b = hh::holster_pose(c, head + Vec3{0.5f, 0, -0.3f}, 0.4f, -1);
        CHECK(near(b.position - a.position, Vec3{0.5f, 0, -0.3f}, 1e-5f) && angle_between(a.orientation, b.orientation) < 1e-3f);
        // a hand at the hip in the room, with the body turned: found at the hip in the body frame
        const Vec3 handWorld = hh::tracking_from_body(head, 1.3f, hh::hip_offset(c, -1));
        CHECK(near(hh::body_from_tracking(head, 1.3f, handWorld), hh::hip_offset(c, -1), 1e-4f));
    }
    // smoothing: noise settles, a real move is followed without more lag than the noise band
    {
        hh::PoseSmoother sm;
        Pose t{Quat{}, {0, 1, 0}};
        sm.update(t, 0.011f);
        const Pose n = sm.update({Quat{}, {0.002f, 1, 0}}, 0.011f);
        CHECK(n.position.x > 0 && n.position.x < 0.002f);  // eased
        const Pose m = sm.update({Quat{}, {0.10f, 1, 0}}, 0.011f);
        CHECK(0.10f - m.position.x <= hh::PoseSmoother::kNoise + 1e-5f);  // followed at once, less the band
    }
    // ---- 8. screen coordinates
    {
        const hh::DeviceSize d = hh::device_size(c);
        float u, v;
        hh::screen_uv(d, 0, 0, u, v);
        CHECK(near(u, 0.5f) && near(v, 0.5f));
        hh::screen_uv(d, -d.screenWidth / 2, d.screenHeight / 2, u, v);
        CHECK(near(u, 0) && near(v, 0));  // top left
        hh::screen_uv(d, d.screenWidth / 2, -d.screenHeight / 2, u, v);
        CHECK(near(u, 1) && near(v, 1));  // bottom right
        int px, py;
        hh::uv_pixels(0.5f, 0.25f, px, py);
        CHECK(px == 427 && py == 120);
        hh::uv_pixels(1.0f, 1.0f, px, py);
        CHECK(px == 853 && py == 479);
        // through a turned, moved screen pose
        const Pose screen{axis_angle({0, 1, 0}, 0.7f) * axis_angle({1, 0, 0}, -0.5f), {0.2f, 1.1f, -0.4f}};
        const Vec3 local{0.03f, -0.02f, 0.004f};
        CHECK(near(hh::screen_local(screen, transform(screen, local)), local, 1e-5f));
    }
    // ---- 9. touch down and release; 10. dragging; 11. cancelled when tracking is lost
    {
        const hh::DeviceSize d = hh::device_size(c);
        const Pose screen{axis_angle({1, 0, 0}, -0.6f), {0, 1.1f, -0.35f}};
        auto at = [&](float x, float y, float z) { return transform(screen, {x, y, z}); };
        hh::Touch t;
        hh::TouchInput in;
        in.active = in.tracked = true;
        in.screen = screen;
        in.fingertip = at(0.02f, 0.01f, 0.04f);
        auto e = t.update(in, c);
        CHECK(e.hover && !e.touching && !e.down && near(e.distance, 0.04f, 1e-4f));
        in.fingertip = at(0.02f, 0.01f, 0.003f);
        e = t.update(in, c);
        CHECK(e.down && e.touching);
        float u, v;
        hh::screen_uv(d, 0.02f, 0.01f, u, v);
        CHECK(near(e.u, u) && near(e.v, v));
        // resting on it: within the release gap, still touching, no flicker
        in.fingertip = at(0.02f, 0.01f, 0.012f);
        e = t.update(in, c);
        CHECK(e.touching && !e.up && !e.down && !e.moved);
        // dragging across
        in.fingertip = at(-0.03f, -0.02f, 0.002f);
        e = t.update(in, c);
        CHECK(e.moved && e.touching && e.u < u && e.v > v);
        // lifted: let go
        in.fingertip = at(-0.03f, -0.02f, 0.03f);
        e = t.update(in, c);
        CHECK(e.up && !e.touching);
        // several taps in a row
        int downs = 0, ups = 0;
        for (int i = 0; i < 3; ++i) {
            in.fingertip = at(0.0f, 0.0f, 0.03f);
            ups += t.update(in, c).up;
            in.fingertip = at(0.0f, 0.0f, 0.001f);
            downs += t.update(in, c).down;
        }
        in.fingertip = at(0.0f, 0.0f, 0.03f);
        ups += t.update(in, c).up;
        CHECK(downs == 3 && ups == 3);
        // (2026-11-25, the owner: menu buttons too hard to press; 18 of 23 tries refused "from its side") entering from
        // the side touches, as does a finger already a little into the device; one far behind it (past kNewThrough)
        // doesn't begin one
        in.fingertip = at(d.screenWidth, 0, 0.002f);
        t.update(in, c);
        in.fingertip = at(0, 0, 0.002f);
        CHECK(t.update(in, c).down);
        in.fingertip = at(0, 0, 0.05f);
        CHECK(t.update(in, c).up);
        in.fingertip = at(0, 0, -0.03f);
        CHECK(t.update(in, c).down);
        in.fingertip = at(0, 0, 0.05f);
        CHECK(t.update(in, c).up);
        in.fingertip = at(0, 0, -0.10f);
        CHECK(!t.update(in, c).down);
        in.fingertip = at(0, 0, 0.05f);
        t.update(in, c);
        // just past the screen's edge (within kEdge): a touch at the edge (its buttons)
        {
            hh::Touch g;
            in.fingertip = at(0, d.screenHeight * 0.5f + 0.008f, 0.03f);
            g.update(in, c);
            in.fingertip = at(0, d.screenHeight * 0.5f + 0.008f, 0.002f);
            const auto ge = g.update(in, c);
            CHECK(ge.down && near(ge.v, 0.0f));
        }
        {
            // (2026-11-24, the Save plate at the screen's top) a quick poke near the top edge: the read before beyond the
            // edge's margin, in front; it crossed the press depth over the screen, so it touches, where it crossed
            const float hy = d.screenHeight * 0.5f;
            hh::Touch q;
            in.fingertip = at(0, hy + 0.02f, 0.05f);
            q.update(in, c);
            in.fingertip = at(0, hy - 0.03f, -0.01f);
            e = q.update(in, c);
            CHECK(e.down && e.touching && e.v > 0.0f && e.v < 0.3f);
            // (since 2026-11-25) crossing it beyond the edge and sliding on touches too
            hh::Touch b;
            in.fingertip = at(0, hy + 0.04f, 0.02f);
            b.update(in, c);
            in.fingertip = at(0, hy - 0.002f, -0.005f);
            CHECK(b.update(in, c).down);
            // (the same day's log: 9 of 10 refused the read after the lead went to the hand's point) the point fed in
            // switched from one that went past the screen's edge to one coming down over it: its own way in counts
            hh::Touch r;
            in.fingertip = at(0, hy + 0.03f, 0.004f);   // the finger's tip: off the screen's top, at the press depth
            r.update(in, c);
            r.rebase(screen, at(0, 0.0f, 0.03f), c);    // the hand's point at that read: over the screen, in front
            in.fingertip = at(0, 0.0f, -0.012f);        // the hand's point now: through the screen
            CHECK(r.update(in, c).down);
            // (since 2026-11-25) without the switch a finger off the edge at the press depth sliding in touches too
            hh::Touch n;
            in.fingertip = at(0, hy + 0.03f, 0.004f);
            n.update(in, c);
            in.fingertip = at(0, 0.0f, 0.004f);
            CHECK(n.update(in, c).down);
            hh::Touch w;  // (used below)
            // (the Save plate: taps that reached the game slid 10 to 31 px) a tap shaking 3 mm and lifting 4 mm aside
            // stays where it went down until it is let go
            hh::Touch j;
            in.fingertip = at(0.01f, hy - 0.006f, 0.03f);
            j.update(in, c);
            in.fingertip = at(0.01f, hy - 0.006f, 0.002f);
            const auto jd = j.update(in, c);
            CHECK(jd.down);
            bool still = true;
            for (Vec3 q : {Vec3{0.013f, hy - 0.004f, 0.0f}, Vec3{0.008f, hy - 0.008f, -0.004f}, Vec3{0.014f, hy - 0.006f, 0.008f}}) {
                in.fingertip = at(q.x, q.y, q.z);
                const auto je = j.update(in, c);
                still = still && je.touching && !je.moved && near(je.u, jd.u) && near(je.v, jd.v);
            }
            CHECK(still);
            in.fingertip = at(0.014f, hy - 0.006f, 0.03f);
            const auto ju = j.update(in, c);
            CHECK(ju.up && !ju.touching);  // (the game saw it last at the down: the release itself carries no place to it)
            // a drag past it follows the finger
            in.fingertip = at(0.0f, 0.0f, 0.03f);
            j.update(in, c);
            in.fingertip = at(0.0f, 0.0f, 0.002f);
            CHECK(j.update(in, c).down);
            in.fingertip = at(0.02f, 0.0f, 0.002f);
            const auto jm = j.update(in, c);
            CHECK(jm.moved && jm.u > 0.6f);
            in.fingertip = at(0.025f, 0.0f, 0.002f);
            CHECK(j.update(in, c).moved);  // (then every move, not a slop again)
            // the point switching mid-touch (7 cm apart): no jump
            hh::Touch k;
            in.fingertip = at(0.0f, 0.0f, 0.03f);
            k.update(in, c);
            in.fingertip = at(0.0f, 0.0f, 0.002f);
            const auto kd = k.update(in, c);
            k.rebase(screen, at(0.0f, -0.07f, 0.0f), c);  // the other point at the last read
            in.fingertip = at(0.0f, -0.07f, 0.0f);
            const auto ke = k.update(in, c);
            CHECK(ke.touching && !ke.up && !ke.moved && near(ke.u, kd.u) && near(ke.v, kd.v));
            in.fingertip = at(0.03f, -0.07f, 0.0f);       // then dragging with it moves from where the touch was
            const auto kf = k.update(in, c);
            CHECK(kf.touching && kf.moved && kf.u > kd.u && near(kf.v, kd.v, 0.01f));
        }
        // sliding off the edge lets go; a finger pushed through the device lets go
        in.fingertip = at(0, 0, 0.03f);
        t.update(in, c);
        in.fingertip = at(0, 0, 0.002f);
        CHECK(t.update(in, c).down);
        in.fingertip = at(d.screenWidth / 2 + 0.02f, 0, 0.002f);
        CHECK(t.update(in, c).up);
        in.fingertip = at(0, 0, 0.03f);
        t.update(in, c);
        in.fingertip = at(0, 0, 0.002f);
        CHECK(t.update(in, c).down);
        // (2026-11-21, a player's log: every touch let go at once, the finger through the device at 5 cm) 6 cm behind the
        // screen still touches; past the whole hand (15 cm) it lets go
        in.fingertip = at(0, 0, -0.06f);
        e = t.update(in, c);
        CHECK(e.touching && !e.up);
        in.fingertip = at(0, 0, -0.16f);
        CHECK(t.update(in, c).up);
        // the player's poke: the finger at 1 m/s straight through the screen, 90 updates a second. It touches, stays
        // down at least Touch::kMinHold (the game reads touch 30 times a second), and lets go once, where it touched
        {
            hh::Touch q;
            hh::TouchInput pin = in;
            pin.dt = 1.0f / 90.0f;
            pin.fingertip = at(0.01f, 0.0f, 0.05f);
            q.update(pin, c);  // (in front first)
            int downs = 0, ups = 0;
            float downAt = -1, upAt = -1, upU = -1;
            for (int i = 0; i < 40; ++i) {
                pin.fingertip = at(0.01f, 0.0f, 0.04f - 0.0111f * float(i + 1));  // 1.11 cm a frame
                const auto ev = q.update(pin, c);
                if (ev.down) ++downs, downAt = float(i) * pin.dt;
                if (ev.up) ++ups, upAt = float(i) * pin.dt, upU = ev.u;
            }
            float u0, v0;
            hh::screen_uv(d, 0.01f, 0.0f, u0, v0);
            CHECK(downs == 1 && ups == 1 && upAt - downAt >= hh::Touch::kMinHold - 1e-4f && near(upU, u0, 1e-3f));
            // a quick tap (in and out in 2 frames) is held for kMinHold too, then let go
            hh::Touch r;
            pin.fingertip = at(0, 0, 0.05f);
            r.update(pin, c);
            pin.fingertip = at(0, 0, 0.002f);
            CHECK(r.update(pin, c).down);
            pin.fingertip = at(0, 0, 0.05f);
            int held = 0;
            bool upSeen = false;
            for (int i = 0; i < 20 && !upSeen; ++i) {
                const auto ev = r.update(pin, c);
                upSeen = ev.up;
                if (!ev.up && ev.touching) ++held;
            }
            CHECK(upSeen && held >= 7 && held <= 10);  // (0.1 s at 90 a second: about 9 updates)
            // a touch held and then lifted after the minimum: let go at once
            hh::Touch w;
            pin.fingertip = at(0, 0, 0.05f);
            w.update(pin, c);
            pin.fingertip = at(0, 0, 0.002f);
            w.update(pin, c);
            for (int i = 0; i < 20; ++i) CHECK(w.update(pin, c).touching);
            pin.fingertip = at(0, 0, 0.05f);
            CHECK(w.update(pin, c).up);
        }
        // tracking lost mid-touch: let go at once, and no touch until the finger is seen in front again
        in.fingertip = at(0, 0, 0.03f);
        t.update(in, c);
        in.fingertip = at(0, 0, 0.002f);
        CHECK(t.update(in, c).down);
        in.tracked = false;
        e = t.update(in, c);
        CHECK(e.up && !e.touching);
        in.tracked = true;
        CHECK(!t.update(in, c).down);  // (still there: not a second touch until the finger has left the screen)
        in.fingertip = at(0, 0, 0.03f);
        t.update(in, c);
        in.fingertip = at(0, 0, 0.002f);
        CHECK(t.update(in, c).down);   // (left and back: a touch)
        in.fingertip = at(0, 0, 0.03f);
        t.update(in, c);
        // the device put away / touch turned off mid-touch: let go
        in.fingertip = at(0, 0, 0.03f);
        t.update(in, c);
        in.fingertip = at(0, 0, 0.002f);
        CHECK(t.update(in, c).down);
        in.active = false;
        CHECK(t.update(in, c).up);
        in.active = true;
        hh::HandheldConfig off = c;
        off.touch = false;
        in.fingertip = at(0, 0, 0.03f);
        t.update(in, c);
        in.fingertip = at(0, 0, 0.002f);
        CHECK(t.update(in, c).down);
        CHECK(t.update(in, off).up && !t.touching());
        // cancel() (a menu took the screen): reports a touch let go
        in.fingertip = at(0, 0, 0.03f);
        t.update(in, c);
        in.fingertip = at(0, 0, 0.002f);
        t.update(in, c);
        CHECK(t.cancel() && !t.touching() && !t.cancel());
        // the fingertip from either hand's controller: forward of the fist, mirrored across
        const Pose g{Quat{}, {0, 1, 0}};
        const Vec3 fl = hh::fingertip_point(c, g, -1), fr = hh::fingertip_point(c, g, 1);
        CHECK(fl.z < 1.0f && fr.z < 0 && near(fl.y, fr.y) && near(fl.x, -fr.x));
    }
    // ---- 12. putting it away (2026-11-23, the headset: "I also can't put it away at all ... not rumbling or being
    // indicated anywhere on my body"): the holding hand back anywhere on the body (either side: the hip, the waist, the
    // chest), its grip pressed there. Ready only once the hand has left the body since it came out; nothing by a timer;
    // off the body again: still held; the lap never (seated reading)
    for (int side : {-1, 1})
        for (const Vec3 spot : {Vec3{0.20f, -0.57f, 0.02f}, Vec3{0.24f, -0.30f, 0.0f}, Vec3{0.05f, -0.55f, -0.12f}}) {
            const Vec3 onBody{spot.x * float(side), spot.y, spot.z};
            hh::Holster hs;
            hh_draw(hs, c, 1, 1);
            CHECK(hs.held());
            const Vec3 front{0.15f, -0.35f, -0.40f};  // (held out in front, reading it)
            // still on the body where it came out: not ready yet (no buzz at the pull)
            for (int i = 0; i < 10; ++i) CHECK(!hh_step(hs, c, 1, onBody, false).aligned);
            CHECK(hs.phase() == hh::Phase::Held);
            hh_step(hs, c, 1, front, false);
            CHECK(hs.phase() == hh::Phase::Held);
            auto e = hh_step(hs, c, 1, onBody, false);
            CHECK(e.aligned && hs.phase() == hh::Phase::Returning);
            // taken off the body again before the grip: still held
            hh_step(hs, c, 1, front, false);
            CHECK(hs.phase() == hh::Phase::Held);
            // resting on the body for 3 s: ready, never put away by itself
            for (int i = 0; i < 270; ++i) CHECK(!hh_step(hs, c, 1, onBody, false).holstered);
            CHECK(hs.phase() == hh::Phase::Returning);
            // the grip there puts it away
            CHECK(hh_step(hs, c, 1, onBody, true).holstered && hs.phase() == hh::Phase::Holstered && !hs.owns(1));
        }
    // seated (2026-11-23, the headset: "trouble reaching for the tablet and taking it out when seated"): a hand reaching
    // down from in front onto the lap, either hand, either thigh, the grip, a 4 cm pull: out. Standing, the same reach is
    // a hand held out in front: nothing. A hand resting on the lap and gripping: nothing (no reach)
    for (int h = 0; h < 2; ++h)
        for (const Vec3 spot : {Vec3{0.12f, -0.62f, -0.30f}, Vec3{0.25f, -0.70f, -0.20f}, Vec3{0.05f, -0.58f, -0.45f}}) {
            const float sx = h ? 1.0f : -1.0f;
            const Vec3 lap{spot.x * sx, spot.y, spot.z};
            for (bool sit : {true, false}) {
                hh::HandheldConfig cfg = c;
                cfg.lap = sit;
                hh::Holster hs;
                for (int i = 0; i < 30; ++i) hh_step(hs, cfg, h, lap + Vec3{0, 0.30f, -0.05f}, false);  // (in front, chest high)
                for (int i = 1; i <= 10; ++i) hh_step(hs, cfg, h, lap + Vec3{0, 0.03f * float(10 - i), -0.005f * float(10 - i)}, false);
                hh_step(hs, cfg, h, lap, true);
                CHECK((hs.phase() == hh::Phase::Grabbed) == sit);
                bool drawn = false;
                for (int i = 1; i <= 8 && !drawn; ++i) drawn = hh_step(hs, cfg, h, lap + Vec3{0, 0.01f * float(i), -0.004f * float(i)}, true).drawn;
                CHECK(drawn == sit && hs.held() == sit);
            }
            // resting on the lap for 3 s, then the grip: nothing
            hh::HandheldConfig cfg = c;
            cfg.lap = true;
            hh::Holster rest;
            hh::HolsterInput in;
            in.allowed = true;
            in.tracked[0] = in.tracked[1] = true;
            in.dt = 1.0f / 90;
            in.hand[1 - h] = {0.0f, 0.0f, -0.45f};
            in.hand[h] = lap;
            for (int i = 0; i < 270; ++i) rest.update(in, cfg);
            in.grip[h] = true;
            rest.update(in, cfg);
            CHECK(rest.phase() == hh::Phase::Holstered);
        }
    // seated, the lap takes it out but never puts it back (reading it low in the lap)
    {
        hh::HandheldConfig seated = c;
        seated.lap = true;
        const Vec3 lap{0.12f, -0.62f, -0.30f};
        CHECK(hh::in_grab_zone(seated, lap, 1) && !hh::in_grab_zone(c, lap, 1));
        CHECK(!hh::in_grab_zone(seated, lap, 1, 0.0f, false));
        hh::Holster hs;
        hh_draw(hs, seated, 1, 1);
        hh_step(hs, seated, 1, {0.15f, -0.35f, -0.40f}, false);
        for (int i = 0; i < 90; ++i) CHECK(!hh_step(hs, seated, 1, lap, false).aligned);
        CHECK(!hh_step(hs, seated, 1, lap, true).holstered && hs.phase() == hh::Phase::Held);
    }
    {
        hh::Holster hs;
        hh_draw(hs, c, 0, -1);
        hh::HolsterInput in;
        in.allowed = true;
        in.dismiss = true;
        CHECK(hs.update(in, c).holstered && hs.phase() == hh::Phase::Holstered);
        // (2026-11-24, the owner: "if the tablet is in the players hand and the player uses and item, weapon or sword, the
        // tablet should disappear out of the players hand") put away at once with its own reason; out of the hand only
        // (not while put away or reaching), not in the Free Roam Camera (Link holds the sail there, the God Hands use it)
        {
            hh::Holster held;
            hh_draw(held, c, 0, -1);
            hh::HolsterInput away;
            away.allowed = true;
            away.dismiss = true;
            away.dismissWhy = "Link took out the sword";
            const hh::HolsterEvent ev = held.update(away, c);
            CHECK(ev.holstered && held.phase() == hh::Phase::Holstered && std::string(ev.why) == "Link took out the sword");
            using P = hh::Phase;
            for (P p : {P::Grabbed, P::Drawing, P::Held, P::Returning}) {
                CHECK(hh::put_away_for_link_item(true, false, false, p));   // an item or a weapon in his hand
                CHECK(hh::put_away_for_link_item(false, true, false, p));   // the sword out
                CHECK(!hh::put_away_for_link_item(false, false, false, p)); // empty hands: stays
                CHECK(!hh::put_away_for_link_item(true, true, true, p));    // the Free Roam Camera: stays
            }
            CHECK(!hh::put_away_for_link_item(true, true, false, P::Holstered));
            CHECK(!hh::put_away_for_link_item(true, true, false, P::Reaching));
        }
        // and summoned into a chosen hand without the holster
        hh::HandheldConfig noHolster = c;
        noHolster.holster = false;
        for (int i = 0; i < 40; ++i) {
            hh::HolsterInput idle;
            idle.dt = 1.0f / 90;
            hs.update(idle, noHolster);
        }
        in = {};
        in.allowed = true;
        in.summon = true;
        in.summonHand = 1;
        CHECK(hs.update(in, noHolster).drawn && hs.held() && hs.hand() == 1);
        // with the holster off, a hand at the hip does nothing
        hh::Holster h2;
        CHECK(!hh_step(h2, noHolster, 0, hh::hip_offset(c, -1), false).reached);
    }
    // ---- 13. conflicts: only the holding hand's actions are taken; a busy hand can't start a draw; the other hand
    // stays free for the touch screen
    {
        hh::Holster hs;
        hh_draw(hs, c, 1, 1);
        CHECK(hs.owns(1) && !hs.owns(0));
        hh::Holster b;
        CHECK(!hh_step(b, c, 1, hh::hip_offset(c, 1), true, {}, true).reached);
        CHECK(b.phase() == hh::Phase::Holstered && !b.owns(1));
    }
    // the settings: handheld by default, saved and read back, three-number values, the old default migrated
    {
        Config d;
        CHECK(d.gamepadScreen == GamePadScreen::Handheld && handheld_config(d).enabled);
        Config m = d;
        m.gamepadScreen = GamePadScreen::Menus;
        CHECK(!handheld_config(m).enabled);  // another GamePad screen choice: no handheld
        Config e = d;
        {  // the tablet 25% larger by default (the owner, 2026-11-26), F1's Handheld size still sets it
            const Config def;
            const hh::HandheldConfig h = handheld_config(def);
            CHECK(near(def.gamepadScale, 1.25f) && near(h.scale, 1.25f));
            CHECK(near(hh::device_size(h).width, hh::DeviceSize{}.width * 1.25f));
            CHECK(near(hh::device_size(h).screenWidth, hh::DeviceSize{}.screenWidth * 1.25f));
        }
        e.gamepadScale = 1.3f;
        e.gamepadLeftHip[1] = -0.7f;
        e.gamepadGripOffset[0] = 0.09f;
        e.gamepadTouch = false;
        const Config r = from_saved(to_kv(e));
        CHECK(r.gamepadScreen == GamePadScreen::Handheld && near(r.gamepadScale, 1.3f) && near(r.gamepadLeftHip[1], -0.7f));
        CHECK(near(r.gamepadGripOffset[0], 0.09f) && !r.gamepadTouch);
        const hh::HandheldConfig h = handheld_config(r);
        CHECK(near(h.leftHip.y, -0.7f) && near(h.scale, 1.3f) && !h.touch);
        Config v;
        CHECK(from_kv(v, "vr.gamepad.holster.rightOffset", "0.25,-0.5,0.05") && near(v.gamepadRightHip[2], 0.05f));
        CHECK(!from_kv(v, "vr.gamepad.holster.rightOffset", "0.25,-0.5") && near(v.gamepadRightHip[0], 0.25f));
        CHECK(from_kv(v, "vr.gamepad.gripOffset", "5,0,0") && near(v.gamepadGripOffset[0], 0.3f));  // clamped
        CHECK(from_kv(v, "vr.gamepad.scale", "7") && near(v.gamepadScale, 1.6f));
        // format 29's saved "menus" (the old default) takes the handheld; "always" chosen stays
        Config old = from_saved({{"vr.format", "29"}, {"vr.gamepadScreen", "menus"}});
        CHECK(old.gamepadScreen == GamePadScreen::Handheld);
        old = from_saved({{"vr.format", "29"}, {"vr.gamepadScreen", "always"}});
        CHECK(old.gamepadScreen == GamePadScreen::Always);
        old = from_saved({{"vr.format", "30"}, {"vr.gamepadScreen", "menus"}});
        CHECK(old.gamepadScreen == GamePadScreen::Menus);  // chosen after the change: kept
    }
    // the mesh (the owner's mockup, 2026-11-21): every triangle wound counter-clockwise from outside (its winding's
    // normal agrees with its own normal and points away from its part's centre), the parts in order, the screen's
    // picture the right way up, the raised parts on the face, inside the slab and off the screen
    {
        const hh::DeviceSize d;
        const hh::FaceLayout f;
        const hh::Mesh m = hh::build_mesh(d, f);
        CHECK(m.v.size() % 3 == 0 && m.v.size() < 6000);
        CHECK(m.slab.first == 0 && m.screen.first == m.slab.first + m.slab.count);
        CHECK(m.raised.size() == 12);  // (4 bezel bars, 2 D-pad bars, X Y A B, START, SELECT)
        CHECK(m.raised.front().first == m.screen.first + m.screen.count);
        CHECK(int(m.v.size()) == m.raised.back().first + m.raised.back().count);
        std::vector<const hh::MeshPart*> parts{&m.slab};
        for (const auto& r : m.raised) parts.push_back(&r);
        int wrong = 0, inward = 0;
        for (const hh::MeshPart* part : parts)
            for (int i = part->first; i < part->first + part->count; i += 3) {
                const Vec3 w = cross(m.v[i + 1].p - m.v[i].p, m.v[i + 2].p - m.v[i].p);
                if (length(w) < 1e-12f) continue;
                if (dot(w, m.v[i].n) <= 0) ++wrong;
                const Vec3 mid = (m.v[i].p + m.v[i + 1].p + m.v[i + 2].p) * (1.0f / 3);
                if (dot(mid - part->centre, m.v[i].n) <= 0) ++inward;
            }
        CHECK(wrong == 0 && inward == 0);
        // the screen faces +Z, its top left is u, v = 0 at -X, +Y
        for (int i = m.screen.first; i < m.screen.first + m.screen.count; i += 3)
            CHECK(dot(cross(m.v[i + 1].p - m.v[i].p, m.v[i + 2].p - m.v[i].p), Vec3{0, 0, 1}) > 0);
        bool topLeft = false;
        for (int i = m.screen.first; i < m.screen.first + m.screen.count; ++i)
            if (m.v[i].material == hh::kScreen && m.v[i].u == 0 && m.v[i].v == 0) topLeft = m.v[i].p.x < 0 && m.v[i].p.y > 0;
        CHECK(topLeft);
        // the raised parts: standing on the face (0 .. a few mm), inside the slab's outline, none over the screen
        int outside = 0, overScreen = 0, offFace = 0;
        for (const auto& r : m.raised)
            for (int i = r.first; i < r.first + r.count; ++i) {
                const Vec3& p = m.v[i].p;
                if (std::fabs(p.x) > d.width * 0.5f - f.trim || std::fabs(p.y) > d.height * 0.5f - f.trim) ++outside;
                if (std::fabs(p.x) < d.screenWidth * 0.5f && std::fabs(p.y) < d.screenHeight * 0.5f) ++overScreen;
                if (p.z < -1e-6f || p.z > 0.004f) ++offFace;
            }
        CHECK(outside == 0 && overScreen == 0 && offFace == 0);
        // the bezel round the screen with the dark band between them; the side columns clear of the bezel
        CHECK(hh::bezel_half_width(d, f) > d.screenWidth * 0.5f + f.border && hh::bezel_half_width(d, f) < f.columnX - f.dpadSize * 0.5f);
        CHECK(f.columnX + f.buttonSpacing + f.buttonRadius < d.width * 0.5f - f.trim);
    }
    // the face's picture (vr_handheld_skin.h): its size in the slab's proportion, brass on the bezel (its alpha), wood
    // where nothing is painted, the screen's band dark; painted without a font too
    {
        const hh::DeviceSize d;
        const hh::FaceLayout f;
        const hh::Skin sk = hh::paint_skin(512, nullptr, d, f);
        CHECK(sk.width == 512 && sk.height == int(std::lround(d.height * 512.0f / d.width)) &&
              sk.rgba.size() == size_t(sk.width) * sk.height * 4);
        auto at = [&](float x, float y) {
            const int px = std::clamp(int((x + d.width * 0.5f) / d.width * float(sk.width)), 0, sk.width - 1);
            const int py = std::clamp(int((d.height * 0.5f - y) / d.height * float(sk.height)), 0, sk.height - 1);
            return &sk.rgba[(size_t(py) * sk.width + px) * 4];
        };
        const uint8_t* bezel = at(hh::bezel_half_width(d, f) - f.bezel * 0.5f, 0.0f);
        CHECK(bezel[3] > 200 && bezel[0] > bezel[2] + 40);  // (brass: shines, gold)
        const uint8_t* wood = at(-0.098f, 0.018f);          // (left column, between the plaque and the D-pad)
        CHECK(wood[3] < 20 && wood[0] > wood[2] && wood[0] < 140);
        const uint8_t* band = at(0.0f, d.screenHeight * 0.5f + f.border * 0.5f);
        CHECK(band[0] < 50 && band[1] < 50 && band[2] < 50 && band[3] < 20);
    }
    // the touch screen's states, the finger's size, the contact distance and the offset
    {
        const Pose screen{axis_angle({1, 0, 0}, -0.4f), {0, 1.1f, -0.35f}};
        auto at = [&](float x, float y, float z) { return transform(screen, {x, y, z}); };
        hh::Touch t;
        hh::TouchInput in;
        in.active = in.tracked = true;
        in.screen = screen;
        auto step = [&](float x, float y, float z, const hh::HandheldConfig& cfg) {
            in.fingertip = at(x, y, z);
            return t.update(in, cfg);
        };
        CHECK(step(0, 0, 0.2f, c).state == hh::TouchState::Idle);          // far away
        CHECK(step(0, 0, 0.04f, c).state == hh::TouchState::Hovering);     // near, over it
        CHECK(step(0.07f, 0.04f, 0.04f, c).state == hh::TouchState::Hovering);
        CHECK(step(0.15f, 0.0f, 0.04f, c).state == hh::TouchState::Idle);  // beside it, not over it
        step(0, 0, 0.04f, c);
        auto e = step(0, 0, 0.005f, c);
        CHECK(e.state == hh::TouchState::Touching && e.down);
        CHECK(step(0, 0, 0.004f, c).state == hh::TouchState::Touching);    // still: touching
        e = step(0.02f, 0, 0.004f, c);
        CHECK(e.state == hh::TouchState::Dragging && e.moved);
        CHECK(step(0.02f, 0, 0.004f, c).state == hh::TouchState::Dragging);  // stays dragging once moved
        e = step(0.02f, 0, 0.03f, c);
        CHECK(e.state == hh::TouchState::Releasing && e.up && e.u > 0.5f);  // where it let go
        CHECK(step(0.02f, 0, 0.03f, c).state == hh::TouchState::Hovering);
        // a bigger finger touches from further out; a contact distance does too; less sensitivity needs nearer
        hh::HandheldConfig big = c;
        big.fingerRadius = 0.012f;
        step(0, 0, 0.04f, big);
        CHECK(step(0, 0, 0.011f, big).down);
        step(0, 0, 0.05f, big);
        hh::HandheldConfig dull = c;
        dull.touchSensitivity = 0.5f;
        step(0, 0, 0.04f, dull);
        CHECK(!step(0, 0, 0.005f, dull).down && step(0, 0, 0.0025f, dull).down);
        step(0, 0, 0.05f, c);
        // the offset moves where the touch lands: 1 cm to the right
        hh::HandheldConfig off = c;
        off.touchOffset = {0.01f, 0, 0};
        step(0, 0, 0.04f, off);
        e = step(0, 0, 0.004f, off);
        const hh::DeviceSize d = hh::device_size(c);
        CHECK(e.down && near(e.u, 0.5f + 0.01f / d.screenWidth, 1e-3f));
        step(0, 0, 0.05f, c);
        // the free hand: the one not holding it (switching hands switches it)
        CHECK(hh::touch_hand(0) == 1 && hh::touch_hand(1) == 0 && hh::touch_hand(-1) == -1);
    }
    // the coordinates all the way: the finger on the screen -> 0..1 -> the touch panel's raw values (VPADRead) -> the
    // screen pixels the game's calibration gives it (VPADGetTPCalibratedPoint: 1280 x 720; Ex: 854 x 480 too). The
    // corners, the centre, the edges' middles: what is under the finger is what the game is told
    {
        const hh::DeviceSize d = hh::device_size(c);
        const Pose screen{axis_angle({0, 1, 0}, 0.5f) * axis_angle({1, 0, 0}, -0.7f), {0.1f, 1.2f, -0.3f}};
        struct P { float x, y; int px, py; };  // across the screen (fractions of its half sizes), the expected pixel
        const P points[] = {{-1, 1, 0, 0}, {1, 1, 1280, 0}, {-1, -1, 0, 720}, {1, -1, 1280, 720}, {0, 0, 640, 360},
                            {0, 1, 640, 0}, {0, -1, 640, 720}, {-1, 0, 0, 360}, {1, 0, 1280, 360}, {-0.5f, 0.5f, 320, 180}};
        int bad = 0;
        for (const P& q : points) {
            hh::Touch t;
            hh::TouchInput in;
            in.active = in.tracked = true;
            in.screen = screen;
            // a point just inside the edge (exactly on it is outside the screen's touch)
            const float x = q.x * d.screenWidth * 0.5f * 0.9999f, y = q.y * d.screenHeight * 0.5f * 0.9999f;
            in.fingertip = transform(screen, {x, y, 0.03f});
            t.update(in, c);
            in.fingertip = transform(screen, {x, y, 0.002f});
            const hh::TouchEvent e = t.update(in, c);
            uint16_t rx, ry, sx, sy;
            vpad_touch::raw_from_uv(e.u, e.v, rx, ry);
            vpad_touch::screen_from_raw(rx, ry, 1280, 720, sx, sy);
            if (!e.down || std::abs(int(sx) - q.px) > 2 || std::abs(int(sy) - q.py) > 2) {
                std::fprintf(stderr, "touch at %.2f,%.2f: down %d, pixel %u,%u (wanted %d,%d)\n", double(q.x), double(q.y),
                             int(e.down), sx, sy, q.px, q.py);
                ++bad;
            }
            vpad_touch::screen_from_raw(rx, ry, 854, 480, sx, sy);
            if (std::abs(int(sx) - q.px * 854 / 1280) > 2 || std::abs(int(sy) - q.py * 480 / 720) > 2) ++bad;
        }
        CHECK(bad == 0);
        // the raw values' range, as the hardware's: left 92, right 3975; top 3841, bottom 147
        uint16_t rx, ry;
        vpad_touch::raw_from_uv(0, 0, rx, ry);
        CHECK(rx == 92 && ry == 3841);
        vpad_touch::raw_from_uv(1, 1, rx, ry);
        CHECK(rx == 3975 && ry == 147);
    }
    // put away while touching: the touch is let go that update (the game sees the finger lift), and the hand switched
    {
        const Pose screen{Quat{}, {0, 1.1f, -0.35f}};
        hh::Touch t;
        hh::TouchInput in;
        in.active = in.tracked = true;
        in.screen = screen;
        in.fingertip = transform(screen, {0, 0, 0.03f});
        t.update(in, c);
        in.fingertip = transform(screen, {0, 0, 0.002f});
        CHECK(t.update(in, c).down);
        in.active = false;  // (update_handheld: active only while held)
        const hh::TouchEvent e = t.update(in, c);
        CHECK(e.up && e.state == hh::TouchState::Releasing && !t.touching());
        CHECK(t.update(in, c).state == hh::TouchState::Idle);
    }
    // (the touch audit, 2026-11-22) a finger coming down onto the screen while moving across it goes down where it met
    // the surface, between the two reads, not at the read after (11 of 27 touches in a headset run went down in the
    // screen's top quarter)
    {
        const Pose screen{axis_angle({1, 0, 0}, -0.4f), {0, 1.1f, -0.35f}};
        hh::Touch t;
        hh::TouchInput in;
        in.active = in.tracked = true;
        in.screen = screen;
        const float press = (c.touchContact + c.fingerRadius) * c.touchSensitivity;
        in.fingertip = transform(screen, {0.0f, 0.04f, press + 0.004f});  // above it, near the top
        CHECK(!t.update(in, c).down);
        in.fingertip = transform(screen, {0.0f, 0.0f, press - 0.004f});    // the next read: through it, 4 cm lower
        const hh::TouchEvent e = t.update(in, c);
        CHECK(e.down);
        const hh::DeviceSize d = hh::device_size(c);
        float u, v;
        hh::screen_uv(d, 0.0f, 0.02f, u, v);  // (halfway: where its depth crossed the press depth)
        CHECK(std::fabs(e.v - v) < 0.01f && std::fabs(e.u - u) < 0.01f);
        CHECK(!e.moved);
        // the next read where it is: a move from the down's place
        const hh::TouchEvent m = t.update(in, c);
        CHECK(m.moved && m.v > e.v);
        // straight down: no change
        hh::Touch s2;
        in.fingertip = transform(screen, {0.03f, -0.02f, 0.03f});
        s2.update(in, c);
        in.fingertip = transform(screen, {0.03f, -0.02f, press - 0.001f});
        const hh::TouchEvent f = s2.update(in, c);
        float u2, v2;
        hh::screen_uv(d, 0.03f, -0.02f, u2, v2);
        CHECK(f.down && std::fabs(f.u - u2) < 1e-4f && std::fabs(f.v - v2) < 1e-4f);
        // the diagnostics' raw place: off the screen's edge, below 0 / above 1
        in.fingertip = transform(screen, {0.0f, d.screenHeight, 0.03f});
        hh::Touch s3;
        const hh::TouchEvent g = s3.update(in, c);
        CHECK(!g.over && g.rawV < 0.0f);
    }
    // Link's hand space (2026-11-22, "Tablet to Link's hands"): the device worked out at the controllers and drawn
    // scaled by k about the eyes keeps every relation between it and his fingertip (worked out the same way): the
    // touch's place on the screen the same, the finger's height over it k times as far, and his drawn fingertip on the
    // drawn screen exactly where the touch is
    {
        hh::View v;
        v.visible = v.held = true;
        v.pose = Pose{axis_angle({1, 0, 0}, -0.5f) * axis_angle({0, 1, 0}, 0.3f), {0.05f, 1.15f, -0.40f}};
        v.scale = 1.0f;
        v.linkK = 0.59f;
        v.distance = 0.02f;
        const Vec3 eyes{0.0f, 1.62f, 0.0f};
        const hh::View dv = hh::as_drawn(v, eyes);
        // (its own size drawn: "the tablet's too small", 2026-11-22; worked out it is 1/k as large)
        CHECK(dv.scale == v.scale);
        CHECK(length(dv.pose.position - (eyes + (v.pose.position - eyes) * 0.59f)) < 1e-6f);
        CHECK(std::fabs(dv.distance - 0.02f * 0.59f) < 1e-6f);
        // a fingertip worked out against the device (1/k as large there): drawn, the same place on the drawn screen
        const Vec3 tip = transform(v.pose, Vec3{0.03f, -0.02f, 0.015f} * (1.0f / 0.59f));
        const Vec3 drawnTip = eyes + (tip - eyes) * 0.59f;
        const Vec3 drawnLocal = hh::screen_local(dv.pose, drawnTip);
        CHECK(length(drawnLocal - Vec3{0.03f, -0.02f, 0.015f}) < 1e-5f);
        // and the touch's place: a device config 1/k as large gives the same u, v worked out as the real one drawn
        hh::HandheldConfig big = c;
        big.scale = c.scale / 0.59f;
        float u1, v1, u2, v2;
        const Vec3 wl = hh::screen_local(v.pose, tip);
        hh::screen_uv(hh::device_size(big), wl.x, wl.y, u1, v1);
        hh::screen_uv(hh::device_size(c), drawnLocal.x, drawnLocal.y, u2, v2);
        CHECK(std::fabs(u1 - u2) < 1e-5f && std::fabs(v1 - v2) < 1e-5f);
        // k 1 (True size, third person, the God Hands): drawn as worked out
        hh::View one = v;
        one.linkK = 1.0f;
        const hh::View d1 = hh::as_drawn(one, eyes);
        CHECK(length(d1.pose.position - v.pose.position) < 1e-7f && d1.scale == v.scale);
        // a bad k: as worked out
        one.linkK = std::nanf("");
        CHECK(length(hh::as_drawn(one, eyes).pose.position - v.pose.position) < 1e-7f);
    }
    // (2026-11-25, "the rays cast to easily ... when you pull out the tablet it throws the boat") a God Hand reaches the
    // world only held out in front: never anywhere in the GamePad's grab zones (the body, both sides, and the seated lap),
    // whichever way the finger points; a deliberate point (out in front, along the line of sight) still does
    {
        namespace gh = vr::god_hands;
        namespace hh = vr::handheld;
        hh::HandheldConfig c;
        c.lap = true;  // (seated: the lap's zone too, the largest)
        const Vec3 head{0, 1.6f, 0}, fwd{0, 0, -1};
        const Vec3 fingers[] = {{0, 0, -1}, normalize(Vec3{0, -0.5f, -1}), normalize(Vec3{0, -0.6f, -0.8f}), normalize(Vec3{0.3f, -0.2f, -1})};
        int inZone = 0, out = 0;
        for (float x = -0.8f; x <= 0.8f; x += 0.02f)
            for (float y = -1.1f; y <= 0.1f; y += 0.02f)
                for (float z = -0.8f; z <= 0.4f; z += 0.02f) {
                    const Vec3 body{x, y, z};
                    if (!hh::in_grab_zone(c, body, -1) && !hh::in_grab_zone(c, body, 1)) continue;
                    ++inZone;
                    const Vec3 grip = head + body;  // (the body frame from a head facing -z: +z back)
                    if (gh::held_out(grip, head, fwd)) ++out;
                    for (const Vec3& f : fingers) CHECK(!gh::aiming(f, grip, head, fwd));
                }
        CHECK(inZone > 1000);
        CHECK(out == 0);
        // pointing at the boat ahead and below, the arm out: a ray
        const Vec3 armOut = head + Vec3{0.15f, -0.30f, -0.50f};
        CHECK(gh::held_out(armOut, head, fwd));
        CHECK(gh::aiming(normalize(armOut - head), armOut, head, fwd));
        CHECK(gh::aiming(normalize(armOut - head + Vec3{0, -0.15f, 0}), armOut, head, fwd));  // (a little off the sight line)
        // the arm out but the finger well off the line of sight (the hand turned flat, sideways or up): none
        CHECK(!gh::aiming(normalize(Vec3{1, 0, -0.2f}), armOut, head, fwd));
        CHECK(!gh::aiming(normalize(Vec3{0, 0.5f, -1}), armOut, head, fwd));  // (up, over what it's held out at)
        // a hand resting by the side, finger forward (the old rule cast a ray from it): none
        CHECK(gh::pointing({0, 0, -1}, fwd) && !gh::aiming({0, 0, -1}, head + Vec3{0.25f, -0.55f, -0.15f}, head, fwd));
        // the head turned: the same, relative to where it faces
        const Vec3 right{1, 0, 0};
        CHECK(gh::held_out(head + Vec3{0.50f, -0.30f, 0.10f}, head, right) && !gh::held_out(head + Vec3{0.10f, -0.30f, 0.50f}, head, right));
    }
    // Link's fingertip and hand at a controller, the left and the right mirror images (the touch the same either side)
    {
        const Pose grip{axis_angle({1, 0, 0}, -0.3f), {0.2f, 1.2f, -0.3f}};
        const Pose mirrored{Quat{-grip.orientation.x, grip.orientation.y, grip.orientation.z, -grip.orientation.w},
                            {-grip.position.x, grip.position.y, grip.position.z}};
        const float unit = 0.0169f;
        const Vec3 r = vr::god_hands::link_index_tip(grip, 1, unit), l = vr::god_hands::link_index_tip(mirrored, -1, unit);
        // (his two open hands are separate meshes in the game, mirror images to within 0.3 units)
        CHECK(std::fabs(r.x + l.x) < 0.5f * unit && std::fabs(r.y - l.y) < 0.5f * unit && std::fabs(r.z - l.z) < 0.5f * unit);
        // ahead of the controller (the fingers forward), about his finger's length (12 units)
        const Vec3 fwd = rotate(grip.orientation, {0, 0, -1});
        CHECK(dot(r - grip.position, fwd) > 10.0f * unit && length(r - grip.position) < 16.0f * unit);
        CHECK(length(vr::god_hands::link_hand_pose(grip, 1).position - grip.position) < 1e-7f);  // (his wrist there)
    }
    // the touch's fingertip on Link's hand as the game draws it (2026-11-23, the double ghost hand): his empty hands are
    // his body's own open hands (cl_LhandA__ear_5_, cl_RhandA__ear_6_ on joints 8 and 12), fingers straight along +X,
    // their index fingertip's middle at z 0.1. The God Hands' shape (the hands model's G pose, Polygon5) bends its fingers
    // 8 units to -Z: its tip (kIndexTip, z -6.6) put the touch and the hole 6.7 units off his drawn finger
    {
        for (int side : {-1, 1}) {
            const Vec3 t = vr::god_hands::drawn_index_tip(side);
            // (the touch's sphere, the default finger radius 0.6 units, inside his index finger's end at 11.7: a poke
            // touches as his drawn finger meets the screen)
            CHECK(t.x + 0.6f > 11.5f && t.x + 0.6f < 11.9f);
            CHECK(std::fabs(t.z) < 1.0f);                // (in the finger, not under it)
            CHECK(side < 0 ? t.y > 2.0f && t.y < 3.6f : t.y < -2.0f && t.y > -3.6f);  // (the thumb's side: +Y left)
            CHECK(length(t - Vec3{vr::god_hands::kIndexTip.x, side * -vr::god_hands::kIndexTip.y, vr::god_hands::kIndexTip.z}) > 5.0f);
            // through his hand joint's matrix as drawn (column-major, model units to the tracking space)
            const Quat q = axis_angle(normalize(Vec3{0.3f, 1, 0.2f}), 0.8f);
            const float s = 0.01f;  // (a model unit, metres)
            const Vec3 ax = rotate(q, {s, 0, 0}), ay = rotate(q, {0, s, 0}), az = rotate(q, {0, 0, s}), at{0.1f, 1.1f, -0.4f};
            const float m[16] = {ax.x, ax.y, ax.z, 0, ay.x, ay.y, ay.z, 0, az.x, az.y, az.z, 0, at.x, at.y, at.z, 1};
            CHECK(length(vr::god_hands::drawn_fingertip(m, side) - (at + rotate(q, t * s))) < 1e-6f);
            // his finger's way as drawn (pointing: the extended tip along the finger seen, not the controller's forward)
            CHECK(length(vr::god_hands::drawn_finger_dir(m) - rotate(q, {1, 0, 0})) < 1e-5f);
        }
        // the shape and fingertip follow his arm (the joint the game draws that hand on), not the controller's side: with
        // his arms' sets swapped (vr_game.cpp g_jointSet) the right controller drives his left arm's joint and its mesh
        hh::set_drawn_hand(1, std::array<float, 16>{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}.data(), -1);
        float m[16];
        int model = 0;
        CHECK(hh::drawn_hand(1, m, 1.0f, &model) && model == -1);
        hh::set_drawn_hand(1, m, 1);
        CHECK(hh::drawn_hand(1, m, 1.0f, &model) && model == 1);
    }
    // the holding hand on the device: open, its palm on the outside of the near grip facing the screen's middle, its
    // fingers up the grip, its thumb on the front; the hand turns with the device, for either hand
    {
        const hh::DeviceSize d;
        const Pose head{axis_angle({0, 1, 0}, -0.3f), {0, 1.6f, 0}};
        for (int side : {-1, 1}) {
            const Pose grip{axis_angle({0, 0, 1}, 1.1f), {side * 0.2f, 1.2f, -0.35f}};  // (the real wrist: any turn)
            const Pose dev = hh::held_pose(c, grip, side, head);
            const Quat hand = hh::holding_orientation(dev);
            const Vec3 fingers = rotate(hand, {0, 0, -1}), thumb = rotate(hand, {0, 1, 0});
            const Vec3 palm = rotate(hand, {side < 0 ? 1.0f : -1.0f, 0, 0});
            CHECK(dot(fingers, rotate(dev.orientation, {0, 1, 0})) > 0.999f);  // up the grip
            CHECK(dot(thumb, rotate(dev.orientation, {0, 0, 1})) > 0.999f);    // on the front
            const Vec3 toMiddle = normalize(dev.position - grip.position);
            CHECK(dot(palm, toMiddle) > 0.95f);                                // facing the screen's middle
            // the palm just outside the slab's near end, half its depth behind the face (the mockup: the hands hold
            // its ends)
            const Vec3 local = hh::screen_local(dev, grip.position);
            const float outer = d.width * 0.5f;
            CHECK(std::fabs(local.x) > outer && std::fabs(local.x) < outer + 0.02f && (local.x < 0) == (side < 0));
            CHECK(near(local.z, -d.depth * 0.5f, 0.002f) && near(local.y, 0.0f, 1e-3f));
        }
    }
    // ---- 14. left-handed: the mirror follows the hand holding it, the hips are the body's
    {
        hh::Holster l;
        hh_draw(l, c, 0, 1);  // the left hand drawing from the right hip
        CHECK(l.held() && l.hand() == 0 && l.owns(0));
        const Pose grip{Quat{}, {-0.1f, 1.2f, -0.35f}};
        const Pose p = hh::held_pose(c, grip, -1, {Quat{}, {0, 1.6f, 0}});
        CHECK(p.position.x > grip.position.x);  // in the left hand: the screen to its right, towards the middle
    }
}

// ---- God Hands (vr_god_hands.h, docs/VR_GOD_HANDS_PLAN.md)
static void test_god_hands() {
    namespace gh = vr::god_hands;
    // the palm's ray: out of each inward palm (the left along its grip's +X, the right along -X), turning with the hand;
    // a target on it is hit, beside it (past its outline and margin) or behind the palm not
    {
        CHECK(near(gh::palm_dir(Quat{}, -1), {1, 0, 0}) && near(gh::palm_dir(Quat{}, 1), {-1, 0, 0}));
        const Quat turned = axis_angle({0, 1, 0}, kPi / 2);  // (the hand turned a quarter about up)
        CHECK(near(gh::palm_dir(turned, -1), rotate(turned, {1, 0, 0}), 1e-5f));
        // the palm's ray matches the model's palm (model_to_grip: the model's +Z, its palm, inward)
        for (int side : {-1, 1}) CHECK(near(gh::palm_dir(Quat{}, side), rotate(gh::model_to_grip(side), {0, 0, 1}), 1e-5f));
        float along = 0, angle = 0;
        const Vec3 from{0, 0, 0}, dir{1, 0, 0};
        CHECK(gh::ray_over(from, dir, {400, 0, 0}, 70, 0.06f, along, angle) && near(along, 400) && near(angle, 0));
        CHECK(gh::ray_over(from, dir, {400, 90, 0}, 70, 0.06f, along, angle));   // (inside its outline and margin)
        CHECK(!gh::ray_over(from, dir, {400, 200, 0}, 70, 0.06f, along, angle)); // (well beside it)
        CHECK(!gh::ray_over(from, dir, {-400, 0, 0}, 70, 0.06f, along, angle));  // (behind the palm)
        // Link on the boat: a ray at Link takes Link (checked first); at the boat's far end, the boat only
        const Vec3 boat{0, 60, -400}, link{0, 55, -380};
        const Vec3 atLink = normalize(link - from), atStern = normalize(Vec3{0, 60, -600} - from) ;
        CHECK(gh::ray_over(from, atLink, link, 70, 0.06f, along, angle));
        CHECK(gh::ray_over(from, atStern, boat, 220, 0.06f, along, angle));
        const Vec3 atBow = normalize(Vec3{200, 60, -400} - from);
        CHECK(!gh::ray_over(from, atBow, link, 70, 0.06f, along, angle) && gh::ray_over(from, atBow, boat, 220, 0.06f, along, angle));
    }
    // the grab distance (each hand's own), the throw motion as the bombs', the settings checked
    {
        CHECK(gh::throw_motion({2.5f, 0.3f, 0}, 2.2f, 1.0f) && !gh::throw_motion({0, 3.0f, 0}, 2.2f, 1.0f) &&
              !gh::throw_motion({1.0f, 0, 0}, 2.2f, 1.0f));
        gh::GodHandsConfig bad2;
        bad2.reachMax[0] = NAN;
        bad2.reachMax[1] = 500.0f;
        bad2.holdDrop = -5.0f;
        bad2.throwScale = 9.0f;
        const gh::GodHandsConfig s2 = gh::sanitize(bad2);
        CHECK(near(s2.reachMax[0], 60.0f) && near(s2.reachMax[1], 60.0f) && near(s2.holdDrop, 0.0f) && near(s2.throwScale, 2.0f));
        vr::Config cf;
        CHECK(vr::from_kv(cf, "vr.godHands.reachRight", "12") && near(vr::god_hands_config(cf).reachMax[1], 12.0f));
        // a target along the palm's ray within the grab distance (vr_game.cpp: along <= reach), not past it
        float along = 0, angle = 0;
        CHECK(gh::ray_over({0, 0, 0}, {1, 0, 0}, {2000, 0, 0}, 70, 0.06f, along, angle) && along <= 25.0f * 100.0f);
        CHECK(gh::ray_over({0, 0, 0}, {1, 0, 0}, {3000, 0, 0}, 70, 0.06f, along, angle) && !(along <= 25.0f * 100.0f));
    }
    // the finger's ray: along the controller's forward; cast only while pointing (the hand turned forward, not down at
    // rest); a target counts when the ray covers it as seen from the eye, anywhere on it (a ray passing behind or in front
    // of him in depth, but over him in view, selects him), within the grab distance
    {
        CHECK(near(gh::finger_dir(Quat{}), {0, 0, -1}));
        // (2026-11-26, a player: "You have to angle your hand slightly down to highlight them") tilted down from the
        // fist's line by rayPitch (30 by default): 60 is the PS VR2 controller's own pointer (its aim pose)
        CHECK(near(gh::finger_dir(Quat{}, 30.0f), normalize(Vec3{0, -0.5f, -0.8660254f})));
        CHECK(near(gh::finger_dir(Quat{}, 60.0f), normalize(Vec3{0, -0.8660254f, -0.5f})));
        CHECK(near(gh::GodHandsConfig{}.rayPitch, 30.0f));
        {
            // the controller held level, pointing at Link 30 degrees below: the tilted ray points at him, the fist's
            // line passes 30 degrees over
            const Vec3 at = normalize(Vec3{0, -0.5f, -0.8660254f});
            CHECK(dot(gh::finger_dir(Quat{}, gh::GodHandsConfig{}.rayPitch), at) > 0.9999f);
            CHECK(dot(gh::finger_dir(Quat{}), at) < 0.87f);
        }
        // pointing reaches 65 degrees down now (the boat below the Free Roam Camera); straight down still isn't
        CHECK(gh::pointing(normalize(Vec3{0, -std::sin(1.05f), -std::cos(1.05f)}), {0, 0, -1}));  // 60 degrees down
        CHECK(!gh::pointing(normalize(Vec3{0, -std::sin(1.25f), -std::cos(1.25f)}), {0, 0, -1}));  // 72 degrees
        // selection 10 degrees past the outline by default (the owner's settings, 2026-11-28; 5 and 3 before)
        CHECK(std::fabs(gh::TargetingConfig{}.tolerance - 10.0f * 3.14159265f / 180.0f) < 1e-3f);
        {
            vr::Config def;
            const gh::GodHandsConfig g = vr::god_hands_config(def);
            CHECK(std::fabs(g.targeting.tolerance - gh::TargetingConfig{}.tolerance) < 1e-3f && near(g.rayPitch, 30.0f) &&
                  near(g.slapSpeed, 0.5f) && near(g.slapAcross, 1.0f) && near(g.thrustSpeed, 0.8f) &&
                  near(g.thrustForward, 0.72f) && near(g.throwScale, 1.96f) && near(g.reachMax[0], 60.0f) &&
                  near(g.reachMax[1], 60.0f));
            // format 37: settings still at an earlier default take the new ones; a value chosen stays; a format 37 file's stay
            for (const char* slap : {"1.2", "0.75"})
                for (const char* tol : {"3", "5"}) {
                    const vr::Config m = vr::from_saved({{"vr.format", "36"}, {"vr.godHands.slapSpeed", slap},
                        {"vr.godHands.targetTolerance", tol}, {"vr.godHands.reachLeft", "25"}, {"vr.godHands.reachRight", "25"},
                        {"vr.godHands.throwScale", "1"}, {"vr.godHands.thrustSpeed", "1.1"}, {"vr.godHands.thrustForward", "0.8"}});
                    CHECK(m.godHandsSlapSpeed == 0.5f && m.godHandsTargetTolerance == 10.0f && m.godHandsReachLeft == 60.0f &&
                          m.godHandsReachRight == 60.0f && m.godHandsThrowScale == 1.96f && m.godHandsThrustSpeed == 0.8f &&
                          m.godHandsThrustForward == 0.72f);
                }
            CHECK(vr::from_saved({{"vr.format", "36"}, {"vr.godHands.thrustSpeed", "1.6"}}).godHandsThrustSpeed == 0.8f);
            CHECK(vr::from_saved({{"vr.format", "36"}, {"vr.godHands.slapSpeed", "0.9"}}).godHandsSlapSpeed == 0.9f);
            CHECK(vr::from_saved({{"vr.format", "37"}, {"vr.godHands.slapSpeed", "0.75"}}).godHandsSlapSpeed == 0.75f);
            vr::Config bad;
            bad.godHandsRayPitch = 200, bad.godHandsSlapSpeed = std::nanf("");
            const gh::GodHandsConfig b = vr::god_hands_config(bad);
            CHECK(near(b.rayPitch, 60.0f) && near(b.slapSpeed, 0.5f));
        }
        const Vec3 headFwd{0, 0, -1};
        CHECK(gh::pointing({0, 0, -1}, headFwd) && gh::pointing(normalize(Vec3{0.5f, -0.3f, -1}), headFwd));
        CHECK(!gh::pointing({0, -1, 0}, headFwd));                  // (straight down at rest)
        CHECK(!gh::pointing({0, 0, 1}, headFwd));                   // (backwards)
        CHECK(!gh::pointing(normalize(Vec3{1, 0, 0.3f}), headFwd)); // (out to the side and back)
        const Vec3 eye{0, 1.6f * 100, 0}, from{20, 130, -40};
        const Vec3 link{0, 55, -600};
        float along = 0;
        // aimed at him from the hand: covered
        CHECK(gh::ray_seen_over(eye, from, normalize(link - from), 2500, link, 58, along));
        // aimed a little past him in depth but over him in view (behind him along the line of sight): still covered
        const Vec3 behind = link + normalize(link - eye) * 300.0f;
        CHECK(gh::ray_seen_over(eye, from, normalize(behind - from), 2500, link, 58, along));
        // aimed well beside him: not; aimed at him past the grab distance: not
        CHECK(!gh::ray_seen_over(eye, from, normalize(link + Vec3{400, 0, 0} - from), 2500, link, 58, along));
        CHECK(!gh::ray_seen_over(eye, from, normalize(link - from), 200, link, 58, along));
    }
    // (the owner's targeting spec, 2026-11-25) the God Hands' targeting: rays only on a valid target, forgiving, easy to
    // switch between nearby targets, each hand on its own, one target a hand. The geometry as the game has it: Link's
    // collider as read in the headset's log (radius 30, height 104: his body half its height), the boat 220 units round
    {
        namespace gh = vr::god_hands;
        using S = gh::TargetState;
        const Vec3 eye{0, 160, 0}, from{20, 130, -40};
        const float dt = 1.0f / 90.0f;
        struct Thing { uint32_t id; Vec3 at; float radius; bool valid = true; };
        // the candidates for a ray from the hand aimed at `aim`, as god_hands_boat builds them
        auto cands = [&](Vec3 aim, const std::vector<Thing>& things, std::vector<gh::TargetCandidate>& out) {
            out.clear();
            const Vec3 dir = normalize(aim - from);
            for (const Thing& t : things) {
                gh::TargetCandidate c;
                c.id = t.id;
                float along = 0;
                gh::ray_seen_over(eye, from, dir, 6000, t.at, t.radius, along, &c.seen, 50.0f);  // (god_hands_boat: 0.5 m out)
                c.distance = length(t.at - eye);
                c.valid = t.valid;
                out.push_back(c);
            }
        };
        auto frame = [&](gh::Targeter& t, Vec3 aim, const std::vector<Thing>& things, float secs = 1.0f / 90.0f) {
            std::vector<gh::TargetCandidate> c;
            for (float e = 0; e < secs - 1e-6f; e += dt) {
                cands(aim, things, c);
                t.step(c.data(), int(c.size()), t.choose(c.data(), int(c.size()), 0), dt, false);
            }
        };
        for (const float far : {400.0f, 800.0f, 1500.0f}) {  // (near, middle and far in the Free Roam Camera's zoom)
            const Vec3 ship{0, 160 - 0.35f * far, -0.94f * far};
            const Vec3 boat = ship + Vec3{0, 60, 0}, link = ship + Vec3{0, 52, 30};
            const Vec3 side = normalize(cross(link - eye, Vec3{0, 1, 0}));
            const std::vector<Thing> onDeck = {{gh::kTargetLink, link, 52}, {gh::kTargetBoat, boat, 220}};
            const Vec3 water = boat + side * (3.0f * far);  // (open water, well off both: the boat fills 30 degrees up close)
            // 1. moving about with nothing to target: no ray, ever
            {
                gh::Targeter t;
                for (int i = 0; i < 90; ++i) {
                    frame(t, water + Vec3{float(i % 7) * 30.0f, float(i % 5) * 20.0f, 0}, onDeck);
                    CHECK(t.state == S::Idle && !t.ray_shown() && t.fade == 0);
                }
            }
            // 2-3. onto Link: locked at once (acquireTime 0), the ray growing in; 4, 16. off him onto the water: lost, the
            // ray thinning out, then gone
            {
                gh::Targeter t;
                frame(t, link, onDeck);
                CHECK(t.state == S::Locked && t.id == gh::kTargetLink && t.ray_shown() && t.fade > 0 && t.fade < 1);
                frame(t, link, onDeck, 0.1f);
                CHECK(t.fade == 1);
                frame(t, water, onDeck);
                CHECK(t.state == S::Lost && t.ray_shown() && t.fade < 1);
                frame(t, water, onDeck, 0.15f);
                CHECK(t.state == S::Idle && t.id == 0 && !t.ray_shown());
                frame(t, water, onDeck, 1.0f);
                CHECK(t.state == S::Idle && !t.ray_shown());
            }
            // 5-7. Link on the deck: on him Link; on the boat beside him the boat at once; back on him Link at once; rapid
            // back and forth follows each
            {
                gh::Targeter t;
                const Vec3 hull = boat + side * 130.0f + Vec3{0, -20, 0};
                frame(t, link, onDeck);
                CHECK(t.id == gh::kTargetLink);
                frame(t, hull, onDeck);
                CHECK(t.state == S::Locked && t.id == gh::kTargetBoat);
                frame(t, link, onDeck);
                CHECK(t.state == S::Locked && t.id == gh::kTargetLink);
                for (int i = 0; i < 20; ++i) {
                    frame(t, i % 2 ? link : hull, onDeck);
                    CHECK(t.id == (i % 2 ? gh::kTargetLink : gh::kTargetBoat));
                }
            }
            // two things side by side (pots, 35 units round, 90 apart: the grabbables' size): on each one it at once;
            // between them the one held is kept (no flicker); leaning towards the other a little, it switches after a
            // short confirmation, not before
            {
                const Vec3 a = ship + side * -45.0f + Vec3{0, 20, 0}, b = ship + side * 45.0f + Vec3{0, 20, 0};  // (on the deck)
                const std::vector<Thing> pots = {{0x10001000, a, 35}, {0x10002000, b, 35}};
                gh::Targeter t;
                frame(t, a, pots);
                CHECK(t.id == 0x10001000);
                frame(t, b, pots);
                CHECK(t.state == S::Locked && t.id == 0x10002000);
                frame(t, a, pots);
                CHECK(t.id == 0x10001000);
                const Vec3 mid = (a + b) * 0.5f;
                frame(t, mid, pots, 0.5f);
                CHECK(t.id == 0x10001000);  // (held in the gap between them)
                // a slow sweep from a to b and back (2 units a frame): one switch each way, no flicker, and it comes past
                // the middle (on the one being moved to), not before; held still between them it stays put
                auto sweep = [&](Vec3 p0, Vec3 p1, uint32_t idFrom, uint32_t idTo) {
                    int switches = 0;
                    float at = -1;
                    uint32_t last = t.id;
                    const int steps = int(length(p1 - p0) / 2.0f);
                    for (int i = 0; i <= steps; ++i) {
                        const float k = float(i) / float(steps);
                        frame(t, p0 + (p1 - p0) * k, pots);
                        if (t.id != last) ++switches, at = k, last = t.id;
                    }
                    CHECK(switches == 1 && t.id == idTo && at > 0.5f && at < 0.9f);
                    (void)idFrom;
                };
                frame(t, a, pots, 0.2f);
                sweep(a, b, 0x10001000, 0x10002000);
                sweep(b, a, 0x10002000, 0x10001000);
            }
            // forgiving: just past Link's body (no other candidate), from idle he is taken within the tolerance; once
            // held he is kept a little further
            {
                const std::vector<Thing> alone = {{gh::kTargetLink, link, 52}};
                std::vector<gh::TargetCandidate> c;
                gh::Targeter idle;
                float near = 0;  // (how far out from him the ray first misses his outline as seen, in his radius)
                for (float k = 1.0f; k < 6.0f; k += 0.02f) {
                    cands(link + side * (52.0f * k), alone, c);
                    if (c[0].seen.angle > c[0].seen.outline) { near = k; break; }
                }
                CHECK(near > 0);
                frame(idle, link + side * (52.0f * (near + 0.05f)), alone);
                CHECK(idle.id == gh::kTargetLink);  // (outside his outline, inside the tolerance)
                // (the headset, 2026-11-25: "too hard to select link ... took too many pointing attempts") the same near
                // miss with the boat under him (the ray on its hull): Link, from idle and from the boat locked
                gh::Targeter fresh;
                frame(fresh, link + side * (52.0f * (near + 0.05f)), onDeck);
                CHECK(fresh.state == S::Locked && fresh.id == gh::kTargetLink);
                gh::Targeter onBoat;
                frame(onBoat, boat + side * 130.0f + Vec3{0, -20, 0}, onDeck);
                CHECK(onBoat.id == gh::kTargetBoat);
                frame(onBoat, link + side * (52.0f * (near + 0.05f)), onDeck);
                CHECK(onBoat.state == S::Locked && onBoat.id == gh::kTargetLink);
                // (2026-11-26, "its hard to alternate between selecting link and the boat") the band past his outline
                // grows with him: a ray 1.4 of his outline from his centre, on the boat, is Link from idle and from the
                // boat locked, at every zoom; back on the hull beside him the boat at once; and back and forth each time
                {
                    float k14 = 0;  // (the aim whose least angle to him is 1.4 of his outline)
                    for (float k = 1.0f; k < 8.0f; k += 0.01f) {
                        cands(link + side * (52.0f * k), onDeck, c);
                        if (c[0].seen.angle >= 1.4f * c[0].seen.outline) { k14 = k; break; }
                    }
                    CHECK(k14 > 0);
                    const Vec3 nearLink = link + side * (52.0f * k14), hull = boat + side * 130.0f + Vec3{0, -20, 0};
                    gh::Targeter a;
                    frame(a, nearLink, onDeck);
                    CHECK(a.state == S::Locked && a.id == gh::kTargetLink);
                    gh::Targeter b;
                    frame(b, hull, onDeck);
                    CHECK(b.id == gh::kTargetBoat);
                    for (int i = 0; i < 10; ++i) {
                        frame(b, i % 2 ? hull : nearLink, onDeck);
                        CHECK(b.state == S::Locked && b.id == (i % 2 ? gh::kTargetBoat : gh::kTargetLink));
                    }
                }
            }
            // 9. the world in the way: a target not valid is never taken; the locked one turning invalid is let go (the
            // boat behind it taken, or lost)
            {
                std::vector<Thing> hidden = onDeck;
                hidden[0].valid = false;
                gh::Targeter t;
                frame(t, link, hidden);
                CHECK(t.id == gh::kTargetBoat);  // (Link behind the world: the boat round him)
                gh::Targeter u;
                frame(u, link, onDeck);
                CHECK(u.id == gh::kTargetLink);
                frame(u, link, hidden);
                CHECK(u.id == gh::kTargetBoat && u.state == S::Locked);
                hidden[1].valid = false;
                frame(u, link, hidden);
                CHECK(u.state == S::Lost);
            }
            // a thing gone (destroyed or unloaded): no stale target, lost and then idle
            {
                std::vector<Thing> pot = {{0x10003000, ship + Vec3{0, 20, 0}, 35}};
                gh::Targeter t;
                frame(t, pot[0].at, pot);
                CHECK(t.id == 0x10003000);
                frame(t, pot[0].at, {}, 0.2f);
                CHECK(t.state == S::Idle && t.id == 0 && !t.ray_shown());
            }
            // 11-12, 7. both hands: each its own; both on Link, the one already on him keeps him and the other takes its
            // next best (the boat round him); a hand holding him (interacting: no ray) keeps the other off him
            {
                gh::Targeter t[2];
                std::vector<gh::TargetCandidate> c0, c1;
                auto both = [&](Vec3 aim0, Vec3 aim1, bool hold0 = false) {
                    cands(aim0, onDeck, c0);
                    cands(aim1, onDeck, c1);
                    const gh::TargetCandidate* cp[2] = {c0.data(), c1.data()};
                    const int n[2] = {int(c0.size()), int(c1.size())};
                    const uint32_t ex[2] = {0, hold0 ? gh::kTargetLink : 0u};
                    int best[2];
                    gh::choose_both(t, cp, n, ex, best);
                    t[0].step(c0.data(), n[0], best[0], dt, hold0, gh::kTargetLink);
                    t[1].step(c1.data(), n[1], best[1], dt, false);
                };
                both(link, water);
                CHECK(t[0].id == gh::kTargetLink && t[1].state == S::Idle);
                both(link, link);
                CHECK(t[0].id == gh::kTargetLink && t[1].id == gh::kTargetBoat);
                const Vec3 hull = boat + side * 130.0f + Vec3{0, -20, 0};
                both(hull, link);  // (the left onto the boat: the right, freed, takes Link)
                both(hull, link);
                CHECK(t[0].id == gh::kTargetBoat && t[1].id == gh::kTargetLink);
                gh::Targeter t2[2];
                t[0] = t2[0], t[1] = t2[1];
                both(link, link, true);  // (the left holds Link)
                CHECK(t[0].state == S::Interacting && !t[0].ray_shown() && t[1].id == gh::kTargetBoat);
            }
            // an acquisition time set: the ray waits for it (acquiring, no ray), then locks
            {
                gh::Targeter t;
                t.cfg.acquireTime = 0.1f;
                frame(t, link, onDeck);
                CHECK(t.state == S::Acquiring && !t.ray_shown());
                frame(t, link, onDeck, 0.12f);
                CHECK(t.state == S::Locked && t.ray_shown());
            }
        }
        // the settings sanitized
        gh::TargetingConfig k;
        k.tolerance = -1, k.keep = 9, k.switchTime = std::nanf("");
        k = gh::sanitize(k);
        CHECK(k.tolerance == 0 && k.keep == 1.6f && k.switchTime == gh::TargetingConfig{}.switchTime);
    }
    // his actual hitbox: a ray through his body collider (a vertical cylinder from its base) within the grab distance;
    // past its top, beside it, behind the palm or beyond the distance not; the collider believed only within sane sizes
    {
        float along = 0;
        const Vec3 base{0, 0, -1000};
        CHECK(gh::ray_cylinder({0, 60, 0}, {0, 0, -1}, base, 35, 125, 0, 2500, along) && near(along, 965.0f, 0.5f));
        CHECK(!gh::ray_cylinder({0, 60, 0}, {0, 0, -1}, base, 35, 125, 0, 500, along));          // beyond the distance
        CHECK(!gh::ray_cylinder({0, 200, 0}, {0, 0, -1}, base, 35, 125, 0, 2500, along));        // over his head
        CHECK(gh::ray_cylinder({0, 140, 0}, {0, 0, -1}, base, 35, 125, 20, 2500, along));        // (just over: the margin)
        CHECK(!gh::ray_cylinder({60, 60, 0}, {0, 0, -1}, base, 35, 125, 0, 2500, along));        // beside him
        CHECK(!gh::ray_cylinder({0, 60, 0}, {0, 0, 1}, base, 35, 125, 0, 2500, along));          // behind the palm
        CHECK(gh::ray_cylinder({0, 300, -1000}, {0, -1, 0}, base, 35, 125, 0, 2500, along) && near(along, 175.0f, 0.5f));  // from above
        const Vec3 d = normalize(Vec3{0, -0.2f, -1});  // a ray downward onto him from higher up
        CHECK(gh::ray_cylinder({0, 250, 0}, d, base, 35, 125, 10, 2500, along));
        CHECK(gh::sane_cylinder(base, 35, 125) && !gh::sane_cylinder(base, 0, 125) && !gh::sane_cylinder(base, 35, 5000) &&
              !gh::sane_cylinder({NAN, 0, 0}, 35, 125));
        // his tilt with the hand: at most kMaxTilt each way, none for a bad angle
        CHECK(near(gh::clamp_tilt(2.0f), gh::kMaxTilt) && near(gh::clamp_tilt(-2.0f), -gh::kMaxTilt) && near(gh::clamp_tilt(0.2f), 0.2f) &&
              gh::clamp_tilt(NAN) == 0.0f);
        // the hold's distance out from the hand: checked
        gh::GodHandsConfig h;
        h.holdOut = 900.0f;
        CHECK(near(gh::sanitize(h).holdOut, 400.0f) && near(gh::GodHandsConfig{}.holdOut, 150.0f));
    }
    // the pull's arc: up at once from where he was (no instant lift: a small first step), back down to the hand at the end
    {
        gh::DrawIn d;
        const Vec3 from{0, 0, -500}, palm{0, 0, -50};
        d.start(from, 0.5f, 150.0f);
        const Vec3 first = d.step(palm, 1.0f / 90);
        CHECK(first.y > 0.0f && length(first - from) < 20.0f);  // rising, no jump
        float highest = 0;
        Vec3 p = first;
        for (int i = 0; i < 60; ++i) p = d.step(palm, 1.0f / 90), highest = std::max(highest, p.y);
        CHECK(near(highest, 150.0f, 2.0f) && d.arrived() && near(p, palm, 1e-3f));  // its top 150 up, ending at the hand
    }
    // a character captured, held and released: God Mode kept until his landing is confirmed (never at the release, in
    // the air, or at a single touch); water a landing of its own; a bounce back into the air; the boat moving under him
    {
        using GS = gh::GodState;
        const float st = 1.0f / 30;
        gh::LandingFacts air, deck, deckMoving, ground, water, bounce;
        air.vy = -8;
        deck.onBoat = true;
        deckMoving.onBoat = true, deckMoving.moved = 3.0f;  // (the boat's own move taken off: he still settles)
        ground.onGround = true;
        water.inWater = true, water.vy = -3, water.moved = 20;  // (the waves move him: water doesn't wait for stillness)
        bounce.onGround = true, bounce.vy = 6;
        auto run = [&](gh::CaptureLifecycle& l, const gh::LandingFacts& f, int steps) {
            for (int i = 0; i < steps; ++i) l.step(f, st);
        };
        for (const gh::LandingFacts* land : {&deck, &deckMoving, &ground, &water}) {
            gh::CaptureLifecycle l;
            CHECK(l.may_exit());
            l.target(true);
            CHECK(l.state == GS::Targeting && l.may_exit());
            CHECK(l.capture() && l.state == GS::Captured && !l.may_exit());
            CHECK(!l.capture());  // (one capture at a time: both hands can't take him)
            l.pulling();
            CHECK(l.state == GS::Pulling && !l.may_exit());
            l.arrived();
            CHECK(l.state == GS::Holding && !l.may_exit());
            CHECK(l.release() && l.state == GS::Releasing && !l.may_exit());
            CHECK(!l.release());  // (no double release)
            run(l, air, 40);      // in the air over a second: God Mode kept
            CHECK(l.state == GS::Falling && !l.may_exit() && l.airborne());
            l.step(*land, st);    // the first touch: landing, not landed
            CHECK(l.state == GS::Landing && !l.may_exit());
            run(l, *land, land->inWater ? 3 : 7);
            CHECK(l.state == GS::Landed && l.may_exit());  // settled over several steps
            l.step(*land, st);
            CHECK(l.state == GS::Exiting);
            l.step(*land, st);
            CHECK(l.state == GS::Idle && l.may_exit() && !l.busy());
        }
        {   // a bounce: touching, then in the air again, then settling
            gh::CaptureLifecycle l;
            l.capture(), l.arrived(), l.release();
            run(l, air, 5);
            l.step(ground, st);
            run(l, bounce, 3);  // (touching but not still: not settling)
            CHECK(l.state == GS::Landing && l.contact == 0);
            l.step(air, st);
            CHECK(l.state == GS::Falling && !l.may_exit());
            run(l, ground, 8);  // (the first touch, then 7 more steady steps)
            CHECK(l.state == GS::Landed);
        }
        {   // released while still being pulled: the same landing
            gh::CaptureLifecycle l;
            l.capture(), l.pulling();
            CHECK(l.release() && l.state == GS::Releasing);
        }
        {   // falling too long, or out of the world: recovery asked once (put back over the boat), still falling
            gh::CaptureLifecycle l;
            l.capture(), l.arrived(), l.release();
            run(l, air, int(gh::CaptureLifecycle::kFallTimeout * 30) + 5);
            CHECK(l.recover && l.state == GS::Falling && !l.may_exit());
            gh::CaptureLifecycle w;
            w.capture(), w.arrived(), w.release();
            gh::LandingFacts lost = air;
            lost.belowWorld = true;
            run(w, lost, 2);
            CHECK(w.recover && w.state == GS::Falling);
        }
        {   // touching without ever settling (a slide on a slope): landed after kLandTimeout while still in contact
            gh::CaptureLifecycle l;
            l.capture(), l.arrived(), l.release();
            run(l, air, 2);
            gh::LandingFacts slide = ground;
            slide.moved = 12;
            run(l, slide, int(gh::CaptureLifecycle::kLandTimeout * 30) + 3);
            CHECK(l.state == GS::Landed || l.state == GS::Exiting || l.state == GS::Idle);
        }
        // the pull's time: the shortest for a near one, longer for a far one, at most kPullMax
        CHECK(near(gh::pull_duration(50), gh::DrawIn::kDrawIn) && gh::pull_duration(1500) > 0.7f &&
              near(gh::pull_duration(10000), gh::kPullMax) && near(gh::pull_duration(NAN), gh::DrawIn::kDrawIn));
        gh::DrawIn far;
        far.start({0, 0, -2000}, gh::pull_duration(2000));
        int frames = 0;
        while (!far.arrived() && frames < 1000) far.step({0, 0, 0}, 1.0f / 90), ++frames;
        CHECK(frames >= 85 && frames <= 92);  // (about a second at 90 fps: seen travelling)
    }
    // the God Hand's index fingertip (the tablet's touch while they're shown): ahead of the controller, out past a normal
    // hand's reach, on the thumb's side of each hand (the left hand's thumb up: its index above the middle of the hand),
    // and moving with the controller
    {
        gh::GodHandsConfig c;
        for (int side : {-1, 1}) {
            const Pose grip{Quat{}, {0, 1.2f, -0.3f}};
            const Vec3 tip = gh::index_tip(grip, side, c);
            const Vec3 d = tip - grip.position;
            CHECK(d.z < -0.08f && length(d) > 0.1f && length(d) < 0.3f);  // ahead (-Z), 10-30 cm out
            CHECK(d.y > 0.0f);                                              // (the thumb's side: up)
            const Pose moved{axis_angle({0, 1, 0}, 0.7f), {0.4f, 1.0f, -0.2f}};
            CHECK(near(gh::index_tip(moved, side, c) - moved.position, rotate(moved.orientation, d), 1e-4f));
        }
        // the glow ray's parts of the laser picture sit apart from the red laser's, inside it
        CHECK(vr::kGlowBeamRect.x >= vr::kLaserInvalidRect.x + vr::kLaserInvalidRect.w &&
              vr::kGlowInvalidRect.x + vr::kGlowInvalidRect.w <= int(vr::kLaserWidth) && vr::kGlowWidthMetres > vr::kLaserWidthMetres);
    }
    // Link drawn into the palm while held: from where he was taken to the palm in 0.3 s, eased (no jump at either end),
    // then kept at the palm as it moves
    {
        gh::DrawIn d;
        const Vec3 from{0, 0, -300}, palm{10, 20, -50};
        d.start(from);
        CHECK(!d.arrived());
        const Vec3 first = d.step(palm, 1.0f / 90);
        CHECK(length(first - from) < 2.0f && length(first - from) > 0.0f);  // (eased: a small first move)
        Vec3 p = first;
        float before = length(first - from);
        for (int i = 0; i < 26; ++i) {
            p = d.step(palm, 1.0f / 90);
            CHECK(length(p - from) >= before - 1e-3f);  // (always on its way)
            before = length(p - from);
        }
        CHECK(d.arrived() && near(p, palm, 1e-3f));
        const Vec3 moved{40, 0, -60};
        CHECK(near(d.step(moved, 1.0f / 90), moved, 1e-4f));  // (arrived: follows the palm exactly)
        gh::DrawIn z;
        z.start(from);
        CHECK(near(z.step(palm, -1.0f), from, 1e-5f) && !z.arrived());  // (a bad dt: no move)
    }
    // on and off with both grips together (off to start: no hands on entering the Free Roam Camera)
    {
        const float dt = 1.0f / 90;
        gh::Toggle t;
        CHECK(!t.on);
        auto step = [&](bool l, bool r, bool allowed = true) {
            const bool g[2] = {l, r};
            return t.update(g, dt, allowed);
        };
        // one grip alone (a God Hand's grab, the boat's D-pad): never, however long
        for (int i = 0; i < 90; ++i) CHECK(!step(true, false));
        // the other grip pressed a second later: not together, no
        for (int i = 0; i < 30; ++i) CHECK(!step(true, true));
        CHECK(!t.on);
        step(false, false);
        // both at once: on; held on: nothing more; let go and both again: off
        CHECK(step(true, true) && t.on);
        for (int i = 0; i < 60; ++i) CHECK(!step(true, true));
        step(false, false);
        CHECK(step(true, true) && !t.on);
        step(false, false);
        // the right a moment (0.2 s) after the left: together, on
        int toggles = 0;
        for (int i = 0; i < 18; ++i) toggles += step(true, false);
        toggles += step(true, true);
        CHECK(toggles == 1 && t.on);
        step(false, false);
        // 0.3 s apart: not together
        for (int i = 0; i < 27; ++i) step(false, true);
        CHECK(!step(true, true) && t.on);
        step(false, false);
        // not allowed (a menu): no toggle, and both still held as it's allowed again: none until let go
        CHECK(!step(true, true, false) && t.on);
        CHECK(!step(true, true) && t.on);
        step(false, false);
        CHECK(step(true, true) && !t.on);
        step(false, false);
        // entering the Free Roam Camera: off; with both grips held as it is entered, none until they are let go
        step(true, true);
        CHECK(t.on);
        t.reset();
        CHECK(!t.on && !step(true, true));
        step(false, false);
        CHECK(step(true, true) && t.on);
    }
    // settings
    gh::GodHandsConfig bad;
    bad.opacity = 5;
    bad.scale = NAN;
    const gh::GodHandsConfig s = gh::sanitize(bad);
    CHECK(near(s.opacity, 0.9f) && near(s.scale, 1.3f) && s.enabled);
    // simplification of a finely divided cube (a stand-in for Link's hand): fewer triangles, all facing out, no
    // degenerate ones, the shape kept
    std::vector<std::array<double, 3>> pts;
    std::vector<std::array<uint32_t, 3>> tris;
    const int n = 8;
    auto face = [&](int axis, double sign) {
        const uint32_t base = uint32_t(pts.size());
        for (int i = 0; i <= n; ++i)
            for (int j = 0; j <= n; ++j) {
                std::array<double, 3> q{};
                const double u = -5 + 10.0 * i / n, v = -5 + 10.0 * j / n;
                q[axis] = 5 * sign, q[(axis + 1) % 3] = u, q[(axis + 2) % 3] = v;
                pts.push_back(q);
            }
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j) {
                const uint32_t a = base + i * (n + 1) + j, b = a + (n + 1), c = b + 1, d = a + 1;
                if (sign > 0) tris.push_back({a, b, c}), tris.push_back({a, c, d});
                else tris.push_back({a, c, b}), tris.push_back({a, d, c});
            }
    };
    for (int axis = 0; axis < 3; ++axis) face(axis, 1), face(axis, -1);
    const gh::Mesh m = gh::simplify(pts, tris, 2.6f);
    CHECK(!m.tris.empty() && m.tris.size() < tris.size() && m.p.size() < pts.size() && m.n.size() == m.p.size());
    int inward = 0, degenerate = 0;
    for (const auto& t : m.tris) {
        const Vec3 w = cross(m.p[t[1]] - m.p[t[0]], m.p[t[2]] - m.p[t[0]]);
        if (length(w) < 1e-6f) ++degenerate;
        else if (dot(w, (m.p[t[0]] + m.p[t[1]] + m.p[t[2]]) * (1.0f / 3)) <= 0) ++inward;
    }
    CHECK(inward == 0 && degenerate == 0);
    float far = 0;
    for (const Vec3& v : m.p) far = std::max(far, length(v));
    CHECK(far > 4.0f && far < 9.0f);  // still about the cube's size (smoothed, not collapsed)
    for (size_t i = 0; i < m.p.size(); ++i) CHECK(dot(m.n[i], m.p[i]) > 0);  // smooth normals point out
    // mirrored: still facing out
    const gh::Mesh r = gh::mirror_y(m);
    inward = 0;
    for (const auto& t : r.tris)
        if (dot(cross(r.p[t[1]] - r.p[t[0]], r.p[t[2]] - r.p[t[0]]), r.p[t[0]] + r.p[t[1]] + r.p[t[2]]) <= 0) ++inward;
    CHECK(inward == 0 && r.p.size() == m.p.size());
    // the hands on the controllers: fingers forward (-Z), thumb up (+Y), palm towards the handle (+X left, -X right:
    // inward, the headset 2026-11-22); the model's left hand has its fingers on +X, its palm facing +Z, its thumb on +Y
    // (the right, mirrored: on -Y)
    for (int side : {-1, 1}) {
        const Quat q = gh::model_to_grip(side);
        CHECK(near(rotate(q, {1, 0, 0}), {0, 0, -1}, 1e-5f));                          // fingers
        CHECK(near(rotate(q, {0, 0, 1}), {side < 0 ? 1.0f : -1.0f, 0, 0}, 1e-5f));     // palm: inward
        CHECK(near(rotate(q, {0, side < 0 ? 1.0f : -1.0f, 0}), {0, 1, 0}, 1e-5f));     // thumb
        CHECK(near(length(Vec3{q.x, q.y, q.z}) * length(Vec3{q.x, q.y, q.z}) + q.w * q.w, 1.0f, 1e-5f));
        // the palm's centre at the controller's grip, whatever its turn
        const Pose grip{normalize(axis_angle(normalize(Vec3{0.2f, 1, 0.3f}), 1.1f)), {0.3f, 1.2f, -0.4f}};
        gh::GodHandsConfig c;
        const Pose hp = gh::hand_pose(grip, side, c);
        const Vec3 palm{gh::kPalmCentre.x, side < 0 ? gh::kPalmCentre.y : -gh::kPalmCentre.y, gh::kPalmCentre.z};
        CHECK(near(transform(Pose{hp.orientation, hp.position}, palm * gh::model_scale(c)), grip.position, 1e-5f));
        // camera independence by construction: the pose is the controller's alone (nothing else is an input)
    }
    // reaching the world as seen: the boat 600 units ahead, 150 across; the hand 50 units (half a metre) from the eye
    {
        const Vec3 eye{0, 0, 0}, boat{0, 0, -600};
        CHECK(gh::over(eye, {0, 0, -50}, boat, 150, 0));                 // straight at it
        CHECK(gh::over(eye, {10, 0, -50}, boat, 150, 0));                // on its side, still over it as seen
        CHECK(!gh::over(eye, {30, 0, -50}, boat, 150, 0));               // well beside it
        CHECK(gh::over(eye, {30, 0, -50}, boat, 150, 0.4f));             // with a generous margin
        // a swing across it, fast enough: a push; too slow, or beside it: none
        CHECK(gh::swept_through(eye, {-20, 0, -50}, {20, 0, -50}, boat, 150, 1.5f, 0.8f));
        CHECK(!gh::swept_through(eye, {-20, 0, -50}, {20, 0, -50}, boat, 150, 0.3f, 0.8f));
        CHECK(!gh::swept_through(eye, {-20, 20, -50}, {20, 20, -50}, boat, 150, 1.5f, 0.8f));
        // (the headset, 2026-11-25: reaching out to point at the boat swept the open hand across it as seen and pushed it
        // at 2500 units/s in the frame its ray locked on: neither it nor Link on it could be taken) a hand pointing, or
        // with its ray on a target, never slaps; nor the GamePad's hand or one in its zones; a free open hand does
        // (2026-11-26, a player: "slapping the boat around is too hard now": that refused nearly every slap, an open
        // hand swung at the boat facing forward) told by the motion instead: a swing sideways, down or up slaps, pointing
        // or not; a reach forward doesn't; never the GamePad's hand or one in its zones
        {
            const gh::GodHandsConfig g;
            const Vec3 fwd{0, 0, -1};
            CHECK(gh::slap_swing({2.0f, 0, -0.3f}, fwd, g.slapSpeed, g.slapAcross).swing);   // sideways
            CHECK(gh::slap_swing({0, -1.8f, -0.5f}, fwd, g.slapSpeed, g.slapAcross).swing);  // a swat down
            CHECK(!gh::slap_swing({0.3f, 0.2f, -1.5f}, fwd, g.slapSpeed, g.slapAcross).swing);  // a reach forward to point
            // (a reach out from the chest, rising to eye level as it goes: forward more than up)
            CHECK(!gh::slap_swing({0.1f, 0.9f, -1.4f}, fwd, g.slapSpeed, g.slapAcross).swing);
            CHECK(!gh::slap_swing({0.4f, 0, 0}, fwd, g.slapSpeed, g.slapAcross).swing);  // sideways, too slow
            // (2026-11-26: the log's refused slaps, now slaps; its reach, mostly forward, still none)
            CHECK(gh::slap_swing({0.78f, 0, -0.31f}, fwd, g.slapSpeed, g.slapAcross).swing);
            CHECK(gh::slap_swing({0.93f, 0, -0.14f}, fwd, g.slapSpeed, g.slapAcross).swing);
            CHECK(!gh::slap_swing({0.41f, 0, -0.95f}, fwd, g.slapSpeed, g.slapAcross).swing);
            // (the head turned: forward is where it faces)
            CHECK(!gh::slap_swing({1.5f, 0, 0}, {1, 0, 0}, g.slapSpeed, g.slapAcross).swing);
            CHECK(gh::slap_swing({0, 0, 2.0f}, {1, 0, 0}, g.slapSpeed, g.slapAcross).swing);
            const gh::SlapSwing sw = gh::slap_swing({2.0f, 0, -1.0f}, fwd, 1.2f, 1.0f);
            CHECK(near(sw.across, 2.0f) && near(sw.out, 1.0f));
        }
        // (2026-11-26, the owner: "in and out motion (reference sword thrusting) with god hands should push the boat
        // forward") a thrust: fast and mostly forward from the head; a calm reach out to point isn't; never back
        {
            const gh::GodHandsConfig g;
            const Vec3 fwd{0, 0, -1};
            CHECK(gh::thrust_push({0.1f, 0.2f, -2.0f}, fwd, g.thrustSpeed, g.thrustForward).thrust);
            CHECK(!gh::thrust_push({0.1f, 0.2f, -0.7f}, fwd, g.thrustSpeed, g.thrustForward).thrust);  // a reach's speed
            // (the log's refused thrusts at 1.15 and 1.16 forward, thrusts since 2026-11-26; 0.82 and a forward hand at 0.95
            // of 1.03 too since 2026-11-28, the owner's settings)
            CHECK(gh::thrust_push({0.41f, 0, -0.95f}, fwd, g.thrustSpeed, g.thrustForward).thrust);
            CHECK(gh::thrust_push({0.1f, 0.2f, -1.15f}, fwd, g.thrustSpeed, g.thrustForward).thrust);
            CHECK(gh::thrust_push({0.3f, 0.2f, -0.82f}, fwd, g.thrustSpeed, g.thrustForward).thrust);
            CHECK(!gh::thrust_push({0.0f, 0.0f, 2.0f}, fwd, g.thrustSpeed, g.thrustForward).thrust);   // pulled back
            CHECK(!gh::thrust_push({1.8f, 0.0f, -1.8f}, fwd, g.thrustSpeed, g.thrustForward).thrust);  // half sideways
            CHECK(!gh::thrust_push({0.0f, -2.0f, -1.7f}, fwd, g.thrustSpeed, g.thrustForward).thrust); // a chop down
            CHECK(gh::thrust_push({2.0f, 0, 0}, {1, 0, 0}, g.thrustSpeed, g.thrustForward).thrust);    // the head turned
            const gh::ThrustPush tp = gh::thrust_push({0, 0, -2.0f}, fwd, 1.6f, 0.8f);
            CHECK(near(tp.forward, 2.0f) && near(tp.total, 2.0f));
            // a thrust and a slap are told apart: the same forward push isn't a slap, a sideways swing isn't a thrust
            CHECK(!gh::slap_swing({0.1f, 0.2f, -2.0f}, fwd, g.slapSpeed, g.slapAcross).swing);
            CHECK(!gh::thrust_push({2.0f, 0, -0.3f}, fwd, g.thrustSpeed, g.thrustForward).thrust);
            gh::GodHandsConfig bad;
            bad.thrustSpeed = 99, bad.thrustForward = std::nanf("");
            const gh::GodHandsConfig sb = gh::sanitize(bad);
            CHECK(near(sb.thrustSpeed, 4.0f) && near(sb.thrustForward, 0.72f));
            vr::Config cfg;
            CHECK(vr::from_kv(cfg, "vr.godHands.thrustSpeed", "2.2") && near(vr::god_hands_config(cfg).thrustSpeed, 2.2f));
        }
        CHECK(gh::slap_allowed(true, false, false));
        CHECK(!gh::slap_allowed(false, false, false));  // not a swing (a reach, or too slow)
        CHECK(!gh::slap_allowed(true, true, false));    // holding the GamePad
        CHECK(!gh::slap_allowed(true, false, true));    // in the GamePad's grab zones
        // (the headset, 2026-11-25: "holding grip when link or the boat is selected doesn't pull them into your hand") a
        // grip pressed and held takes the target its ray locks onto later; one held from before (the hands' toggle) or
        // used already doesn't, until it is let go and pressed again
        {
            gh::HeldGrip g;
            g.step(true, false);          // held from the toggle: no press seen
            CHECK(!g.takes());
            g.step(false, false);         // let go
            g.step(true, true);           // pressed
            CHECK(g.takes());
            g.step(true, false);          // still held, the ray not on anything yet
            CHECK(g.takes());
            g.use();                      // it took Link
            g.step(true, false);
            CHECK(!g.takes());            // the same grip takes nothing more
            g.step(false, false);
            CHECK(!g.takes());
        }
        // the push's speed scales with the distance (12 times further than the hand: 12 times the speed), capped
        const Vec3 v = gh::seen_velocity({100, 0, 0}, 50, 600, 5000);
        CHECK(near(v, {1200, 0, 0}, 1e-2f));
        CHECK(near(length(gh::seen_velocity({1000, 0, 0}, 50, 600, 5000)), 5000.0f, 1e-1f));
    }
    // a grab: taken, it stays under the hand as seen; moving the hand across moves it across at its distance; pushing
    // the hand away moves it further; turning the hand turns it; lifted at most kLift; never into the water
    {
        gh::WorldGrab g;
        const Vec3 eye{0, 0, 0}, hand{0, -10, -50}, boat{0, -120, -600};
        g.take(1, eye, hand, boat, 0.3f, 1.0f);
        Vec3 c;
        float yaw;
        g.place(eye, hand, 1.0f, c, yaw);
        CHECK(near(c, boat, 1e-2f) && near(yaw, 0.3f));                      // unmoved hand: unmoved boat
        g.place(eye, hand + Vec3{5, 0, 0}, 1.0f, c, yaw);
        CHECK(c.x > 40 && near(c.y, boat.y, 1.0f));                          // across with the hand, as seen
        // still under it as seen, across (its height is kept at the water's, which moves it a little off the line)
        CHECK(std::fabs(std::atan2(c.x - g.offset.x, -(c.z - g.offset.z)) - std::atan2(5.0f, 50.0f)) < 1e-3f);
        g.place(eye, hand * 1.1f, 1.0f, c, yaw);
        CHECK(length(c - eye) > length(boat - eye) * 1.2f);                  // pushed away: further
        g.place(eye, hand * 0.9f, 1.0f, c, yaw);
        CHECK(length(c - eye) < length(boat - eye) * 0.85f);                 // pulled in: nearer
        g.place(eye, hand, 1.5f, c, yaw);
        CHECK(near(yaw, 0.8f, 1e-4f));                                       // turned with the hand
        g.place(eye, hand + Vec3{0, 15, 0}, 1.0f, c, yaw);
        CHECK(c.y > boat.y + 50 && c.y < boat.y + gh::WorldGrab::kLift);   // lifted with the hand
        g.place(eye, hand + Vec3{0, 60, 0}, 1.0f, c, yaw);
        CHECK(near(c.y, boat.y + gh::WorldGrab::kLift, 1e-2f));              // at most kLift
        g.place(eye, hand + Vec3{0, -20, 0}, 1.0f, c, yaw);
        CHECK(near(c.y, boat.y, 1e-2f));                                     // not below the water
        // without a floor (Link): anywhere, under the hand as seen
        gh::WorldGrab l;
        l.take(0, eye, hand, boat, 0, 0);
        l.floor = false;
        l.place(eye, hand + Vec3{0, 60, 0}, 0, c, yaw);
        CHECK(c.y > boat.y + gh::WorldGrab::kLift);
        l.place(eye, hand + Vec3{0, -20, 0}, 0, c, yaw);
        CHECK(c.y < boat.y - 50);
    }
    // objects (stage 5): only the whitelist (bombs, pots, rocks, barrels); a thrown one's flight rises, falls and stops
    // at the height it was picked up from (never left in the air)
    {
        CHECK(gh::grabbable(0x1C8) && std::string(gh::grabbable(0x1C8)->name) == "barrel");
        CHECK(gh::grabbable(0x126) && gh::grabbable(0x1C5) && gh::grabbable(0x1C6) && gh::grabbable(0x1C7));
        CHECK(!gh::grabbable(0x1CF) && !gh::grabbable(0));  // (a Bokoblin, nothing: not taken)
        gh::Flight f;
        f.start({0, 100, 0}, {300, 400, 0}, 100);
        float top = 0;
        int steps = 0;
        while (f.active && steps < 1000) top = std::max(top, f.step(1.0f / 90).y), ++steps;
        CHECK(!f.active && steps < 1000 && near(f.pos.y, 100.0f) && top > 190 && f.pos.x > 250);
        gh::Flight drop;  // let go still: straight down to its floor
        drop.start({5, 300, 5}, {}, 100);
        while (drop.active) drop.step(1.0f / 90);
        CHECK(near(drop.pos.y, 100.0f) && near(drop.pos.x, 5.0f));
    }
    // the drift after a push or a throw: it moves, fades and stops; the lift settles
    {
        gh::Drift d;
        d.kick({600, 50, 0});
        d.lift = 200;
        CHECK(d.active() && near(d.velocity.y, 0.0f));
        float moved = 0;
        for (int i = 0; i < 900; ++i) moved += d.step(1.0f / 90).x;
        CHECK(moved > 300 && moved < 600 && !d.active() && d.lift == 0);     // about velocity x fade time, then stops
    }
}

int main() {
    test_upward_latch();
    test_swing_voice_peak();
    test_runtime_slow();
    test_true_size();
    test_upscaling();
    test_frame_synthesis();
    test_camera_fill();
    test_conversion();
    test_angles();
    test_projection();
    test_config();
    test_vr_ui();
    test_melee_items();
    test_shield_flip();
    test_shield_orientation();
    test_baton();
    test_bindings();
    test_locomotion();
    test_ik();
    test_swing();
    test_flap();
    test_blade_and_sweep();
    test_sword_motion();
    test_sword_arc_sweep();
    test_blade_arming();
    test_real_swing();
    test_head_keep();
    test_filters();
    test_gameplay_camera_regression();
    test_camera_audit();
    test_head_controller();
    test_screen_blur();
    test_menu_and_panel();
    test_stick_and_angle();
    test_arm_pose();
    test_frame_rate_cap();
    test_settings_file();
    test_arm_natural();
    test_tracking_hold();
    test_stick_down_and_grip();
    test_view_toggle();
    test_sailing_views();
    test_sword_state();
    test_wrist_hud();
    test_item_wheel();
    test_zoom_magnification();
    test_pointing_aim();
    test_laser();
    test_skull_hammer();
    test_test_env();
    test_bow_and_hands();
    test_handheld();
    test_god_hands();
    if (failures) {
        std::fprintf(stderr, "vr_test: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("vr_test: ok\n");
    return 0;
}
