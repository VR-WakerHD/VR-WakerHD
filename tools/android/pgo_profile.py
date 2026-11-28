#!/usr/bin/env python3
"""Turns a recording session's raw profiles into the profile a Quest build uses (android/build_native.sh PGO=<file>).

usage: tools/android/pgo_profile.py OUT.profdata RAW.profraw [RAW.profraw ...]

Recorded with the instrumented VR build (VR=1 PGO=generate), on a phone with Play Flat or on a headset. Only the game's
own code is kept, and of it only the functions that ran (2026-11-27, the owner: the game logic is what we optimize):
  - the game's functions (build/gen: f_XXXXXXXX, f_XXXXXXXX_orig); the runtime, the renderer and the VR code are left
    out, so they are compiled exactly as without a profile (a phone's session never runs the headset's paths, and a
    function the profile has with no counts is optimized as cold: smaller, slower);
  - of those, only the ones with a count above zero: a game area the session never visited is compiled as before, not
    as cold.
The NDK's own llvm-profdata (the compiler that reads the profile) does every step: raw profiles merged, written as
text, filtered here, read back. Prints what was kept and dropped, and the game code's share of the counted work.
"""
import os
import re
import subprocess
import sys
import tempfile

GAME = re.compile(r"f_[0-9A-F]{8}(_orig)?")


def llvm_profdata():
    sdk = os.environ.get("ANDROID_HOME") or os.environ.get("ANDROID_SDK_ROOT") or os.path.expanduser("~/Android/Sdk")
    ndk_root = os.path.join(sdk, "ndk")
    version = os.environ.get("NDK_VERSION") or sorted(os.listdir(ndk_root))[-1]
    tool = os.path.join(ndk_root, version, "toolchains", "llvm", "prebuilt", "linux-x86_64", "bin", "llvm-profdata")
    if not os.path.exists(tool):
        sys.exit(f"llvm-profdata not found: {tool}")
    return tool


def out_started(out):
    return any(name is not None for name, _ in out)


def records(text):
    """The text profile's records: (name, lines). Each starts with its name, then '# Func Hash:' and its numbers."""
    out, name, lines = [], None, []
    for line in text.splitlines(keepends=True):
        if name is None:
            if (line.startswith("#") or line.startswith(":")) and not out_started(out):  # (the header: ':fe', comments)
                out.append((None, [line]))
                continue
            if line.strip():
                name, lines = line.strip(), [line]
            continue
        if not line.strip():
            out.append((name, lines + [line]))
            name, lines = None, []
        else:
            lines.append(line)
    if name is not None:
        out.append((name, lines))
    return out


def counts(lines):
    """A record's counters (after '# Num Counters:'), as ints; its value-profile data is not a counter."""
    nums, after, n = [], False, None
    for line in lines[1:]:
        s = line.strip()
        if s.startswith("# Num Counters:"):
            after = True
            continue
        if s.startswith("#"):
            if after and n is not None and len(nums) >= n:
                break
            continue
        if after:
            if n is None:
                n = int(s)
            else:
                nums.append(int(s))
                if len(nums) >= n:
                    break
    return nums


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    out, raws = sys.argv[1], sys.argv[2:]
    tool = llvm_profdata()
    with tempfile.TemporaryDirectory() as tmp:
        merged = os.path.join(tmp, "all.profdata")
        subprocess.run([tool, "merge", "-o", merged, *raws], check=True)
        text = subprocess.run([tool, "merge", "--text", "-o", "-", merged], check=True, capture_output=True,
                              text=True).stdout
        kept, game_zero, other, game_work, all_work = [], 0, 0, 0, 0
        header = []
        for name, lines in records(text):
            if name is None:
                header += lines
                continue
            c = counts(lines)
            work = sum(c)
            all_work += work
            if not GAME.fullmatch(name.split(";")[-1].split(":")[-1]):
                other += 1
                continue
            if not any(c):
                game_zero += 1
                continue
            game_work += work
            kept.append("".join(lines))
        if not kept:
            sys.exit("no game function with counts: was the recording build instrumented, and the game played?")
        filtered = os.path.join(tmp, "game.proftext")
        with open(filtered, "w") as f:
            f.write("".join(header))
            f.write("\n".join(k.rstrip("\n") for k in kept) + "\n")
        subprocess.run([tool, "merge", "-o", out, filtered], check=True)
    share = 100.0 * game_work / all_work if all_work else 0.0
    print(f"{out}: {len(kept)} game functions kept (they ran); {game_zero} game functions dropped (never ran: compiled "
          f"as without a profile); {other} other functions dropped (runtime, renderer, VR). The game code: {share:.1f}% "
          f"of the counted work")
    # (the check: every game function has its record, ran or not. The game code's share of the counted work is no test:
    # the counters count branches, not time, and the runtime's loops (texture decoding, shader translation, each draw's
    # work) count far more of them; a good session measured 10 %)
    gen = os.environ.get("GEN_DIR", "build/gen")
    defined = 0
    if os.path.isdir(gen):
        for f in os.listdir(gen):
            if f.startswith("code_") and f.endswith(".c"):
                with open(os.path.join(gen, f), errors="replace") as src:
                    defined += sum(1 for line in src if re.match(r"void f_[0-9A-F]{8}\(Cpu", line))
    recorded = len(kept) + game_zero
    if defined:
        print(f"records: {recorded} of the {defined} game functions in {gen} ({100.0 * recorded / defined:.0f} %)")
        if recorded < 0.9 * defined:
            print("warning: game functions without a record: the recording build lost them (it must link without "
                  "--gc-sections: CMakeLists.txt WWHD_PGO_GENERATE), or it was built from other game code")


if __name__ == "__main__":
    main()
