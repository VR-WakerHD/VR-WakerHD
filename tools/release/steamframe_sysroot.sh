#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
# credit required, see LICENSE-VR.md.
# Makes build/steamframe-sysroot and build/release-tools/steamframe-toolchain.cmake: the Steam Frame - Native (SteamOS
# arm64) cross build from x86_64 Linux with zig (aarch64-linux-gnu.2.35). Arch Linux ARM's Vulkan loader, curl and
# window-system packages (checksums from its repository lists) and SDL3 built with zig. Needs
# build/release-tools/zig-x86_64-linux-0.16.0 and SDL3-3.4.18 (or downloads SDL3's source, checked).
set -euo pipefail
R="$(cd "$(dirname "$0")/../.." && pwd)"
T="$R/build/release-tools"; S="$R/build/steamframe-sysroot"
Z="$T/zig-x86_64-linux-0.16.0/zig"; TG=aarch64-linux-gnu.2.35
[ -x "$Z" ] || { echo "no zig at $Z"; exit 1; }
export ZIG_GLOBAL_CACHE_DIR="$T/zig-cache"
M=http://mirror.archlinuxarm.org/aarch64
mkdir -p "$S/pkgs" "$T/zbin-a64"; cd "$S/pkgs"
for r in core extra; do curl -fsSL -o "$r.db.tar.gz" "$M/$r/$r.db"; tar -tzf "$r.db.tar.gz" > "$r.list"; done
for n in vulkan-icd-loader vulkan-headers curl libx11 xorgproto libxcb wayland; do
    p=
    for r in extra core; do p="$(grep -E "^$n-[0-9:][^/]*/\$" "$r.list" | head -1 || true)"; [ -n "$p" ] && break; done
    [ -n "$p" ] || { echo "no package $n"; exit 1; }
    tar -xzOf "$r.db.tar.gz" "${p}desc" > desc
    f="$(awk '/%FILENAME%/{getline; print; exit}' desc)"; s="$(awk '/%SHA256SUM%/{getline; print; exit}' desc)"
    [ -f "$f" ] || curl -fsSL -o "$f" "$M/$r/$f"
    echo "$s  $f" | sha256sum -c -
    tar -xf "./$f" --force-local -C "$S" usr
done
for k in cc:cc cxx:c++ ar:ar ranlib:ranlib; do
    t=; case "${k%%:*}" in cc|cxx) t=" -target $TG" ;; esac
    printf '#!/bin/sh\nexec "%s" %s%s "$@"\n' "$Z" "${k##*:}" "$t" > "$T/zbin-a64/z${k%%:*}"; chmod +x "$T/zbin-a64/z${k%%:*}"
done
base() { cat <<E
# Steam Frame - Native cross build from x86_64 Linux with zig ($TG); made by tools/release/steamframe_sysroot.sh
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_C_COMPILER $T/zbin-a64/zcc)
set(CMAKE_CXX_COMPILER $T/zbin-a64/zcxx)
set(CMAKE_AR $T/zbin-a64/zar)
set(CMAKE_RANLIB $T/zbin-a64/zranlib)
E
}
base > "$S/toolchain-sdl.cmake"
cd "$S"
if [ ! -d SDL3-3.4.18 ]; then
    [ -f "$T/sdl3.tar.gz" ] || curl -fsSL -o "$T/sdl3.tar.gz" https://github.com/libsdl-org/SDL/releases/download/release-3.4.18/SDL3-3.4.18.tar.gz
    echo "9c75cf16330322c217dedd2e0609f1124f1b54b8633e763467b4684d0f4334a3  $T/sdl3.tar.gz" | sha256sum -c -
    tar -xzf "$T/sdl3.tar.gz"
fi
export PKG_CONFIG_LIBDIR=/usr/lib/pkgconfig:/usr/share/pkgconfig
cmake -S SDL3-3.4.18 -B sdl3-build -G Ninja "-DCMAKE_TOOLCHAIN_FILE=$S/toolchain-sdl.cmake" -DCMAKE_BUILD_TYPE=Release \
    -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF "-DCMAKE_C_FLAGS=-idirafter /usr/include" \
    -DCMAKE_LINK_DEPENDS_USE_LINKER=OFF "-DCMAKE_INSTALL_PREFIX=$S/sdl3" > sdl3-config.log 2>&1
cmake --build sdl3-build > sdl3-build.log 2>&1
cmake --install sdl3-build > /dev/null
cmake --install sdl3-build --prefix "$S/usr" > /dev/null
{ base; cat <<E
# libraries, headers and packages only from the arm64 sysroot; programs (python, wayland-scanner) from the host
set(CMAKE_FIND_ROOT_PATH $S)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
E
} > "$T/steamframe-toolchain.cmake"
file -L sdl3/lib/libSDL3.so.0 usr/lib/libvulkan.so.1 | cut -c1-110
