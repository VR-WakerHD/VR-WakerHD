// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
//
// Link's own directional running from the player's game files (docs/VR_BODY_IK.md "Moving backwards"): the game's
// back run (LkAnm.bfres "atndb", his Z-targeted dash backwards, his feet still facing forward) as a body::RunCycle, for
// the drawn legs when his body moves backwards faster than steps keep up. Read once on a thread of its own after the
// game has opened its 3D pack (link_poses::pack3d_path); nothing of the game is stored.
#pragma once
#include "vr_body_estimate.h"

namespace vr::gait_clips {
// The back run, or nullptr until it has been read (or when it can't be: logged once)
const body::RunCycle* back_run();
}  // namespace vr::gait_clips
