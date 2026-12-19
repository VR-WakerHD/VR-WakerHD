// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
#include "vr_gait_clips.h"

#include <atomic>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "../mods/link_poses.h"
#include "../mods/story_resident_walk_clip.h"
#include "../runtime.h"

namespace vr::gait_clips {
namespace {
namespace wc = story_resident_walk_clip;
std::atomic<int> g_state{0};  // 0 not begun, 1 reading, 2 ready, 3 failed
body::RunCycle g_back;

// The clip as a body::RunCycle: each ankle and knee from its hip and each ankle's turn at kBins evenly spaced moments
// of the loop, in his frame (right, up, forward). The bfres skeleton's frame is his own facing heading 0: +z forward,
// his left +x (his right -x), its joints the same as the game's own matrices (a recorded standing step against the
// clip "wait" at frame 0: every leg joint within 0.02 units, the same turns). The stride (a loop's travel) below
bool build(const wc::Bytes& link, const wc::Bytes& anim, const char* name, body::RunCycle& out, std::string& why) {
    std::vector<wc::Bone> sk;
    if (!wc::skeleton(link, "cl", sk, why)) return false;
    wc::Clip c;
    if (!wc::clip(anim, name, c, why)) return false;
    if (c.frames < 4) return why = std::string(name) + ": too short", false;
    std::vector<int> track(sk.size(), -1);
    for (size_t i = 0; i < sk.size(); ++i)
        for (size_t k = 0; k < c.bones.size(); ++k)
            if (c.bones[k].name == sk[i].name) track[i] = int(k);
    const int hip[2] = {wc::index_of(sk, "LlegA_jnt"), wc::index_of(sk, "RlegA_jnt")};
    const int knee[2] = {wc::index_of(sk, "LlegB_jnt"), wc::index_of(sk, "RlegB_jnt")};
    const int ankle[2] = {wc::index_of(sk, "Lfoot_jnt"), wc::index_of(sk, "Rfoot_jnt")};
    for (int k = 0; k < 2; ++k)
        if (hip[k] < 0 || knee[k] < 0 || ankle[k] < 0) return why = "Link's leg joints not found", false;
    auto vec = [](const std::array<double, 3>& p) { return Vec3{float(p[0]), float(p[1]), float(p[2])}; };
    auto local = [](Vec3 v) { return Vec3{-v.x, v.y, v.z}; };  // (model -> his right, up, forward)
    auto rot = [](const wc::M3& m) {
        return from_basis(Vec3{float(m.m[0][0]), float(m.m[1][0]), float(m.m[2][0])},
                          Vec3{float(m.m[0][1]), float(m.m[1][1]), float(m.m[2][1])},
                          Vec3{float(m.m[0][2]), float(m.m[1][2]), float(m.m[2][2])});
    };
    const double frames = double(c.frames);  // (the loop: its last frame is its first again)
    out = body::RunCycle{};
    for (int b = 0; b < body::RunCycle::kBins; ++b) {
        const wc::World w = wc::fk(sk, wc::sample(sk, c, track, frames * (b + 0.5) / body::RunCycle::kBins));
        for (int k = 0; k < 2; ++k) {
            const Vec3 h = vec(w.pos[size_t(hip[k])]);
            out.bins[b].ankle[k] = local(vec(w.pos[size_t(ankle[k])]) - h);
            out.bins[b].knee[k] = local(vec(w.pos[size_t(knee[k])]) - h);
            out.bins[b].ankleRot[k] = rot(w.rot[size_t(ankle[k])]);
        }
    }
    const wc::World w0 = wc::fk(sk, wc::sample(sk, c, track, 0));
    out.leg = length(vec(w0.pos[size_t(knee[0])]) - vec(w0.pos[size_t(hip[0])])) +
              length(vec(w0.pos[size_t(ankle[0])]) - vec(w0.pos[size_t(knee[0])]));
    // The stride (travel in one loop): the game plays its runs in place and moves him on faster than the feet go (in his
    // own run the planted foot slides 0.68 of his travel, median, a recorded run), so a loop's travel is the game's
    // choice, not the feet's. Its forward run's: 233 to 239 units a loop at his full run (5.1 m/s at 100 units a metre;
    // 29 strides of runs 10 to 13) for a foot swing of 38 to 42 (its dash clip's 42.2): kStrideOverSwing. The back run's
    // the same way from its own swing (the drawn legs use the session's recorded forward run's ratio once there is one)
    constexpr float kStrideOverSwing = 5.6f, kStrideSpeed = 5.1f;
    out.length = kStrideOverSwing * body::cycle_span(out);
    out.speed = kStrideSpeed;
    out.valid = out.length > 1.0f && out.leg > 1.0f;
    if (!out.valid) return why = std::string(name) + ": no stride", false;
    return true;
}

void load(std::string path) {
    std::string why;
    wc::Bytes pack, link, anim;
    {
        std::ifstream f(path, std::ios::binary);
        if (!f) why = path + " can't be read";
        else pack.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    body::RunCycle back;
    if (why.empty() && link_poses::read_pack(pack, link, anim, why) && build(link, anim, "atndb", back, why)) {
        g_back = back;
        g_state.store(2, std::memory_order_release);
        LOG("[vr] gait clips: Link's own back run (atndb) read from the game files: a stride of %.1f units for a %.1f-unit "
            "leg, %.2f m/s as the game plays it", double(back.length), double(back.leg), double(back.speed));
        return;
    }
    g_state.store(3, std::memory_order_release);
    LOG("[vr] gait clips: Link's back run not read (%s): moving backwards fast, his feet go with his body", why.c_str());
}
}  // namespace

const body::RunCycle* back_run() {
    const int s = g_state.load(std::memory_order_acquire);
    if (s == 2) return &g_back;
    if (s == 0) {
        std::string path = link_poses::pack3d_path();
        int expect = 0;
        if (!path.empty() && g_state.compare_exchange_strong(expect, 1)) std::thread(load, std::move(path)).detach();
    }
    return nullptr;
}
}  // namespace vr::gait_clips
