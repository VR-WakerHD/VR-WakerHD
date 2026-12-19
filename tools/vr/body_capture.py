#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
# credit required, see LICENSE-VR.md.
"""Reads a body capture (WWHD_VR_CAPTURE_BODY, docs/VR_BODY_IK.md "The body capture") and prints a summary.

Layout (little-endian): the header "WWVRBODY" + u32 version (1), then one record per logic step:
  u32 tag "BSTP", u64 step, u32 Link's action (daPyProc), u32 flags,
  f32 x10: Link's position (3), heading, body yaw, arm weight left, right, world scale, joint set left, right,
  f32 x8: the mapping: anchor (3), heading, units per metre, origin (3),
  f32 x7: headset pose in tracking space (position 3, orientation x y z w),
  f32 x28: left grip, left aim, right grip, right aim (7 each),
  u16 joint count n, f32 n*12 animated joint matrices (3x4 rows), f32 n*12 joint matrices as VR left them,
  (version 2) f32 x32: the body estimate (runtime/src/vr/vr_body_estimate.h): head joint, neck, shoulder centre,
  left shoulder, right shoulder (3 each), head yaw, chest yaw, pelvis yaw, crouch, lean forward, lean right,
  clavicle forward/up left, right, elbow natural/animation/posed left, right (radians), flags (1 valid, 2/4 natural
  elbow L/R, 8/16 animation's, 32/64 posed).
  (version 3) u16 drawn count m, f32 m*12: his body as last drawn (a frame's, after the per-frame corrections), f32 x7:
  the view's head it was drawn for (game space: position 3, orientation x y z w). m is 0 when no frame was drawn.
  (version 4) u16 x3: the held item (the game's item number; 0x100 none), his body model's draws since the step
  before, and how many of them the frame pass corrected (a draw it did not is the game's own pose at his own size).
Flags: 1 headset pose, 2/4 left/right controller active, 8 third person, 16 play view, 32 first-person play,
  64 hideBody, 128 showBody, 256 hideArms, 512 detachedArms, 1024 matchLinkBody, 2048 locked on,
  4096/8192 left/right held through a gap, 16384 input valid.

Usage: body_capture.py <file> [--steps]   (--steps: one line per step)
"""
import math
import struct
import sys
from collections import Counter

HEAD = struct.Struct("<4sQII")
FLOATS_FIXED = 10 + 8 + 7 + 28

FLAG_NAMES = [(1, "head"), (2, "L"), (4, "R"), (8, "3rd"), (16, "play"), (32, "1st"), (64, "hideBody"),
              (128, "showBody"), (256, "hideArms"), (512, "detached"), (1024, "matchBody"), (2048, "lock"),
              (4096, "Lheld"), (8192, "Rheld"), (16384, "input")]

# bones (parent, child) whose length should never change: upper arms, forearms, thighs, shins
BONES = {"L upper arm": (6, 7), "L forearm": (7, 8), "R upper arm": (10, 11), "R forearm": (11, 12),
         "L thigh": (32, 33), "L shin": (33, 34), "R thigh": (37, 38), "R shin": (38, 39)}
FEET = (34, 35, 39, 40)


def read_records(path):
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"WWVRBODY":
        raise SystemExit(f"{path}: not a body capture")
    version, = struct.unpack_from("<I", data, 8)
    if version not in (1, 2, 3, 4):
        raise SystemExit(f"{path}: version {version}, this reader knows 1 to 4")
    at = 12
    while at + HEAD.size <= len(data):
        tag, step, proc, flags = HEAD.unpack_from(data, at)
        if tag != b"BSTP":
            raise SystemExit(f"{path}: bad record at byte {at}")
        at += HEAD.size
        if at + FLOATS_FIXED * 4 + 2 > len(data):
            break  # (a record cut off at the end: the game was closed mid-write)
        fixed = struct.unpack_from(f"<{FLOATS_FIXED}f", data, at)
        at += FLOATS_FIXED * 4
        n, = struct.unpack_from("<H", data, at)
        at += 2
        if at + n * 12 * 4 * 2 > len(data):
            break
        anim = struct.unpack_from(f"<{n * 12}f", data, at)
        at += n * 12 * 4
        out = struct.unpack_from(f"<{n * 12}f", data, at)
        at += n * 12 * 4
        est = None
        if version >= 2:
            if at + 32 * 4 > len(data):
                break
            est = struct.unpack_from("<32f", data, at)
            at += 32 * 4
        drawn, drawnHead = None, None
        if version >= 3:
            if at + 2 > len(data):
                break
            m, = struct.unpack_from("<H", data, at)
            at += 2
            if at + (m * 12 + 7) * 4 > len(data):
                break
            drawn = struct.unpack_from(f"<{m * 12}f", data, at) if m else None
            at += m * 12 * 4
            drawnHead = struct.unpack_from("<7f", data, at)
            at += 7 * 4
        item, draws, corrected = None, None, None
        if version >= 4:
            if at + 6 > len(data):
                break
            item, draws, corrected = struct.unpack_from("<3H", data, at)
            at += 6
        yield {"step": step, "proc": proc, "flags": flags, "fixed": fixed, "n": n, "anim": anim, "out": out, "est": est,
               "drawn": drawn, "drawnHead": drawnHead, "item": item, "draws": draws, "corrected": corrected}


def joint_pos(m, j):
    b = j * 12
    return (m[b + 3], m[b + 7], m[b + 11])


def dist(a, b):
    return math.sqrt(sum((x - y) ** 2 for x, y in zip(a, b)))


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    per_step = "--steps" in sys.argv[2:]
    records = 0
    procs = Counter()
    first = last = None
    gaps = 0
    prev_step = None
    bone_dev = {k: 0.0 for k in BONES}
    foot_moved = 0.0
    arm_written = 0
    est_n = 0
    est_twist = []
    est_steps = {"chest": [], "pelvis": []}
    prev_est = None
    for r in read_records(sys.argv[1]):
        records += 1
        procs[r["proc"]] += 1
        first = r["step"] if first is None else first
        last = r["step"]
        if prev_step is not None and r["step"] != prev_step + 1:
            gaps += 1
        prev_step = r["step"]
        anim, out, n = r["anim"], r["out"], r["n"]
        for name, (p, c) in BONES.items():
            if c < n:
                d = abs(dist(joint_pos(out, p), joint_pos(out, c)) - dist(joint_pos(anim, p), joint_pos(anim, c)))
                bone_dev[name] = max(bone_dev[name], d)
        for j in FEET:
            if j < n:
                foot_moved = max(foot_moved, dist(joint_pos(out, j), joint_pos(anim, j)))
        if any(anim[j * 12:(j + 1) * 12] != out[j * 12:(j + 1) * 12] for j in (6, 7, 8, 10, 11, 12) if j < n):
            arm_written += 1
        e = r["est"]
        if e is not None and int(e[31]) & 1:
            est_n += 1
            est_twist.append(abs(math.degrees(math.remainder(e[16] - e[15], 2 * math.pi))))
            if prev_est is not None:
                est_steps["chest"].append(abs(math.degrees(math.remainder(e[16] - prev_est[16], 2 * math.pi))))
                est_steps["pelvis"].append(abs(math.degrees(math.remainder(e[17] - prev_est[17], 2 * math.pi))))
            prev_est = e
        else:
            prev_est = None
        if per_step:
            fx = r["fixed"]
            flags = " ".join(name for bit, name in FLAG_NAMES if r["flags"] & bit)
            print(f"step {r['step']}: action 0x{r['proc']:X}, Link at {fx[0]:.1f} {fx[1]:.1f} {fx[2]:.1f} heading "
                  f"{math.degrees(fx[3]):.1f}, body yaw {math.degrees(fx[4]):.1f}, arm weights {fx[5]:.2f} {fx[6]:.2f}, "
                  f"{flags}")
    if not records:
        raise SystemExit("no records")
    print(f"{records} steps ({first} to {last}, {gaps} gaps), {records / 30:.1f} s")
    print("actions: " + ", ".join(f"0x{p:X} x{c}" for p, c in procs.most_common(12)))
    print(f"steps with the arms written by VR: {arm_written}")
    print("bone length change, VR against the animation (worst, units): " +
          ", ".join(f"{k} {v:.3f}" for k, v in bone_dev.items()))
    print(f"feet moved from the game's place (worst, units): {foot_moved:.3f}")
    if est_n:
        est_twist.sort()
        print(f"body estimate in {est_n} steps: chest turned from the head median {est_twist[len(est_twist) // 2]:.0f} deg, "
              f"most {est_twist[-1]:.0f}; most change per step: chest "
              f"{max(est_steps['chest'] or [0]):.1f}, pelvis {max(est_steps['pelvis'] or [0]):.1f} deg")


if __name__ == "__main__":
    main()
