#!/bin/sh
# WebKit (WPE) for PeOS: Pegasus's new engine (docs/webkit-port-plan.md).
# On Linux (WSL too), on macOS and inside PeOS (make test-native-webkit:
# there the tree comes patched). The release tarball, checked, unpacked
# (546 MB, never in git: $PEOS_WEBKIT_DIR, by default ~/.cache/peos-webkit,
# on a Mac PeOS's build/webkit-work), PeOS's changes as patches (userland/ports/webkit/patches/), built with CMake and Ninja and
# the PeOS toolchain against Atlas's packages (tools/atlas/build_package.sh:
# ICU, GLib, libsoup...).
#
#   userland/ports/webkit/build.sh fetch   the tarball, unpacked, its tree under git (tag upstream)
#   userland/ports/webkit/build.sh packages  Atlas's packages WebKit links, those missing
#   userland/ports/webkit/build.sh patch   the tree back to upstream, then patches/*.patch on it
#   userland/ports/webkit/build.sh save    the tree's changes into patches/0001-peos.patch
#   userland/ports/webkit/build.sh jsc     JavaScriptCore alone (PORT=JSCOnly): build/webkit/jsc
#                                          (JSC_JIT=0: the LLInt interpreter only)
#   userland/ports/webkit/build.sh jstests JavaScriptCore's tests (JSTests), from WebKit's tag
#   userland/ports/webkit/build.sh webkit  WebKit whole (PORT=WPE), static: build-wpe
#                                          (WEBKIT_TARGETS: only those ninja targets)
#   userland/ports/webkit/build.sh webview build/webkit/webkit: webview and WebKit's processes
#
# The same file is at the top of the public repository peos-webkit: there
# PEOS_DIR names a PeOS checkout (by default ../peos, beside it), whose
# toolchain and Atlas packages the build uses.
set -eu
# shellcheck disable=SC3040
(set -o pipefail) 2>/dev/null && set -o pipefail
# Under WSL the PATH has Windows's folders too (/mnt/c/...): CMake looks
# for every program there, one slow read after another.
case "$PATH" in
    */mnt/*) PATH="$(printf '%s' "$PATH" | tr ':' '\n' | grep -v '^/mnt/' | paste -sd: -)" ;;
esac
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
. "$ROOT/tools/host_tools.sh"
# WebKit's headers need a disk that tells String.h from string.h: on a Mac
# the home usually does not, so the work goes beside PeOS's own build.
case "$(uname -s)" in
    Darwin) WK="${PEOS_WEBKIT_DIR:-$ROOT/build/webkit-work}" ;;
    *) WK="${PEOS_WEBKIT_DIR:-$HOME/.cache/peos-webkit}" ;;
esac
OUT="$ROOT/build/webkit"
TC="$ROOT/build/toolchain/peos/bin"
SYSROOT="$ROOT/build/peos-sysroot"
# inside PeOS: its own GCC, which has the same names and its own sysroot
if [ "$(uname -s)" = PeOS ] && [ ! -x "$TC/x86_64-peos-gcc" ]; then
    TC="$(command -v x86_64-peos-gcc || echo /none/gcc)"
    TC="${TC%/*}"
    SYSROOT="${TC%/bin}/sysroot"
fi
# A JavaScriptCore unified source takes up to 2 GB to compile: one job
# per 2 GB of RAM, or the machine runs out of memory (WSL hung at 20 jobs).
mem_jobs=$(( $(host_mem_kb) / 2097152 ))
[ "$mem_jobs" -ge 1 ] || mem_jobs=1
cpus=$(host_cpus)
JOBS="${JOBS:-$(( mem_jobs < cpus ? mem_jobs : cpus ))}"

VER=2.54.5
NAME=wpewebkit-$VER
SHA256=f9b8bad19d2873a5a433b2d69877319ad1d910cb10fce7d35e2ae8ac42f6f77c
URL=https://wpewebkit.org/releases/$NAME.tar.xz
SRC="$WK/src/$NAME"

# The same WebKit wherever it is built (make test-native-webkit compares):
# the build's date (__DATE__) is made from the version and the patches, and
# Perl's hashes have one order.
SOURCE_DATE_EPOCH=$(( 0x$( (echo "$VER"; cat "$PORT"/patches/*.patch) | sha256_of | cut -c1-7) ))
export SOURCE_DATE_EPOCH PERL_HASH_SEED=0 PYTHONHASHSEED=0 LC_ALL=C

git_src() { git -C "$SRC" -c core.autocrlf=false -c core.safecrlf=false -c user.name=peos -c user.email=peos@localhost "$@"; }

fetch() {
    mkdir -p "$WK/dl" "$WK/src"
    local f="$WK/dl/$NAME.tar.xz"
    [ -f "$f" ] || { curl -sSLf "$URL" -o "$f.part" && mv "$f.part" "$f"; }
    echo "$SHA256  $f" | sha256_check || { rm -f "$f"; echo "webkit: $NAME.tar.xz: wrong SHA-256 (removed)"; exit 1; }
    rm -rf "$SRC" && tar -xJf "$f" -C "$WK/src"
    git_src init -q && git_src add -A && git_src commit -q -m "$NAME" && git_src tag upstream
    printf '__pycache__/\n*.pyc\n' >> "$SRC/.git/info/exclude"   # the build's Python caches
    echo "webkit: $NAME in $SRC"
}

# Atlas's packages WebKit links, those not built yet: a line at a time,
# each line's together (they need only the lines before).
packages() {
    host_tools_missing meson ninja pkg-config cmake python3 || exit 1
    mkdir -p "$WK/logs"
    local line r p started bad=0
    while read -r line; do
        started=""
        for r in $line; do
            ls "$ROOT/build/packages/out/$r"/*/"$r"-*.tar.gz >/dev/null 2>&1 && continue
            JOBS=4 sh "$ROOT/tools/atlas/build_package.sh" "$ROOT/packages/recipes/$r" > "$WK/logs/package-$r.txt" 2>&1 </dev/null &
            started="$started $!:$r"
        done
        for p in $started; do
            r="${p#*:}"
            if wait "${p%%:*}"; then echo "webkit: package $r"
            else echo "webkit: package $r FAILED ($WK/logs/package-$r.txt)"; bad=1; fi
        done
        [ "$bad" = 0 ] || exit 1
    done <<EOF
libffi pcre2 zlib icu
openssl nghttp2 libpsl sqlite
libjpeg-turbo libwebp expat libpng
libgpg-error libtasn1 xkbcommon opus mpg123
libvpx libxml2 freetype glib
mesa harfbuzz fontconfig libgcrypt
libxslt libsrtp glib-networking libsoup
gstreamer libepoxy
gst-plugins-base
libnice gst-plugins-good
gst-plugins-bad
EOF
    echo "webkit: every package is there"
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
    host_tools_missing ninja pkg-config cmake python3 perl ruby gperf glib-compile-resources || exit 1
    mkdir -p "$WK/logs"
    local d t
    # The toolchain, the sysroot and Atlas's packages copied into a Linux
    # folder (rsync: what changed): under WSL every file read from /mnt/e
    # is slow, and a compile of WebKit reads hundreds; pkg-config over
    # staged_pkgconfig.sh even remade build/packages/staged-root at each
    # call. Configuring WebKit went from hours to minutes.
    # Inside PeOS the toolchain and the sysroot stay where they are.
    local m="$WK/mirror" p
    mkdir -p "$m"
    sh "$ROOT/tools/atlas/staged_pkgconfig.sh" --version >/dev/null   # joins build/packages/staged-root
    if [ "$(uname -s)" = PeOS ]; then
        if [ ! -d "$m/packages" ]; then
            for p in "$ROOT"/build/packages/staged-root/packages/*/*; do
                d="$m/packages/packages/${p#"$ROOT"/build/packages/staged-root/packages/}"
                mkdir -p "$d"
                for t in include lib share; do [ ! -d "$p/$t" ] || cp -Rp "$p/$t" "$d/"; done
            done
        fi
    else
        rsync -a --delete "$ROOT/build/toolchain/peos/" "$m/toolchain/"
        # Of the sysroot only what is PeOS's own, as in the GCC inside PeOS
        # (tools/peos-toolchain/build-native.sh, tree): other ports leave
        # their libraries there, and WebKit was linked with an old OpenSSL and
        # FreeType instead of Atlas's (2026-12-24). By content: a header
        # with a new date would build everything again.
        rm -rf "$WK/sysroot.new" && mkdir -p "$WK/sysroot.new/usr/lib"
        bash "$ROOT/tools/sysroot_headers.sh" install "$WK/sysroot.new" > /dev/null
        for t in crt0.o libpeos.a libpeos-compat.a libm.a libpthread.a librt.a libdl.a libz.a; do
            cp "$ROOT/build/peos-sysroot/usr/lib/$t" "$WK/sysroot.new/usr/lib/"
        done
        cp "$ROOT/build/peos-sysroot/usr/include/zlib.h" "$ROOT/build/peos-sysroot/usr/include/zconf.h" "$WK/sysroot.new/usr/include/"
        rsync -rl --checksum --delete "$WK/sysroot.new/" "$m/sysroot/"
        rm -rf "$WK/sysroot.new"
        rsync -aL --delete --exclude '/packages/*/*/bin' --exclude '/packages/*/*/libexec' \
            "$ROOT/build/packages/staged-root/" "$m/packages/"
        TC="$m/toolchain/bin"
        SYSROOT="$m/sysroot"
    fi
    # Headers WebKit includes from targets that do not link their library
    # (on Linux they are all in /usr/include): Khronos's EGL headers, which
    # come with the mesa package, and libepoxy's include; Fontconfig's, which Skia's public headers include in
    # WebCore. Beside libepoxy's own in the copy, a folder every WebKit
    # target sees: no new flag (a new one rebuilds all of WebCore).
    local mi ei fc
    mi="$(ls -d "$m"/packages/packages/mesa/*/include | head -1)"
    fc="$(ls -d "$m"/packages/packages/fontconfig/*/include | head -1)"
    ei="$(ls -d "$m"/packages/packages/libepoxy/*/include | head -1)"
    cp -Rp "$mi/EGL" "$mi/KHR" "$fc/fontconfig" "$ei/"   # -p: their times, or ninja rebuilds what includes them
    # (no folder of this machine in the program: __FILE__ of the checks)
    local maps="-ffile-prefix-map=$WK=/webkit -ffile-prefix-map=$ROOT=/peos"
    maps="$maps -ffile-prefix-map=${TC%/bin}=/webkit/mirror/toolchain -ffile-prefix-map=$SYSROOT=/webkit/mirror/sysroot"
    # (libstdc++'s headers: x86_64-peos/include in the cross toolchain, include in PeOS's GCC)
    maps="$maps -ffile-prefix-map=${TC%/bin}/x86_64-peos/include/c++=/webkit/mirror/c++ -ffile-prefix-map=${TC%/bin}/include/c++=/webkit/mirror/c++"
    for t in gcc g++; do
        put "$WK/peos-$t" <<EOF
#!/bin/sh
for a; do shift; [ "\$a" = -pthread ] || set -- "\$@" "\$a"; done
exec "$TC/x86_64-peos-$t" --sysroot="$SYSROOT" "\$@" $maps
EOF
        chmod +x "$WK/peos-$t"
    done
    local libdir="" st
    for st in "$m"/packages/packages/*/*; do
        for d in lib/pkgconfig share/pkgconfig lib/gstreamer-1.0/pkgconfig; do
            [ -d "$st/$d" ] && libdir="$libdir${libdir:+:}$st/$d"
        done
    done
    put "$WK/pkg-config" <<EOF
#!/bin/sh
PKG_CONFIG_SYSROOT_DIR="$m/packages" PKG_CONFIG_LIBDIR="$libdir" PKG_CONFIG_PATH= exec pkg-config --static "\$@"
EOF
    chmod +x "$WK/pkg-config"
    # WebKit's Perl generators run a preprocessor, /usr/bin/gcc when nobody
    # says which: PeOS's compiler, the same on every machine (and PeOS has no /usr/bin)
    export CC="$WK/peos-gcc"
    local roots=""
    for st in "$m"/packages/packages/*/*; do roots="$roots \"$st\""; done
    put "$WK/toolchain.cmake" <<EOF
include("$ROOT/userland/ports/d2decomped/toolchain-peos.cmake")
set(CMAKE_C_COMPILER "$WK/peos-gcc")
set(CMAKE_CXX_COMPILER "$WK/peos-g++")
set(CMAKE_AR "$TC/x86_64-peos-ar" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "$TC/x86_64-peos-ranlib" CACHE FILEPATH "" FORCE)
set(CMAKE_STRIP "$TC/x86_64-peos-strip" CACHE FILEPATH "" FORCE)
set(CMAKE_SYSROOT "$SYSROOT")
set(CMAKE_FIND_ROOT_PATH "$SYSROOT" $roots)
set(PKG_CONFIG_EXECUTABLE "$WK/pkg-config" CACHE FILEPATH "")
set(ENV{PKG_CONFIG} "$WK/pkg-config")
EOF
}

# ICU's data once more at the end of the link: WebKit names it before
# libicuuc, which needs it (with static libraries the order counts).
icu_data() {
    local d
    d="$(ls "$WK"/mirror/packages/packages/icu/*/lib/libicudata.a)"
    echo "$d"
}

# The same at the end of WebKit's links: the static libraries WebKit's own
# need, whole and in order (pkg-config --static: GLib with GModule, PCRE2,
# libffi and its gettext; libsoup with nghttp2 and libpsl; libwebp with
# sharpyuv; Fontconfig and FreeType; glib-networking's TLS module with
# OpenSSL, which the NetworkProcess loads itself on PeOS; libepoxy, then
# Mesa's libGL-peos with EGL, where libepoxy finds the OpenGL ES and EGL
# functions: phase 7). WebKit's pkg-config targets give only the
# libraries' own names, enough for shared libraries.
# And GStreamer's (phase 6): its libraries and the plugins gst/plugins.c
# registers, each a static library with its .pc (lib/gstreamer-1.0).
PEOS_GST_PLUGINS="coreelements typefindfunctions app playback audioconvert audioresample audiomixer audiorate
    videoconvertscale videorate volume gio opus matroska isomp4 vpx audioparsers wavparse id3demux interleave rtp
    rtpmanager autodetect videoparsersbad audiofx subenc opusparse mpg123 level
    audiotestsrc videotestsrc dtmf alaw mulaw inter webrtc dtls srtp sctp nice"
gst_libs() {
    local p pcs=""
    for p in $PEOS_GST_PLUGINS; do pcs="$pcs gst$p"; done
    "$WK/pkg-config" --libs $pcs gstreamer-1.0 gstreamer-app-1.0 gstreamer-pbutils-1.0 gstreamer-video-1.0 \
        gstreamer-audio-1.0 gstreamer-fft-1.0 gstreamer-tag-1.0 gstreamer-codecparsers-1.0 gstreamer-allocators-1.0 \
        gstreamer-webrtc-1.0 gstreamer-sdp-1.0 gstreamer-rtp-1.0
}
link_tail() {
    local tls
    tls="$(ls "$WK"/mirror/packages/packages/glib-networking/*/lib/gio/modules/libgioopenssl.a)"
    echo "$(icu_data) $tls $(gst_libs) $("$WK/pkg-config" --libs libsoup-3.0 libwebp libwebpdemux fontconfig freetype2 openssl gio-unix-2.0 gmodule-2.0 epoxy peos-gl)"
}

# Tools WebKit runs on the host while it builds, built for the host:
# unifdef (WebKit's own copy would be built with PeOS's compiler).
host_tools() {
    mkdir -p "$WK/hosttools"
    local u="$SRC/Source/ThirdParty/unifdef"
    if [ ! -x "$WK/hosttools/unifdef" ] || [ "$u/unifdef.c" -nt "$WK/hosttools/unifdef" ]; then
        "$(command -v cc || echo gcc)" -O2 -std=gnu17 -I"$u" -o "$WK/hosttools/unifdef" "$u/unifdef.c"
    fi
    PATH="$WK/hosttools:$PATH"
}

jsc() {
    [ -d "$SRC" ] || patch_tree
    toolchain
    local jit=ON
    [ "${JSC_JIT:-1}" = 0 ] && jit=OFF
    local b="$WK/build-jsc"
    set -- -G Ninja -DCMAKE_TOOLCHAIN_FILE="$WK/toolchain.cmake" -DCMAKE_BUILD_TYPE=Release \
        -DPORT=JSCOnly -DENABLE_STATIC_JSC=ON -DUSE_THIN_ARCHIVES=OFF -DDEVELOPER_MODE=OFF -DEVENT_LOOP_TYPE=Generic \
        -DENABLE_JIT=$jit -DENABLE_DFG_JIT=$jit -DENABLE_FTL_JIT=$jit -DENABLE_WEBASSEMBLY=$jit \
        -DENABLE_WEBASSEMBLY_BBQJIT=$jit -DENABLE_WEBASSEMBLY_OMGJIT=$jit \
        -DENABLE_API_TESTS=OFF -DENABLE_TOOLS=OFF -DUSE_SYSTEM_MALLOC=OFF \
        -DCMAKE_CXX_STANDARD_LIBRARIES="$(icu_data)"
    # Configuring takes ~10 minutes: only when the options change (ninja
    # itself reruns CMake when a CMakeLists.txt changes).
    if [ ! -f "$b/build.ninja" ] || [ "$(cat "$b/.peos-args" 2>/dev/null)" != "$*" ]; then
        cmake -S "$SRC" -B "$b" "$@"
        echo "$*" > "$b/.peos-args"
    fi
    cmake --build "$b" -j "$JOBS" --target jsc
    mkdir -p "$OUT"
    "$TC/x86_64-peos-strip" -o "$OUT/jsc" "$b/bin/jsc"
    echo "webkit: build/webkit/jsc ($(du -h "$OUT/jsc" | cut -f1), JIT $jit)"
}

# WebKit whole (PORT=WPE, phase 4): WebCore, WebKit and the WPE Platform
# API, static; drawn with Skia. The media with GStreamer (phase 6):
# <video>, <audio>, MediaSource, Web Audio, on the CPU (no GStreamer GL);
# WebRTC and the capture (getUserMedia). WebGL (phase 7): ANGLE over Mesa's
# EGL, where there is a GPU. Off: WebCodecs and the GPU process. Off for PeOS:
# the DRM and Wayland platforms, libwpe's old API, WebDriver, the
# documentation and GObject introspection, the sandbox (bubblewrap).
webkit() {
    [ -d "$SRC" ] || patch_tree
    toolchain
    host_tools
    local b="$WK/build-wpe"
    # LIBEXEC_INSTALL_DIR has its type: without one CMake makes it a path of
    # this machine, and on a Mac (/System, a disk that does not tell the
    # case) it came out as /System/webkit, which PeOS does not have
    set -- -G Ninja -DCMAKE_TOOLCHAIN_FILE="$WK/toolchain.cmake" -DCMAKE_BUILD_TYPE=Release \
        -DPORT=WPE -DUSE_THIN_ARCHIVES=OFF -DDEVELOPER_MODE=OFF \
        -DENABLE_DOCUMENTATION=OFF -DENABLE_INTROSPECTION=OFF -DENABLE_JOURNALD_LOG=OFF \
        -DENABLE_WPE_PLATFORM=ON -DENABLE_WPE_PLATFORM_DRM=OFF -DENABLE_WPE_PLATFORM_WAYLAND=OFF \
        -DENABLE_WPE_PLATFORM_HEADLESS=ON -DENABLE_WPE_PLATFORM_PEOS=ON -DENABLE_WPE_LEGACY_API=OFF -DENABLE_WPE_QT_API=OFF \
        -DENABLE_VIDEO=ON -DENABLE_WEB_AUDIO=ON -DENABLE_MEDIA_SOURCE=ON -DENABLE_MEDIA_STREAM=ON \
        -DENABLE_MEDIA_RECORDER=OFF -DENABLE_WEB_RTC=ON -DENABLE_WEB_CODECS=OFF -DENABLE_ENCRYPTED_MEDIA=OFF -DENABLE_WEBGL=ON -DENABLE_GPU_PROCESS=OFF \
        -DENABLE_WEBDRIVER=OFF -DENABLE_SPELLCHECK=OFF -DENABLE_SPEECH_SYNTHESIS=OFF -DENABLE_GAMEPAD=OFF \
        -DENABLE_BUBBLEWRAP_SANDBOX=OFF -DENABLE_MINIBROWSER=OFF -DENABLE_API_TESTS=OFF -DENABLE_LAYOUT_TESTS=OFF \
        -DUSE_ATK=OFF -DUSE_FLITE=OFF -DUSE_GBM=OFF -DUSE_LIBDRM=OFF -DUSE_LIBBACKTRACE=OFF -DUSE_LIBHYPHEN=OFF \
        -DUSE_SYSPROF_CAPTURE=OFF -DUSE_SYSTEM_UNIFDEF=ON -DUSE_AVIF=OFF -DUSE_JPEGXL=OFF -DUSE_LCMS=OFF \
        -DUSE_WOFF2=OFF -DUSE_GSTREAMER=ON -DUSE_GSTREAMER_GL=OFF \
        -DUSE_GSTREAMER_WEBRTC=ON -DUSE_GSTREAMER_MPEGTS=OFF -DLIBEXEC_INSTALL_DIR:STRING=/system/webkit \
        -DCMAKE_CXX_STANDARD_LIBRARIES="$(link_tail)"
    if [ ! -f "$b/build.ninja" ] || [ "$(cat "$b/.peos-args" 2>/dev/null)" != "$*" ]; then
        cmake -S "$SRC" -B "$b" "$@"
        echo "$*" > "$b/.peos-args"
    fi
    # -k 0: on past the errors, all of them seen in one turn
    # Some of WebCore's unified sources take over 3 GB each: where several
    # together do not fit (PeOS has no swap), those that failed are built
    # again, fewer at once. A real error fails again.
    cmake --build "$b" -j "$JOBS" ${WEBKIT_TARGETS:+--target $WEBKIT_TARGETS} -- -k "${NINJA_KEEP_GOING:-0}" && return 0
    [ "$JOBS" -gt 1 ] || return 1
    local few=$(( (JOBS + 2) / 3 ))
    echo "webkit: what failed again, $few at once"
    cmake --build "$b" -j "$few" ${WEBKIT_TARGETS:+--target $WEBKIT_TARGETS} -- -k "${NINJA_KEEP_GOING:-0}"
}

# replace <text> <from> <to>: every <from> in <text>
replace() {
    local rest="$1" out=""
    while :; do
        case "$rest" in *"$2"*) ;; *) break ;; esac
        out="$out${rest%%"$2"*}$3"
        rest="${rest#*"$2"}"
    done
    printf '%s\n' "$out$rest"
}

# WebKit's link command, with the packages there are: one updated since
# WebKit was configured (a fix of OpenSSL's) has another folder, and WebKit
# is linked again with it, not compiled again.
link_command() {
    local cmd was now
    cmd="$(cd "$WK/build-wpe" && ninja -t commands bin/WPEWebProcess | tail -1)"
    for was in $(printf '%s\n' "$cmd" | grep -o "$WK/mirror/packages/packages/[^/ ]*/[^/ ]*" | sort -u); do
        [ ! -d "$was" ] || continue
        now="$(ls -d "${was%/*}"/* 2>/dev/null)"
        [ -d "$now" ] || { echo "webkit: $was is gone, and no one version in its place" >&2; return 1; }
        echo "webkit: ${was#"$WK"/mirror/packages/packages/} is now ${now##*/}" >&2
        cmd="$(replace "$cmd" "$was/" "$now/")"
    done
    printf '%s\n' "$cmd"
}

# make test-wpe's app (tests/webkit/wpecheck): WebKit's UIProcess in a
# Starlight window. Linked as WPEWebProcess is (ninja's own command, its
# main object swapped): the same libraries in the same order. Into
# build/webkit without its symbols; its processes are build/webkit/webkit's.
wpecheck() {
    toolchain
    local b="$WK/build-wpe"
    mkdir -p "$OUT"
    # WebKit's headers as an app sees them (wpe-webkit-2.0/{wpe,jsc,wpe-platform})
    local inc="$WK/wpe-install/usr/local/include/wpe-webkit-2.0"
    rm -rf "$WK/wpe-install"
    DESTDIR="$WK/wpe-install" cmake --install "$b" --component Development > "$WK/logs/wpe-install.txt"
    "$WK/peos-gcc" -O2 -std=gnu11 -c "$ROOT/tests/webkit/wpecheck/wpecheck.c" -o "$b/wpecheck.o" \
        -I"$inc" -I"$inc/wpe-platform" $("$WK/pkg-config" --cflags gio-2.0 libsoup-3.0 xkbcommon)
    local cmd main="Source/WebKit/CMakeFiles/WebProcess.dir/WebProcess/EntryPoint/unix/WebProcessMain.cpp.o"
    cmd="$(link_command)" || exit 1
    case "$cmd" in *"$main"*) ;; *) echo "webkit: WPEWebProcess's link has no $main"; exit 1 ;; esac
    cmd="$(replace "$cmd" "$main" "$b/wpecheck.o")"
    cmd="$(replace "$cmd" "-o bin/WPEWebProcess" "-o bin/wpecheck")"
    (cd "$b" && eval "$cmd")
    "$TC/x86_64-peos-strip" -o "$OUT/wpecheck" "$b/bin/wpecheck"
    echo "webkit: build/webkit/wpecheck ($(du -h "$OUT/wpecheck" | cut -f1)); its processes: build.sh webview"
}

# webview (PeOS's web view, phase 5: webview/webview.c) and WebKit's
# WebProcess and NetworkProcess as one program (webview/main.cpp chooses by
# its name): build/webkit/webkit, the links and data/ go to /system/webkit.
# Linked as WPEWebProcess is, its main object swapped.
webview() {
    toolchain
    local b="$WK/build-wpe"
    mkdir -p "$OUT"
    local inc="$WK/wpe-install/usr/local/include/wpe-webkit-2.0"
    rm -rf "$WK/wpe-install"
    DESTDIR="$WK/wpe-install" cmake --install "$b" --component Development > "$WK/logs/wpe-install.txt"
    set -- -I"$inc" -I"$inc/wpe-platform" $("$WK/pkg-config" --cflags gio-2.0 libsoup-3.0 xkbcommon)
    "$WK/peos-gcc" -O2 -std=gnu11 -Wall -c "$PORT/webview/webview.c" -o "$b/webview.o" "$@"
    "$WK/peos-gcc" -O2 -std=gnu11 -Wall -c "$PORT/webview/confine.c" -o "$b/webview-confine.o" "$@"
    "$WK/peos-gcc" -O2 -std=gnu11 -Wall -c "$PORT/webview/broker.c" -o "$b/webview-broker.o" "$@"
    "$WK/peos-g++" -O2 -c "$PORT/webview/main.cpp" -o "$b/webview-main.o"
    # GStreamer's plugins registered in the WebProcess, and PeOS's sound
    set -- $("$WK/pkg-config" --cflags gstreamer-1.0 gstreamer-audio-1.0 gstreamer-video-1.0 gstreamer-base-1.0)
    "$WK/peos-gcc" -O2 -std=gnu11 -Wall -c "$PORT/gst/plugins.c" -o "$b/peos-gst-plugins.o" "$@"
    "$WK/peos-gcc" -O2 -std=gnu11 -Wall -DGST_PLUGIN_BUILD_STATIC -c "$PORT/gst/peosaudiosink.c" \
        -o "$b/peos-gst-audiosink.o" "$@"
    "$WK/peos-gcc" -O2 -std=gnu11 -Wall -DGST_PLUGIN_BUILD_STATIC -c "$PORT/gst/peossrc.c" -o "$b/peos-gst-src.o" "$@"
    local cmd main="Source/WebKit/CMakeFiles/WebProcess.dir/WebProcess/EntryPoint/unix/WebProcessMain.cpp.o"
    cmd="$(link_command)" || exit 1
    case "$cmd" in *"$main"*) ;; *) echo "webkit: WPEWebProcess's link has no $main"; exit 1 ;; esac
    cmd="$(replace "$cmd" "$main" "$b/webview-main.o $b/webview.o $b/webview-confine.o $b/webview-broker.o $b/peos-gst-plugins.o $b/peos-gst-audiosink.o $b/peos-gst-src.o")"
    # what the sites' processes ask of webview instead (webview/broker.c)
    local wrap="" w
    for w in peos_svc_connect peos_fopen peos_stat_ex peos_readdir peos_ftruncate peos_unlink peos_fread peos_fwrite \
        peos_write_fd peos_fseek peos_fsize peos_fclose g_subprocess_launcher_spawnv; do wrap="$wrap -Wl,--wrap=$w"; done
    cmd="$(replace "$cmd" "-o bin/WPEWebProcess" "$wrap -o bin/webkit")"
    (cd "$b" && eval "$cmd")
    "$TC/x86_64-peos-strip" -o "$OUT/webkit" "$b/bin/webkit"
    echo "webkit: build/webkit/webkit ($(du -h "$OUT/webkit" | cut -f1)): webview, WPEWebProcess, WPENetworkProcess"
    licenses
}

# The licences of all that is linked in, for the images: from the link
# itself (licenses.py stops at a library whose licence it does not find).
licenses() {
    mkdir -p "$OUT"
    link_command > "$WK/logs/link-command.txt" 2>/dev/null || exit 1
    python3 "$PORT/licenses.py" "$SRC" "$ROOT" "$OUT/licenses" < "$WK/logs/link-command.txt"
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
    packages) packages ;;
    patch) patch_tree ;;
    save) save ;;
    jsc) jsc ;;
    jstests) jstests ;;
    webkit) webkit ;;
    wpecheck) wpecheck ;;
    webview) webview ;;
    licenses) licenses ;;
    *) echo "usage: $0 fetch|packages|patch|save|jsc|jstests|webkit|wpecheck|webview|licenses"; exit 1 ;;
esac
