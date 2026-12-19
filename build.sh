#!/usr/bin/env bash
# WebKit (WPE) for PeOS: Pegasus's new engine (docs/webkit-port-plan.md).
# The release tarball, checked, unpacked in a Linux folder (546 MB, never in
# git: $PEOS_WEBKIT_DIR, ~/.cache/peos-webkit by default), PeOS's changes as
# patches (userland/ports/webkit/patches/), built with CMake and Ninja and
# the PeOS toolchain against Atlas's packages (tools/atlas/build_package.sh:
# ICU, GLib, libsoup...).
#
#   userland/ports/webkit/build.sh fetch   the tarball, unpacked, its tree under git (tag upstream)
#   userland/ports/webkit/build.sh patch   the tree back to upstream, then patches/*.patch on it
#   userland/ports/webkit/build.sh save    the tree's changes into patches/0001-peos.patch
#   userland/ports/webkit/build.sh jsc     JavaScriptCore alone (PORT=JSCOnly): build/webkit/jsc
#                                          (JSC_JIT=0: the LLInt interpreter only)
#   userland/ports/webkit/build.sh jstests JavaScriptCore's tests (JSTests), from WebKit's tag
#
# The same file is at the top of the public repository peos-webkit: there
# PEOS_DIR names a PeOS checkout (by default ../peos, beside it), whose
# toolchain and Atlas packages the build uses.
set -euo pipefail
PORT="$(cd "$(dirname "$0")" && pwd)"   # this file and patches/
if [ -n "${PEOS_DIR:-}" ]; then
    ROOT="$(cd "$PEOS_DIR" && pwd)"
elif [ -f "$PORT/../../../kernel/main.c" ]; then   # inside PeOS: userland/ports/webkit
    ROOT="$(cd "$PORT/../../.." && pwd)"
else                                                # the public copy, beside a PeOS checkout
    ROOT="$(cd "$PORT/../peos" 2>/dev/null && pwd)" ||
        { echo "webkit: no PeOS checkout: set PEOS_DIR (see docs/BUILDING.md)"; exit 1; }
fi
[ -f "$ROOT/kernel/main.c" ] || { echo "webkit: $ROOT is not a PeOS checkout (PEOS_DIR)"; exit 1; }
WK="${PEOS_WEBKIT_DIR:-$HOME/.cache/peos-webkit}"
OUT="$ROOT/build/webkit"
TC="$ROOT/build/toolchain/peos/bin"
SYSROOT="$ROOT/build/peos-sysroot"
# A JavaScriptCore unified source takes up to 2 GB to compile: one job
# per 2 GB of RAM, or the machine runs out of memory (WSL hung at 20 jobs).
mem_jobs=$(( $(awk '/MemTotal/ {print $2}' /proc/meminfo) / 2097152 ))
[ "$mem_jobs" -ge 1 ] || mem_jobs=1
JOBS="${JOBS:-$(( mem_jobs < $(nproc) ? mem_jobs : $(nproc) ))}"

VER=2.54.5
NAME=wpewebkit-$VER
SHA256=f9b8bad19d2873a5a433b2d69877319ad1d910cb10fce7d35e2ae8ac42f6f77c
URL=https://wpewebkit.org/releases/$NAME.tar.xz
SRC="$WK/src/$NAME"

git_src() { git -C "$SRC" -c user.name=peos -c user.email=peos@localhost "$@"; }

fetch() {
    mkdir -p "$WK/dl" "$WK/src"
    local f="$WK/dl/$NAME.tar.xz"
    [ -f "$f" ] || { curl -sSLf "$URL" -o "$f.part" && mv "$f.part" "$f"; }
    echo "$SHA256  $f" | sha256sum -c - >/dev/null || { rm -f "$f"; echo "webkit: $NAME.tar.xz: wrong SHA-256 (removed)"; exit 1; }
    rm -rf "$SRC" && tar -xJf "$f" -C "$WK/src"
    git_src init -q && git_src add -A && git_src commit -q -m "$NAME" && git_src tag upstream
    printf '__pycache__/\n*.pyc\n' >> "$SRC/.git/info/exclude"   # the build's Python caches
    echo "webkit: $NAME in $SRC"
}

patch_tree() {
    [ -d "$SRC/.git" ] || fetch
    git_src tag -l upstream | grep -q upstream || git_src tag upstream "$(git_src rev-list --max-parents=0 HEAD)"
    git_src reset -q --hard upstream && git_src clean -qfd
    local p
    for p in "$PORT"/patches/*.patch; do
        [ -f "$p" ] || continue
        git_src apply --whitespace=nowarn "$p" || { echo "webkit: ${p##*/} does not apply"; exit 1; }
    done
    echo "webkit: the tree is upstream plus $(ls "$PORT"/patches/*.patch 2>/dev/null | wc -l) patches"
}

save() {
    mkdir -p "$PORT/patches"
    git_src add -A
    git_src diff --cached upstream > "$PORT/patches/0001-peos.patch"
    git_src reset -q
    echo "webkit: patches/0001-peos.patch ($(grep -c '^diff --git' "$PORT/patches/0001-peos.patch") files)"
}

# The CMake toolchain: the ports' one, the compilers without -pthread (PeOS's
# GCC does not know it yet), Atlas's built packages as places to find
# headers, libraries and pkg-config files.
# A file written only when its text changes: CMake and Ninja would see a
# new one and build again what depends on it.
put() {
    cat > "$1.new"
    if cmp -s "$1.new" "$1"; then rm -f "$1.new"; else mv "$1.new" "$1"; fi
}

toolchain() {
    mkdir -p "$WK"
    local t
    for t in gcc g++; do
        put "$WK/peos-$t" <<EOF
#!/bin/sh
for a; do shift; [ "\$a" = -pthread ] || set -- "\$@" "\$a"; done
exec "$TC/x86_64-peos-$t" --sysroot="$SYSROOT" "\$@"
EOF
        chmod +x "$WK/peos-$t"
    done
    put "$WK/pkg-config" <<EOF
#!/bin/sh
exec sh "$ROOT/tools/atlas/staged_pkgconfig.sh" "\$@"
EOF
    chmod +x "$WK/pkg-config"
    sh "$ROOT/tools/atlas/staged_pkgconfig.sh" --version >/dev/null   # joins build/packages/staged-root
    local roots="" st
    for st in "$ROOT"/build/packages/staged-root/packages/*/*; do roots="$roots \"$(readlink -f "$st")\""; done
    put "$WK/toolchain.cmake" <<EOF
include("$ROOT/userland/ports/d2decomped/toolchain-peos.cmake")
set(CMAKE_C_COMPILER "$WK/peos-gcc")
set(CMAKE_CXX_COMPILER "$WK/peos-g++")
list(APPEND CMAKE_FIND_ROOT_PATH $roots)
set(PKG_CONFIG_EXECUTABLE "$WK/pkg-config" CACHE FILEPATH "")
set(ENV{PKG_CONFIG} "$WK/pkg-config")
EOF
}

# ICU's data once more at the end of the link: WebKit names it before
# libicuuc, which needs it (with static libraries the order counts).
icu_data() {
    local d
    d="$(readlink -f "$ROOT"/build/packages/staged-root/packages/icu/*/lib/libicudata.a)"
    echo "$d"
}

jsc() {
    [ -d "$SRC" ] || patch_tree
    toolchain
    local jit=ON
    [ "${JSC_JIT:-1}" = 0 ] && jit=OFF
    local b="$WK/build-jsc"
    local args=(-G Ninja -DCMAKE_TOOLCHAIN_FILE="$WK/toolchain.cmake" -DCMAKE_BUILD_TYPE=Release
        -DPORT=JSCOnly -DENABLE_STATIC_JSC=ON -DUSE_THIN_ARCHIVES=OFF -DDEVELOPER_MODE=OFF -DEVENT_LOOP_TYPE=Generic
        -DENABLE_JIT=$jit -DENABLE_DFG_JIT=$jit -DENABLE_FTL_JIT=$jit -DENABLE_WEBASSEMBLY=$jit
        -DENABLE_WEBASSEMBLY_BBQJIT=$jit -DENABLE_WEBASSEMBLY_OMGJIT=$jit
        -DENABLE_API_TESTS=OFF -DENABLE_TOOLS=OFF -DUSE_SYSTEM_MALLOC=OFF
        -DCMAKE_CXX_STANDARD_LIBRARIES="$(icu_data)")
    # Configuring takes ~10 minutes: only when the options change (ninja
    # itself reruns CMake when a CMakeLists.txt changes).
    if [ ! -f "$b/build.ninja" ] || [ "$(cat "$b/.peos-args" 2>/dev/null)" != "${args[*]}" ]; then
        cmake -S "$SRC" -B "$b" "${args[@]}"
        echo "${args[*]}" > "$b/.peos-args"
    fi
    cmake --build "$b" -j "$JOBS" --target jsc
    mkdir -p "$OUT"
    "$TC/x86_64-peos-strip" -o "$OUT/jsc" "$b/bin/jsc"
    echo "webkit: build/webkit/jsc ($(du -h "$OUT/jsc" | cut -f1), JIT $jit)"
}

# JavaScriptCore's own tests (JSTests: not in the WPE tarball), from
# WebKit's repository at the release's tag: only the folders the tests use.
jstests() {
    local d="$WK/jstests"
    if [ ! -d "$d/.git" ]; then
        git clone --depth 1 --filter=blob:none --sparse --branch "$NAME" https://github.com/WebKit/WebKit "$d"
    fi
    git -C "$d" sparse-checkout set JSTests/stress
    echo "webkit: JSTests at $d/JSTests ($(git -C "$d" rev-parse --short HEAD))"
}

case "${1:-jsc}" in
    fetch) fetch ;;
    patch) patch_tree ;;
    save) save ;;
    jsc) jsc ;;
    jstests) jstests ;;
    *) echo "usage: $0 fetch|patch|save|jsc|jstests"; exit 1 ;;
esac
