// The physical sword's blade as a solid object (2026-12-03, the owner's spec: "Implement Physical Sword-to-Enemy
// Interaction and Blade-Driven Displacement"; 2026-12-04, its audit and fix: "Audit and Fix Physical Sword Pushing:
// Direction, Force Strength, and Vertical Physics Stability"; docs/VR_SWORD_COMBAT_PLAN.md, "The blade is solid").
//
// The game's collision has three parts per body: an attack (At), a target (Tg) and a push (Co). This system is apart from
// damage: every step the sword is in the hand (held still, pressed slowly, dragged, swung, a swing that does not hit), the
// tracked blade is tested against every body the game has entered that step (its target bodies, which follow the enemy's
// shape, and its push bodies), and each enemy it touches is moved the game's way: a push added to its status
// (cCcD_Stts's ccMove, as cCcD_Stts::PlusCcMove 0200BE28 adds it), which the actor moves by in its next execute
// (fopAcM_posMove 025D6800) before checking walls and floors itself. The player's controller is never held: the blade
// drawn stops at the body instead.
//
// The model (2026-12-04 rewrite; the audit's causes are in docs/VR_SWORD_COMBAT_PLAN.md):
//  - the contact: the blade's entry into the body (its time of impact within the step), the way the blade presses into
//    it (the entry face's normal, horizontal) kept while it stays in, so a blade past the body's middle never pulls it back
//  - the contact point's velocity: the blade's linear velocity plus its angular velocity across the offset to the point
//    (V = V_root + w x r), relative to the enemy's own velocity, split into the press (along the normal) and the slide
//    (across it)
//  - the response: an impulse when the blade arrives (a strike; the sword arm's effective mass against the enemy's), then
//    while it stays in, a contact at the velocity level (as rigid-body solvers do): the enemy is made to move out along
//    the normal at the blade's own pressing speed plus a little to take the overlap out over a moment, by a press of at
//    most the player's force. It never pushes more than that, so it never overshoots or bounces (a spring by the depth
//    launched it like a catapult: the 2026-12-04 harness). The slide drags it by Coulomb friction (at most mu x the
//    press); its push velocity is slowed by its friction on the ground (and held until the press beats it); the enemy's
//    mass (the game's weight) divides every force: heavy ones resist and the blade sinks in, light ones move. In units a
//    second, so a step's length changes nothing
//  - the turn: the force at the contact point about the body's axis (torque over its inertia)
//  - the vertical: the push is along the floor; an upward strike lifts a grounded enemy and our own gravity brings it
//    back to the floor (vertical_step), a grounded enemy left hovering by its own frozen state is brought down, one sunk
//    into the floor is put back on it, and never below it. Flying enemies and the game's own jumps are left alone
//
// This file: the geometry, the per-enemy response and its state, with no game memory (tested on its own).
#pragma once
#include <algorithm>
#include <cmath>
#include "vr_math.h"

namespace vr::blade_push {

// ---- the bodies (as the game keeps them: cM3dGCyl base centre, radius, height; cM3dGSph centre, radius; cM3dGCps
// start, end, radius)
enum class Shape { Cylinder, Sphere, Capsule };
struct Body {
    Shape shape = Shape::Cylinder;
    Vec3 a, b;  // cylinder: a = base centre; sphere: a = centre; capsule: a, b its ends
    float radius = 0, height = 0;
};

// where on the enemy the blade touched
enum class Region { Legs, Chest, Shoulder, Head };

struct Contact {
    bool hit = false;
    bool first = false;    // not touching this enemy last step: the blade arrived this step (its strike's impulse)
    bool swept = false;    // passed through between the steps and not inside now (the impulse only)
    bool crossed = false;  // the blade's point is past the body's middle (the entry side kept)
    float depth = 0;       // game units the blade is in, along the normal (0: swept)
    Vec3 normal;           // the way the blade presses into the body (horizontal, unit): its entry face's, kept
    Vec3 point;            // the blade's point in the body (swept: where it entered)
    float along = 0;       // where on the blade (0 root .. 1 tip)
    Vec3 axisPoint;        // the body's axis point nearest the blade's point (the lever's centre)
    float radius = 0;      // the body's radius (the lever's scale)
    float toi = 1;         // when in the step it first touched (0: the last step's blade .. 1: now)
};

constexpr int kAlong = 16;  // points from root to tip: a gap of 6 units on a 90-unit blade (bodies are 8 units and up)
constexpr int kSweep = 8;   // blades between the step's two before the time of impact is refined (a tip at 15 m/s moves
                            // 50 cm a step: 6 cm between tests, then halved 6 times)

inline float hlen(Vec3 v) { return std::sqrt(v.x * v.x + v.z * v.z); }
inline Vec3 hnorm(Vec3 v) {
    const float h = hlen(v);
    return h > 1e-4f ? Vec3{v.x / h, 0, v.z / h} : Vec3{0, 0, 0};
}
inline Vec3 flat(Vec3 v) { return {v.x, 0, v.z}; }
inline bool nonzero(Vec3 v) { return v.x != 0 || v.z != 0; }
inline Vec3 closest_on_segment(Vec3 a, Vec3 b, Vec3 p) {
    const Vec3 ab = b - a;
    const float l2 = dot(ab, ab);
    const float t = l2 > 1e-6f ? std::clamp(dot(p - a, ab) / l2, 0.0f, 1.0f) : 0.0f;
    return a + ab * t;
}

// one blade point against a body: its depth, the way it presses in (from the point towards the body's axis, along the
// floor; zero on the axis itself) and the axis point
inline bool point_inside(const Body& b, Vec3 p, float bladeRadius, float& depth, Vec3& normal, Vec3& axis) {
    switch (b.shape) {
    case Shape::Sphere: {
        axis = b.a;
        depth = b.radius + bladeRadius - length(p - b.a);
        if (depth <= 0) return false;
        normal = hnorm(b.a - p);
        return true;
    }
    case Shape::Capsule: {
        axis = closest_on_segment(b.a, b.b, p);
        depth = b.radius + bladeRadius - length(p - axis);
        if (depth <= 0) return false;
        normal = hnorm(axis - p);
        return true;
    }
    case Shape::Cylinder:
    default: {
        if (p.y < b.a.y - bladeRadius || p.y > b.a.y + b.height + bladeRadius) return false;
        axis = {b.a.x, std::clamp(p.y, b.a.y, b.a.y + b.height), b.a.z};
        depth = b.radius + bladeRadius - hlen(p - axis);
        if (depth <= 0) return false;
        normal = hnorm(axis - p);
        return true;
    }
    }
}

// the blade (root to tip) against a body: its deepest point
inline Contact blade_inside(const Body& b, Vec3 root, Vec3 tip, float bladeRadius) {
    Contact best;
    for (int i = 0; i < kAlong; ++i) {
        const float t = float(i) / float(kAlong - 1);
        const Vec3 p = root + (tip - root) * t;
        float depth = 0;
        Vec3 n, ax;
        if (point_inside(b, p, bladeRadius, depth, n, ax) && depth > best.depth) {
            best = {};
            best.hit = true, best.depth = depth, best.normal = n, best.point = p, best.along = t, best.axisPoint = ax;
            best.radius = b.radius;
        }
    }
    return best;
}

// the depth along a kept normal: a point past the body's middle (on the normal's far side) is deeper than the radius,
// not shallower (the geometric depth falls again past the middle and its normal turns round: the old cause of a held
// blade pulling the enemy back towards the player)
inline float depth_along(const Contact& c, float bladeRadius, bool crossed) {
    if (!crossed) return c.depth;
    const float past = std::max(0.0f, dot(flat(c.point - c.axisPoint), c.normal));
    return std::min(c.radius + bladeRadius + past, 2.0f * c.radius + bladeRadius);
}

// the step's contact. wasTouching / prevNormal: this enemy's contact last step. The blade's last step's (rootBefore,
// tipBefore) and now (root, tip).
//  - touching last step and still in: the blade's deepest point now, its normal the entry side kept (halfway to the
//    geometric one each step while it agrees; kept when the blade is past the middle)
//  - arriving: the time of impact (the first of the blades between the steps that touches, refined by halving), its
//    normal the entry face's; inside now: the blade's deepest point now, along that normal; through and out: a swept
//    contact at the entry
inline Contact find_contact(const Body& b, Vec3 rootBefore, Vec3 tipBefore, Vec3 root, Vec3 tip, float bladeRadius,
                            bool wasTouching, Vec3 prevNormal) {
    auto motionAt = [&](float along) {
        return (root + (tip - root) * along) - (rootBefore + (tipBefore - rootBefore) * along);
    };
    Contact now = blade_inside(b, root, tip, bladeRadius);
    const bool havePrev = wasTouching && hlen(prevNormal) > 0.5f;
    if (havePrev) {
        if (!now.hit) return {};  // (withdrawn: released at once)
        Vec3 geo = now.normal;
        if (!nonzero(geo) || dot(geo, prevNormal) < 0.0f) {
            now.crossed = true;
            now.normal = prevNormal;
        } else {
            const Vec3 n = hnorm(prevNormal + geo);
            now.normal = nonzero(n) ? n : prevNormal;
        }
        now.depth = depth_along(now, bladeRadius, now.crossed);
        return now;
    }
    // arriving this step: its time of impact
    auto bladeAt = [&](float k, Vec3& r, Vec3& t) {
        r = rootBefore + (root - rootBefore) * k;
        t = tipBefore + (tip - tipBefore) * k;
    };
    float lo = 0, hi = -1;
    Vec3 r, t;
    if (blade_inside(b, rootBefore, tipBefore, bladeRadius).hit) {
        hi = 0;
    } else {
        for (int s = 1; s <= kSweep; ++s) {
            const float k = float(s) / float(kSweep);
            bladeAt(k, r, t);
            if (blade_inside(b, r, t, bladeRadius).hit) {
                hi = k, lo = float(s - 1) / float(kSweep);
                break;
            }
        }
    }
    if (hi < 0) return {};
    for (int i = 0; hi > 0 && i < 6; ++i) {
        const float mid = 0.5f * (lo + hi);
        bladeAt(mid, r, t);
        if (blade_inside(b, r, t, bladeRadius).hit) hi = mid;
        else lo = mid;
    }
    bladeAt(hi, r, t);
    Contact entry = blade_inside(b, r, t, bladeRadius);
    if (!entry.hit) entry = now.hit ? now : entry;  // (rounding)
    if (!entry.hit) return {};
    Vec3 n = entry.normal;
    if (!nonzero(n)) n = hnorm(motionAt(entry.along));  // (entered on the axis itself: the blade's own way)
    if (!nonzero(n)) n = hnorm(entry.axisPoint - rootBefore);
    if (!nonzero(n)) n = {0, 0, 1};
    Contact out;
    if (now.hit) {
        out = now;
        out.normal = n;
        out.crossed = !nonzero(now.normal) || dot(now.normal, n) < 0.0f;
        out.depth = depth_along(out, bladeRadius, out.crossed);
        out.swept = false;
    } else {
        out = entry;
        out.normal = n;
        out.depth = 0;
        out.swept = true;
    }
    out.hit = true;
    out.first = true;
    out.toi = hi;
    out.radius = b.radius;
    return out;
}

// the contact point's velocity of a rigid blade (units a second): the root's linear velocity plus the angular velocity
// (from the blade's turn between the steps) across the offset from the root to the point. `omega` out: radians a second
inline Vec3 contact_velocity(Vec3 rootBefore, Vec3 tipBefore, Vec3 root, Vec3 tip, Vec3 point, float dt, Vec3& omega) {
    omega = {0, 0, 0};
    if (!(dt > 0)) return {0, 0, 0};
    const Vec3 vRoot = (root - rootBefore) * (1.0f / dt);
    const Vec3 d0 = normalize(tipBefore - rootBefore, {0, 0, 0}), d1 = normalize(tip - root, {0, 0, 0});
    const Vec3 ax = cross(d0, d1);
    const float s = length(ax), c = dot(d0, d1);
    if (s > 1e-6f) omega = ax * (std::atan2(s, c) / (s * dt));
    return vRoot + cross(omega, point - root);
}

// ---- an enemy archetype's physical response: tunable per enemy kind (the game's profile name; vr_enemy_physics.ini),
// defaults from the game's own weight for the push between bodies (cCcD_Stts +0x14: 255 immovable, 254 the heaviest)
struct Props {
    float mass = 1.0f;        // 1: a light enemy (the units of every mass here)
    float resistance = 1.0f;  // pushing resistance on top of the mass (armour, footing)
    float stiffness = 1.0f;   // times how fast the overlap is pushed out (Tuning::overlapTime / this)
    float damping = 0.9f;     // share of the blade's pressing speed it is made to match (1: rigid; less: the blade sinks)
    float friction = 0.4f;    // the blade on the body (Coulomb): a slide drags it by at most this times the press
    float slide = 1.0f;       // times the ground's friction slowing its slide (Tuning::groundFriction)
    float balance = 1.0f;     // balance stability: how much shoving it takes to stagger it
    float stagger = 2.0f;     // m/s of shove within the recovery time that staggers it (times balance)
    float recovery = 1.0f;    // how fast it rights itself (lean and balance), per second
    bool immovable = false;   // the game's weight 255: never moved, the blade is stopped by it
};
inline Props default_props(unsigned weight) {
    Props p;
    if (weight >= 255) {
        p.immovable = true;
        return p;
    }
    // the game's weights for enemies run 0..254 (seen: 0, 200, 250); mass from 1 (light) to 12 (254, the heaviest). The
    // game's own weights decide the order and size between enemies (2026-12-03, the owner: "dont change the enemies
    // weight change our push strength")
    if (weight >= 254) p.mass = 12.0f;
    else if (weight >= 240) p.mass = 3.0f + float(weight - 240) * 0.2f;  // 250: 5
    else if (weight >= 150) p.mass = 1.5f + float(weight - 150) / 60.0f;  // 200: 2.3
    else p.mass = 1.0f + float(weight) / 300.0f;
    p.balance = std::sqrt(p.mass);
    p.recovery = 1.0f + 0.15f * p.mass;
    return p;
}

// the global tuning (vr_config.h vr.swordPush*)
struct Tuning {
    float dt = 1.0f / 30.0f;      // the step's seconds (the game's logic step)
    float unitsPerMetre = 100.0f;
    float strength = 50.0f;       // 0..100: strength / 50 times the player's force and the sword arm's mass (0: no push)
    float softness = 0.0f;        // added damping (0: each kind's own, 0.9: much softer)
    float bladeMass = 1.5f;       // the sword arm's effective mass in a strike, at strength 50 (1: a light enemy's)
    float restitution = 0.15f;    // a strike's bounce (0: the enemy only matches the blade's speed share)
    float maxForce = 50.0f;       // the player's press at most, at strength 50 (mass x m/s^2: a light enemy 50 m/s^2; the
                                  // heaviest (mass 12) needs 60 against its ground friction: held by a press until ~60)
    float maxImpulseTime = 0.1f;  // a strike's impulse at most this long a press (seconds)
    float overlapTime = 0.15f;    // seconds the overlap is pushed out over (the contact's bias)
    float groundFriction = 5.0f;  // m/s^2 the ground slows a pushed enemy's slide (and holds it until pressed harder)
    float maxSpeed = 3.0f;        // m/s of push at most
    float liftShare = 1.0f;       // share of an upward strike's speed given upward (0: none)
    float liftMinSpeed = 3.0f;    // m/s upwards at the contact before a strike lifts
    float maxLift = 4.0f;         // m/s upwards at most (with the game's gravity: 30 units high)
    float gravity = -2700.0f;     // units/s^2 when the actor has none of its own (the game's -3 units a step a step)
    float sinkTolerance = 2.0f;   // units under the floor before it is put back on it
    float hoverTolerance = 4.0f;  // units over the floor, unmoving, before it counts as hovering
    float maxTurnDeg = 6.0f;      // degrees a step at most
    float maxLeanDeg = 14.0f, staggerLeanDeg = 26.0f;
};

// ---- an enemy's state between steps
struct State {
    Vec3 velocity;           // its push velocity (units a second, along the floor), slowed by the ground
    float yawRate = 0;       // radians a second of turn from off-centre pushes
    float leanX = 0, leanZ = 0;  // its lean (radians about the world's x and z, the top towards the push)
    float leanVX = 0, leanVZ = 0;
    float strain = 0;        // shove taken recently (m/s, decays with recovery): staggered past the threshold
    float staggerLeft = 0;   // seconds of stagger left (easier to push, a deeper lean)
    bool touching = false;   // in contact last step, and the way the blade pressed in
    Vec3 normal;
    // vertical (vertical_step)
    float vy = 0;            // units a second of our own vertical motion (a lift, a fall)
    bool falling = false;    // ours moves it (lifted, or brought down from hovering)
    bool fromHover = false;
    int hoverSteps = 0, settleSteps = 0;
    int hoverTries = 0, floorSteps = 0;  // (brought down from hovering, and found up again: its own logic holds it)
    float settleGap = 0;
    bool gaveUp = false;
};

struct Input {
    Contact c;
    Vec3 bladeVel;      // the contact point's velocity (units a second, 3D: contact_velocity)
    Vec3 bodyVel;       // the enemy's own velocity (units a second, without our push)
    float height01 = 0.5f;  // the contact's height on it (0 feet .. 1 top)
    bool shield = false;    // a body the game marks as a shield, the blade in front of it
    bool grounded = true;   // standing on the floor (an upward strike may lift it)
};

// one step's response of an enemy
struct Response {
    Vec3 move;              // units along the floor it is pushed this step (its push velocity integrated)
    Vec3 dir;               // the applied force's way (along the floor, unit; zero: none)
    float force = 0;        // the applied force (mass x m/s^2, the strike's impulse spread over the step included)
    float normalForce = 0, tangentForce = 0;  // the press's and the slide's parts (mass x m/s^2)
    float impulse = 0;      // the strike's impulse (mass x m/s)
    float vn = 0, vt = 0;   // m/s of the contact point into the body and across it (relative to the enemy)
    float liftVel = 0;      // m/s upwards given this step (an upward strike)
    float turnDeg = 0;      // degrees turned this step
    float side01 = 0;       // the contact's lever across the force (-1 .. 1 of its radius; + turns it to a bigger angle)
    bool staggered = false; // its stagger began this step
    Region region = Region::Chest;
};

// the region of a contact: its height on the enemy (0 feet .. 1 top) and how far off its centre line across the push
inline Region region_of(float height01, float side01) {
    if (height01 < 0.35f) return Region::Legs;
    if (height01 > 0.82f) return Region::Head;
    if (height01 > 0.55f && std::fabs(side01) > 0.45f) return Region::Shoulder;
    return Region::Chest;
}

// a sub-step of the push velocity v (m/s) under force F (mass x m/s^2) on mass M, the ground's friction mu (m/s^2):
// kinetic against the motion; holding it while the force is under it (a press too weak for a heavy enemy does not move it)
inline Vec3 ground_step(Vec3 v, Vec3 F, float M, float mu, float h) {
    const Vec3 a = F * (1.0f / M);
    if (hlen(v) < 1e-3f) {
        const float al = hlen(a);
        if (al <= mu) return {0, 0, 0};
        return hnorm(a) * ((al - mu) * h);
    }
    const Vec3 nv = v + a * h;
    const float s = hlen(nv), dec = mu * h;
    return s > dec ? nv * (1.0f - dec / s) : Vec3{0, 0, 0};
}

// the step's response
inline Response respond(const Input& in, const Props& p, const Tuning& t, State& s) {
    Response r;
    const Contact& c = in.c;
    const float dt = t.dt, upm = std::max(1.0f, t.unitsPerMetre);
    const float sk = std::clamp(t.strength / 50.0f, 0.0f, 2.0f);
    // the lean springs back, the strain fades, the turn slows, whether touched or not
    {
        const float k = 40.0f * p.recovery, d = 2.0f * std::sqrt(k);
        s.leanVX += (-k * s.leanX - d * s.leanVX) * dt;
        s.leanVZ += (-k * s.leanZ - d * s.leanVZ) * dt;
        s.leanX += s.leanVX * dt;
        s.leanZ += s.leanVZ * dt;
        s.strain = std::max(0.0f, s.strain - s.strain * std::min(1.0f, p.recovery * dt * 1.5f));
        s.staggerLeft = std::max(0.0f, s.staggerLeft - dt);
        s.yawRate *= std::exp(-8.0f * dt);
    }
    float M = std::max(0.05f, p.mass * p.resistance) * (in.shield ? 3.0f : 1.0f);
    if (s.staggerLeft > 0) M *= 0.5f;  // (staggered: much easier to push)
    const float match = std::clamp(p.damping * (1.0f - t.softness), 0.0f, 1.0f);
    const float tau = std::max(0.02f, t.overlapTime / std::max(0.1f, p.stiffness));
    const float Fmax = t.maxForce * sk, mb = t.bladeMass * sk;
    const float mu = p.friction * (in.shield ? 0.3f : 1.0f);  // (a shield: the blade slides off it)
    const float muG = t.groundFriction * p.slide;
    Vec3 v = s.velocity * (1.0f / upm);  // m/s
    const Vec3 v0 = v;
    const Vec3 vb = flat(in.bladeVel) * (1.0f / upm), vbody = flat(in.bodyVel) * (1.0f / upm);
    const bool contact = c.hit && !p.immovable && sk > 0;
    const Vec3 n = c.normal;
    Vec3 J{0, 0, 0}, Fsum{0, 0, 0};
    float fnSum = 0, ftSum = 0;
    if (contact) {
        const Vec3 vrel = vb - (vbody + v);
        r.vn = dot(vrel, n);
        r.vt = hlen(vrel - n * r.vn);
        // the strike: the blade arriving (or passing through) presses in at vn. Its impulse is the two masses' (the
        // sword arm's effective mass and the enemy's) reduced mass times the closing speed (with a little bounce), capped
        // at the player's force for a moment; the slide adds friction's share of it across, at most stopping the slide
        if ((c.first || c.swept) && r.vn > 0) {
            const Vec3 tdir = hnorm(vrel - n * r.vn);
            const float red = mb * M / (mb + M);
            const float jn = std::min((1.0f + t.restitution) * red * r.vn, Fmax * t.maxImpulseTime);
            const float jt = std::min(mu * jn, red * r.vt);
            J = n * jn + tdir * jt;
            r.impulse = hlen(J);
            v = v + J * (1.0f / M);
            const float sp = hlen(v);
            if (sp > t.maxSpeed) v = v * (t.maxSpeed / sp);
        }
        if (c.first || c.swept) {
            // an upward strike lifts a grounded enemy (vertical_step brings it down); its own, apart from the press
            const float up = in.bladeVel.y / upm;
            if (in.grounded && !in.shield && up > t.liftMinSpeed && t.liftShare > 0) {
                const float lift = std::min(t.maxLift, t.liftShare * (1.0f + t.restitution) * (mb / (mb + M)) * up);
                if (lift > 0.05f) {
                    s.vy = std::max(s.vy, lift * upm);
                    s.falling = true, s.fromHover = false, s.settleSteps = 0;
                    r.liftVel = lift;
                }
            }
        }
    }
    // the step in sub-steps: the press (while the blade is in) and the ground's friction
    constexpr int kSub = 4;
    const float h = dt / float(kSub);
    float disp = 0;  // metres the enemy has gone along the normal within the step (the blade's depth less it)
    Vec3 moved{0, 0, 0};
    for (int i = 0; i < kSub; ++i) {
        Vec3 F{0, 0, 0};
        if (contact && !c.swept && c.depth > 0) {
            const float d = c.depth / upm - disp;
            if (d > 0) {
                // the press: the enemy made to move out along the normal at the blade's pressing speed (its share)
                // plus the overlap over tau, by the force that takes it there this sub-step (its ground friction
                // included), only ever pushing (never pulling), at most the player's force
                const float want = match * std::max(0.0f, dot(vb, n)) + d / tau;
                const float have = dot(vbody + v, n);
                float fn = want > have ? M * ((want - have) / h + muG) : 0.0f;
                fn = std::min(fn, Fmax);
                // the slide: the blade across the body drags it towards the blade's own speed across, by at most
                // friction times the press (Coulomb)
                const Vec3 vr = vb - (vbody + v);
                const Vec3 vti = vr - n * dot(vr, n);
                const float ft = std::min(mu * fn, M * hlen(vti) / h);
                F = n * fn + hnorm(vti) * ft;
                fnSum += fn, ftSum += ft;
            }
        }
        v = ground_step(v, F, M, muG, h);
        const float sp = hlen(v);
        if (sp > t.maxSpeed) v = v * (t.maxSpeed / sp);
        disp += dot(v, n) * h;
        moved += v * h;
        Fsum += F * (1.0f / float(kSub));
    }
    v.y = 0;
    s.velocity = v * upm;
    r.move = flat(moved * upm);
    r.normalForce = fnSum / float(kSub), r.tangentForce = ftSum / float(kSub);
    const Vec3 Fall = Fsum + J * (1.0f / dt);  // (the impulse spread over the step)
    r.force = hlen(Fall);
    r.dir = hnorm(Fall);
    s.touching = c.hit;
    s.normal = c.hit ? c.normal : Vec3{0, 0, 0};
    if (!contact || r.force <= 0) return r;
    // the lever: the contact's offset from the body's axis across the force, and its torque about the axis over the
    // body's inertia (a cylinder's, M R^2 / 2; feet planted: half of it turns)
    const Vec3 r0 = flat(c.point - c.axisPoint) * (1.0f / upm);
    const float R = std::max(0.05f, c.radius / upm);
    const float torque = r0.z * Fsum.x - r0.x * Fsum.z, jtau = r0.z * J.x - r0.x * J.z;
    const float I = 0.5f * M * R * R;
    r.side01 = std::clamp((r0.z * r.dir.x - r0.x * r.dir.z) / R, -1.0f, 1.0f);
    r.region = region_of(in.height01, r.side01);
    const float regionTurn = r.region == Region::Shoulder ? 1.6f : 1.0f;
    s.yawRate += 0.5f * regionTurn * (torque * dt + jtau) / I * (in.shield ? 0.3f : 1.0f);
    const float maxRate = t.maxTurnDeg * kPi / 180.0f / dt;
    s.yawRate = std::clamp(s.yawRate, -maxRate, maxRate);
    r.turnDeg = s.yawRate * dt * 180.0f / kPi;
    // the lean: the top goes the force's way, by the shove (the velocity it gained) and the press's acceleration
    const float regionLean = r.region == Region::Head ? 1.8f : r.region == Region::Legs ? 0.5f : 1.0f;
    const float regionBalance = r.region == Region::Legs ? 2.0f : r.region == Region::Head ? 1.2f : 1.0f;
    const float shove = hlen(J) / M + hlen(Fsum) / M * dt;  // m/s
    const float kick = regionLean * 0.7f * shove;
    s.leanVX += r.dir.z * kick;
    s.leanVZ += -r.dir.x * kick;
    // the balance: shoved hard enough within the recovery time, it staggers (a stumble the force's way). The shove that
    // counts is the speed it gained (the strike's, and the press's beyond holding a speed): a steady press against its
    // ground friction does not wear its balance down (2026-12-04: counted by the force, every press staggered it)
    const float gained = hlen(J) / M + std::max(0.0f, hlen(v) - hlen(v0 + J * (1.0f / M)));
    s.strain += gained * regionBalance;
    if (s.staggerLeft <= 0 && s.strain > p.stagger * p.balance) {
        s.staggerLeft = 0.6f;
        s.strain = 0;
        r.staggered = true;
        s.velocity = s.velocity + r.dir * (0.6f * upm);
        const float sp = hlen(s.velocity);
        if (sp > t.maxSpeed * upm) s.velocity = s.velocity * (t.maxSpeed * upm / sp);
        s.leanVX += r.dir.z * 6.0f;
        s.leanVZ += -r.dir.x * 6.0f;
    }
    const float maxLean = (s.staggerLeft > 0 ? t.staggerLeanDeg : t.maxLeanDeg) * kPi / 180.0f;
    s.leanX = std::clamp(s.leanX, -maxLean, maxLean);
    s.leanZ = std::clamp(s.leanZ, -maxLean, maxLean);
    return r;
}

// ---- the vertical (the floor's constraint and our own gravity), each step for an enemy pushed lately
struct VerticalIn {
    float overFloor = NAN;        // units above the floor under it (the game's line check); NaN: none found
    bool groundedAtTouch = true;  // on the floor when first touched (a flying enemy: never moved up or down by us)
    float ownVy = 0;              // its own vertical speed (actor +0x340, units a step)
    float ownGravity = 0;         // its own gravity (actor +0x374, units a step a step; 0: none)
    float aboveStart = NAN;       // units above where it stood when first touched (a hover is only higher than that: an
                                  // enemy at a ledge's edge, its centre over the drop, is not hovering)
};
enum class Vertical { None, Lift, Fall, Landed, Sunk, Hover, GaveUp, OwnMotion };
inline const char* vertical_name(Vertical v) {
    switch (v) {
    case Vertical::Lift: return "lifted (rising)";
    case Vertical::Fall: return "falling (our gravity)";
    case Vertical::Landed: return "landed on the floor";
    case Vertical::Sunk: return "under the floor: put back on it";
    case Vertical::Hover: return "hovering (its own state froze it in the air): brought down";
    case Vertical::GaveUp: return "held up by its own logic: left to it";
    case Vertical::OwnMotion: return "its own jump or fall: left to it";
    default: return "on the floor";
    }
}
// units up (+) or down (-) to add to its push this step; never below the floor
inline float vertical_step(const VerticalIn& in, const Tuning& t, State& s, Vertical& what) {
    what = Vertical::None;
    if (!in.groundedAtTouch || !std::isfinite(in.overFloor)) {
        s.falling = false, s.vy = 0, s.hoverSteps = 0;
        return 0;
    }
    const float dt = t.dt;
    const float g = in.ownGravity < -0.1f ? in.ownGravity / (dt * dt) : t.gravity;  // units/s^2 (negative)
    const bool ownMoving = std::fabs(in.ownVy) > 1.0f;
    if (s.falling) {
        // its own vertical motion took over on the way down (its own gravity): ours stops, so it never falls twice as fast
        if (ownMoving && s.vy <= 0) {
            s.falling = false, s.vy = 0;
            what = Vertical::OwnMotion;
            return 0;
        }
        if (s.fromHover && ++s.settleSteps > 20 && in.overFloor > s.settleGap - 2.0f) {
            s.falling = false, s.vy = 0, s.gaveUp = true;  // (brought down 20 steps, not lower: its own logic holds it)
            what = Vertical::GaveUp;
            return 0;
        }
        s.vy += g * dt;
        float dy = s.vy * dt;
        if (in.overFloor + dy <= 0.0f) {
            dy = -in.overFloor;
            s.falling = false, s.vy = 0, s.fromHover = false;
            what = Vertical::Landed;
            return dy;
        }
        what = s.vy > 0 ? Vertical::Lift : Vertical::Fall;
        return dy;
    }
    if (in.overFloor < -t.sinkTolerance) {
        s.hoverSteps = 0;
        what = Vertical::Sunk;
        return std::min(-in.overFloor, 20.0f);
    }
    if (in.overFloor > t.hoverTolerance && std::isfinite(in.aboveStart) && in.aboveStart > t.hoverTolerance &&
        std::fabs(in.ownVy) < 0.3f && !s.gaveUp) {
        s.floorSteps = 0;
        if (++s.hoverSteps >= 6) {
            if (++s.hoverTries > 3) {  // (put back up after three times brought down: its own logic holds it there)
                s.gaveUp = true;
                what = Vertical::GaveUp;
                return 0;
            }
            s.falling = true, s.fromHover = true, s.vy = 0, s.settleSteps = 0, s.settleGap = in.overFloor;
            what = Vertical::Hover;
            s.vy += g * dt;
            const float dy = std::max(s.vy * dt, -in.overFloor);
            return dy;
        }
        return 0;
    }
    if (ownMoving) what = Vertical::OwnMotion;
    s.hoverSteps = 0;
    if (std::fabs(in.overFloor) <= t.hoverTolerance && ++s.floorSteps > 30) s.hoverTries = 0;  // (a second on the floor)
    return 0;
}

// the push field's base for this step's push: the game zeroes an enemy's ccMove at the start of its collision pass only
// for bodies in its push list (cCcS::ClrCoHitInf 0200D3B8, before cCcS::ChkCo); an enemy pushed through its target
// bodies with its push body off kept ours, and each step's was added on top while the actor moved by the whole total
// every step (the 2026-12-04 audit: the push ran away, through walls and floors, and drifted on after the blade left).
// `cleared`: the game cleared it this step; else last step's own is taken back out
inline Vec3 push_base(Vec3 current, Vec3 lastAdded, bool cleared) { return cleared ? current : current - lastAdded; }

}  // namespace vr::blade_push
