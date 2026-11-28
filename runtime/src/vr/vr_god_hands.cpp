// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// God Hands: the view between the threads, and the hand shapes copied from Link's hand in the player's own game files
// (vr_god_hands.h). Nothing of the game's model is kept in the repository or the downloads: it is read from the
// game's permanent_3d.pack (Link.szs > Link.bfres, model "hands") on the player's device, once.
#include "vr_god_hands.h"

#include <atomic>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>

#include "gcmodel/gcm_io.h"
#include "gcmodel/gcmodel.h"
#include "mods/content.h"
#include "mods/player_model_packages.h"
#include "runtime.h"

namespace vr::god_hands {
namespace {
std::mutex g_mu;
View g_view;

// Link's open hand and his fist (the "hands" model's shapes on cl_LhandG and cl_LhandC). Their geometry is a left
// hand's (the thumb on +Y, the palm on +Z, the side the thumb lies on: vr_god_hands.h model_to_grip): our left hand uses
// it as it is, our right its mirror image across Y (until 2026-11-22 the other way round: palms out in the headset)
constexpr const char* kOpenShape = "Polygon5";
constexpr const char* kFistShape = "Polygon1";
constexpr float kCell = 0.6f;  // (model units) the simplification's grid: the fingers stay apart (0.9 merged them)
constexpr int kSmooth = 1;     // smoothing passes: rounded, the fingers kept
// Link's own open hands as the game draws them (vr_god_hands.h kDrawnOpenMesh): his body model's hand shapes, in their
// joints' own space, kept as they are (no grid, no smoothing: the handheld GamePad's cut-out lies exactly on his hand)
constexpr const char* kDrawnOpenShape[2] = {"cl_LhandA__ear_5_", "cl_RhandA__ear_6_"};
constexpr float kExactCell = 0.01f;
Mesh g_meshes[kMeshCount];
std::atomic<int> g_state{0};   // 0 not asked, 1 reading, 2 read, 3 failed

void load() {
    try {
        const auto pack = mods::player_model_packages::game_pack(mods::content::game_root_path());
        if (pack.empty()) throw std::runtime_error("the game's permanent_3d.pack wasn't found");
        std::ifstream f(pack, std::ios::binary);
        const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (bytes.empty()) throw std::runtime_error("the game's permanent_3d.pack couldn't be read");
        const auto szs = gcmodel::link_szs(bytes);
        if (szs.empty()) throw std::runtime_error("no Link.szs in permanent_3d.pack");
        const auto files = gcmodel::sarc_read(gcmodel::yaz0_decode(szs));
        const auto it = files.find("Link.bfres");
        if (it == files.end()) throw std::runtime_error("no Link.bfres in Link.szs");
        const auto open = gcmodel::shape_mesh(it->second, "hands", kOpenShape);
        const auto fist = gcmodel::shape_mesh(it->second, "hands", kFistShape);
        g_meshes[0] = simplify(open.points, open.triangles, kCell, kSmooth);  // left: as it is
        g_meshes[1] = simplify(fist.points, fist.triangles, kCell, kSmooth);
        g_meshes[2] = mirror_y(g_meshes[0]);                                 // right: mirrored
        g_meshes[3] = mirror_y(g_meshes[1]);
        if (g_meshes[0].tris.empty() || g_meshes[1].tris.empty()) throw std::runtime_error("the hand shapes came out empty");
        for (int side = 0; side < 2; ++side) {
            const auto drawn = gcmodel::shape_mesh(it->second, "cl", kDrawnOpenShape[side], true);
            g_meshes[kDrawnOpenMesh[side]] = simplify(drawn.points, drawn.triangles, kExactCell, 0);
            if (g_meshes[kDrawnOpenMesh[side]].tris.empty()) throw std::runtime_error("Link's drawn open hand came out empty");
        }
        LOG("[vr god hands] Link's own open hands as the game draws them (for the handheld GamePad's touching hand): left "
            "%zu, right %zu triangles", g_meshes[kDrawnOpenMesh[0]].tris.size(), g_meshes[kDrawnOpenMesh[1]].tris.size());
        LOG("[vr god hands] Link's hand copied from the game files: open %zu -> %zu triangles, fist %zu -> %zu",
            open.triangles.size(), g_meshes[0].tris.size(), fist.triangles.size(), g_meshes[1].tris.size());
        g_state = 2;
    } catch (const std::exception& e) {
        LOG("[vr god hands] Link's hand not read: %s (the Cyclos Hands aren't drawn)", e.what());
        g_state = 3;
    }
}
}  // namespace

void set_view(const View& v) {
    std::lock_guard<std::mutex> lock(g_mu);
    g_view = v;
}
bool view(View& out) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_view.visible) return false;
    out = g_view;
    return true;
}
bool meshes(const Mesh*& out) {
    int expected = 0;
    if (g_state.compare_exchange_strong(expected, 1)) std::thread(load).detach();
    if (g_state.load() != 2) return false;
    out = g_meshes;
    return true;
}

}  // namespace vr::god_hands
