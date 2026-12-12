#!/usr/bin/env python3
"""Package Android runtime objects and their exact link recipe, excluding game code.

Like desktop release packaging, the unchanged installer later links these objects
with the user's translated code. Nothing from libgamecode.a enters this payload.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("desktop_packaging", ROOT / "tools/release/package.py")
desktop = importlib.util.module_from_spec(spec)
spec.loader.exec_module(desktop)
NDK_REVISION = "30.0.16248370"
TRIPLES = {"arm64-v8a": "aarch64", "x86_64": "x86_64"}


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def link_arguments(build):
    lines = subprocess.check_output(["ninja", "-C", str(build), "-t", "commands", "wwhd"], text=True).splitlines()
    commands = [part.strip() for part in lines[-1].split(" && ")]
    matches = [command for command in commands if re.search(r'(^|\s)-o\s+"?libmain\.so"?(\s|$)', command)]
    if len(matches) != 1:
        raise ValueError("Cannot identify Android libmain.so link command")
    arguments = []
    for arg in desktop.split_command(matches[0]):
        if arg.startswith("@"):
            arguments.extend(desktop.split_command((build / arg[1:]).read_text().replace("\n", " ")))
        else:
            arguments.append(arg)
    return arguments


def recipe(arguments, build, sdk, strip, sub=None, normal=None):
    """Preserve object/library order, removing only host/output-specific options.
    sub/normal: a decomp build's link line (--decomp-build): its runtime objects whose stripped bytes are a normal
    object's (normal: {sha256: placeholder path}) take that one, the others go to sdk/SUB/; hooks_none.cpp's object
    becomes {decomp_glue} (setup's hooks and game units, tools/installer/decomp_setup.py)."""
    result, copied = [], {}
    glue = 0
    objects = gamecode = 0
    args = iter(arguments[1:])
    for arg in args:
        if arg == "-o":
            next(args)
            result.extend(["-o", "{out}"])
        elif arg.startswith(("--target=", "--sysroot=", "-Wl,-rpath,", "-ffile-prefix-map=")) or arg == "-g":
            continue
        elif arg == "-Xlinker":
            value = next(args)
            if not value.startswith("--dependency-file="):
                result.extend([arg, value])
        elif arg.startswith("-Wl,-soname,"):
            result.append("-Wl,-soname,libwwhdgame.so")
        elif arg.startswith("-"):
            result.append(arg)
        else:
            source = (build / arg).resolve()
            if sub is not None and source.name == "hooks_none.cpp.o":
                glue += 1
                result.append("{decomp_glue}")
                continue
            if source.name == "libgamecode.a":
                gamecode += 1
                result.append("{gamecode}")
                continue
            if not source.is_file() or source.suffix not in (".o", ".a", ".so"):
                raise ValueError("Unexpected Android link input: " + arg)
            if source not in copied:
                relative = Path("obj" if source.suffix == ".o" else "lib") / (str(len(copied)) + "-" + source.name)
                # Keep a shared library's basename: its SONAME must resolve to
                # the Android-installed dependency at load time.
                if source.suffix == ".so":
                    relative = Path("lib") / source.name
                if sub is not None and source.suffix != ".so":
                    relative = Path(sub) / relative
                destination = sdk / relative
                destination.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(source, destination)
                subprocess.run([str(strip), "--strip-debug", str(destination)], check=True)
                copied[source] = "{sdk}/" + relative.as_posix()
                if sub is not None and source.suffix != ".so" and digest(destination) in normal:
                    copied[source] = normal[digest(destination)]
                    destination.unlink()
                elif sub is None and normal is not None and source.suffix != ".so":
                    normal[digest(destination)] = copied[source]
                objects += source.suffix == ".o"
            result.append(copied[source])
    if not objects or gamecode != 1 or "-shared" not in result or "{out}" not in result:
        raise ValueError("Incomplete Android runtime link recipe")
    if sub is not None and glue != 1:
        raise ValueError("hooks_none.cpp is not on the decomp build's link line: configure it with "
                         "-DWWHD_DECOMP_RUNTIME_ONLY=ON")
    result.append("-Wl,-z,max-page-size=16384")
    return result


def is_bitcode(path):
    """a ThinLTO object, or an archive whose first object is one"""
    data = path.read_bytes() if path.suffix == ".a" else path.open("rb").read(4)
    if path.suffix != ".a":
        return data == b"BC\xc0\xde"
    offset = 8
    while offset + 60 <= len(data):  # (ar: a 60-byte header a member, its name and size in it, padded to even)
        name, size = data[offset:offset + 16].strip(), int(data[offset + 48:offset + 58])
        if name not in (b"/", b"//", b"/SYM64/"):
            return data[offset + 60:offset + 64] == b"BC\xc0\xde"
        offset += 60 + size + (size & 1)
    return False


def optimize_runtime(arguments, build, work):
    """(2026-12-11, the owner's rule: ThinLTO and PGO on every Quest build) A runtime built with LTO=1 is ThinLTO bitcode
    of the NDK's clang 21: the headset's own linker (LLVM 20) cannot be given it, nor llvm-strip. So the runtime's ThinLTO
    runs here, in a relocatable link (ld.lld -r): every bitcode object and archive of the link line becomes one ordinary
    object with all its symbols kept, which takes the place of the first. The game code is not in it: the headset compiles
    and optimizes that as before."""
    inputs, rest, skip = [], [], False
    for arg in arguments:
        path = None if skip or arg.startswith("-") else (build / arg)
        skip = arg in ("-o", "-Xlinker", "-z", "-u")
        if path is not None and path.suffix in (".o", ".a") and path.name != "libgamecode.a" and is_bitcode(path):
            if not inputs:
                rest.append(None)  # (its place)
            if arg not in inputs:
                inputs.append(arg)
            continue
        if arg == "-flto=thin" or arg.startswith("-Wl,--thinlto-"):
            continue
        rest.append(arg)
    if not inputs:
        raise ValueError("--runtime-thinlto: no ThinLTO object on the link line (build with LTO=1)")
    leftover = [a for a in rest if a and not a.startswith("-") and (build / a).suffix == ".o"]
    merged = (work / "wwhd_runtime.o").resolve()
    keep = [a for a in arguments[1:] if a.startswith(("--target=", "--sysroot=", "-march=", "-mtune=", "-O", "-f"))
            and not a.startswith("-flto")]
    response = work / "wwhd_runtime.rsp"
    response.write_text("\n".join('"%s"' % a for a in inputs) + "\n")
    subprocess.run([arguments[0], *keep, "-flto=thin", "-fuse-ld=lld", "-nostdlib", "-r", "@" + str(response.resolve()),
                    "-o", str(merged)], check=True, cwd=build)
    if merged.read_bytes()[:4] != b"\x7fELF":
        raise ValueError("--runtime-thinlto: the runtime was not compiled")
    print("runtime ThinLTO: %d objects and archives -> %s (%d MiB), %d other objects as they are"
          % (len(inputs), merged.name, merged.stat().st_size >> 20, len(leftover)))
    return [str(merged) if a is None else a for a in rest]


def unit_flags(build, source, decomp_dir):
    """how setup compiles a game unit / hooks.cpp (the build's compile command of SOURCE, as the desktop release's
    package.py --decomp-build), without the host's target and sysroot: the app's compiler adds its own"""
    args, src = desktop.compile_entry(str(build), source)
    mapping = {str(ROOT / "runtime/include"): "{sdk}/include", str(ROOT / "runtime/src"): "{sdk}/decomp/include",
               str(ROOT / "tools/decomp_build"): "{tools}/decomp_build", str(build / "decomp"): "{out}",
               decomp_dir: "{decomp}"}
    flags = desktop.portable_flags(args, src, mapping)
    return [a for a in flags if not a.startswith(("--target=", "--sysroot=", "--gcc-toolchain=")) and a != "-g"]


def decomp_parts(build, sdk, strip, sub, fast, normal):
    """one runtime-only decomp build (android/build_native.sh DECOMP=1 DECOMP_RUNTIME_ONLY=1): its link line, unit and
    hooks flags; returns (decompilation folder, parts)"""
    build = build.resolve()
    cache = lambda key: desktop.cache_value(str(build), key)
    if not (desktop.on(cache("WWHD_DECOMP")) and desktop.on(cache("WWHD_DECOMP_RUNTIME_ONLY"))):
        raise ValueError("%s: configure it with -DWWHD_DECOMP=ON -DWWHD_DECOMP_RUNTIME_ONLY=ON" % build)
    if desktop.on(cache("WWHD_DECOMP_FAST")) != fast:
        raise ValueError("%s: %s" % (build, "--decomp-fast-build needs -DWWHD_DECOMP_FAST=ON" if fast
                                     else "--decomp-build is the plain decomp build (-DWWHD_DECOMP_FAST=OFF)"))
    ddir = cache("WWHD_DECOMP_DIR")
    link = recipe(link_arguments(build), build, sdk, strip, sub=sub, normal=normal)
    return ddir, {"link": link, "unit_flags": unit_flags(build, "tools/decomp_build/flags_probe.cpp", ddir),
                  "hooks_flags": unit_flags(build, "tools/decomp_build/hooks_none.cpp", ddir)}


def add_decomp(sdk, dbuild, fbuild, strip, normal):
    """The decomp version's parts (tools/android/decomp_android.py; the desktop's package.py add_decomp): sdk/decomp
    (plain) and sdk/decomp-fast objects that differ from the normal runtime's, the decomp headers, the source pin.
    No game code: the builds have no units and the stub game code is {gamecode}. Returns the manifest's "decomp"."""
    ddir, entry = decomp_parts(dbuild, sdk, strip, "decomp", False, normal)
    if fbuild:
        fdir, fast = decomp_parts(fbuild, sdk, strip, "decomp-fast", True, normal)
        if Path(fdir).resolve() != Path(ddir).resolve():
            raise ValueError("--decomp-fast-build: another decompilation than --decomp-build's")
        entry["fast"] = fast
    for h in sorted((ROOT / "runtime/src/decomp").glob("*.h")):
        destination = sdk / "decomp/include/decomp" / h.name
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(h, destination)
    pin, _ = desktop.decomp_source_pin(ddir)
    entry.update(pin)
    return entry


def package(build, ndk, abi, output, decomp_build=None, decomp_fast_build=None, profile=None, lto=False,
            runtime_lto=False):
    build, ndk, output = build.resolve(), ndk.resolve(), output.resolve()
    if output.exists():
        raise ValueError("Output must be a new directory")
    if output.is_relative_to(build) or build.is_relative_to(output):
        raise ValueError("Runtime output must be separate from native build")
    properties = {key.strip(): value.strip() for key, value in
                  (line.split("=", 1) for line in (ndk / "source.properties").read_text().splitlines() if "=" in line)}
    if properties.get("Pkg.Revision", "").strip() != NDK_REVISION:
        raise ValueError("Unexpected NDK revision")
    tools = list(ndk.glob("toolchains/llvm/prebuilt/*/bin/llvm-strip"))
    if len(tools) != 1:
        raise ValueError("NDK llvm-strip not uniquely located")
    arguments = link_arguments(build)
    target = next((arg for arg in arguments if arg.startswith("--target=")), "")
    if not target.startswith("--target=" + TRIPLES[abi]) or not target.endswith("android33"):
        raise ValueError("Native build architecture/API differs from requested runtime")
    output.mkdir(parents=True)
    assets = output / "assets"
    assets.mkdir()
    with tempfile.TemporaryDirectory(dir=output) as temporary:
        root = Path(temporary)
        sdk = root / "sdk"
        sdk.mkdir()
        if runtime_lto:
            (root / "lto").mkdir()
            arguments = optimize_runtime(arguments, build, root / "lto")
        flags = [arg for arg in desktop.gamecode_flags(str(build)) if not arg.startswith("--target=") and arg != "-g"]
        # (a build with PGO=<profile>: the runtime's objects are compiled with it. The game code's own profile is a file of
        # this package, added on the headset, never this machine's path)
        flags = [arg for arg in flags if not arg.startswith(("-fprofile-instr-use", "-Wno-profile-instr-", "-flto"))]
        if "-fPIC" not in flags:
            flags.append("-fPIC")
        normal = {}
        manifest = {"schema": 1, "host_api": 1, "abi": abi, "api": 33, "ndk_revision": NDK_REVISION,
                    "gamecode_cflags": flags, "link": recipe(arguments, build, sdk, tools[0], normal=normal)}
        if decomp_build:
            manifest["decomp"] = add_decomp(sdk, Path(decomp_build), Path(decomp_fast_build) if decomp_fast_build else None,
                                            tools[0], normal)
        shutil.copytree(ROOT / "runtime/include", sdk / "include")
        if profile is not None:
            # (PGO on the headset: setup_adapter.py compile, which falls back to no profile. Not among the
            # compile flags: every other user of them compiles as without it)
            (sdk / "pgo").mkdir()
            shutil.copyfile(profile, sdk / "pgo/game.profdata")
            manifest["gamecode_profile"] = "pgo/game.profdata"
        if lto:
            manifest["gamecode_lto"] = True  # (ThinLTO across the game code, linked on the headset: with a fallback too)
        # Hash runtime objects, libraries, headers and flags, not a git label.
        manifest["files"] = {str(path.relative_to(sdk)): digest(path) for path in sorted(sdk.rglob("*")) if path.is_file()}
        identity = hashlib.sha256(json.dumps(manifest, sort_keys=True).encode()).hexdigest()
        manifest["identity"] = identity
        (sdk / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
        with zipfile.ZipFile(assets / "runtime-sdk.zip", "w", zipfile.ZIP_DEFLATED) as bundle:
            for path in sorted(sdk.rglob("*")):
                if path.is_file():
                    bundle.write(path, path.relative_to(root))
        metadata = {"schema": 1, "host_api": 1, "identity": identity, "abi": abi, "api": 33,
                    "sha256": digest(assets / "runtime-sdk.zip"),
                    "installed_bytes": sum(path.stat().st_size for path in sdk.rglob("*") if path.is_file()),
                    "archive_bytes": (assets / "runtime-sdk.zip").stat().st_size}
        (assets / "runtime-sdk.json").write_text(json.dumps(metadata, indent=2) + "\n")
    return metadata


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", required=True, type=Path)
    parser.add_argument("--ndk", required=True, type=Path)
    parser.add_argument("--abi", required=True, choices=TRIPLES)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--profile", type=Path, help="the game code's profile (tools/android/pgo_profile.py), "
                        "which the headset compiles the game with")
    parser.add_argument("--thinlto", action="store_true", help="the headset links the game code with ThinLTO")
    parser.add_argument("--runtime-thinlto", action="store_true", help="a build with LTO=1: the runtime's ThinLTO done "
                        "here, shipped as one ordinary object")
    parser.add_argument("--decomp-build", type=Path, help="the runtime-only plain decomp build (android/build_native.sh "
                        "DECOMP=1 DECOMP_RUNTIME_ONLY=1, its game folder): setup can then build the decomp version")
    parser.add_argument("--decomp-fast-build", type=Path, help="with --decomp-build: the same with DECOMP_FAST=1 (setup's "
                        "default mode)")
    args = parser.parse_args()
    if args.decomp_fast_build and not args.decomp_build:
        parser.error("--decomp-fast-build needs --decomp-build")
    print(json.dumps(package(args.build, args.ndk, args.abi, args.out, args.decomp_build, args.decomp_fast_build,
                             args.profile, args.thinlto, args.runtime_thinlto), indent=2))


if __name__ == "__main__":
    main()
