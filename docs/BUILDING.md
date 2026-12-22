# Building WebKit for PeOS

The port builds against **PeOS's tree** (private): its cross toolchain
(`x86_64-peos-gcc`), its C library and the libraries WebKit needs, built as
PeOS packages (ICU, GLib, libsoup, HarfBuzz, libxml2...).

**PeOS's own repository is private, and stays private.** What is public:
PeOS's C library and its headers, in the
[Starlight App Kit](https://github.com/teddi201252/starlight-app-kit)
(`sdk/`); the toolchain's recipe (in
[peos-d2d](https://github.com/teddi201252/peos-d2d), `toolchain/`); and the
recipes of the libraries, in
[peos-packages](https://github.com/teddi201252/peos-packages). Until the
ported libraries come with the kit ("the ports' SDK"), the build below needs
PeOS's private tree, and this repository is to read. With PeOS's tree:

## 1. PeOS and the libraries

```
cd peos
make                                        # the toolchain, the kernel and the system
sh tools/host_tools.sh                      # Meson, Ninja, pkg-config and Bison 3, where missing
./build.sh packages                         # (this port's) WebKit's libraries, those not built yet
```

Inside PeOS this port is `userland/ports/webkit`. This repository has the
same files at its top: next to a PeOS checkout (`../peos`), or with
`PEOS_DIR`:

```
PEOS_DIR=/path/to/peos ./build.sh jsc
```

Build on Linux (WSL works) or on macOS (Apple Silicon, 16 GB). CMake, Ruby,
Perl, Python 3, gperf and GLib's `glib-compile-resources` are needed on the
host; Meson, Ninja, pkg-config and a recent Bison come from PeOS's
`tools/host_tools.sh`, in `~/.cache/peos-tools`, nothing installed in the
system. On a Mac the disk with PeOS's tree must tell upper from lower case.

## 2. JavaScriptCore

```
./build.sh fetch     # the WPE 2.54.5 release, checked, unpacked under git (tag upstream)
./build.sh patch     # the tree back to upstream, then patches/*.patch on it
./build.sh jsc       # JavaScriptCore alone, with every JIT: build/webkit/jsc
JSC_JIT=0 ./build.sh jsc   # the interpreter (LLInt) only
```

The release and the build go to `~/.cache/peos-webkit`, on a Mac to
`build/webkit-work` in PeOS's tree (`PEOS_WEBKIT_DIR` to choose another
folder): about 550 MB of sources, a few GB of build. The
first build takes about an hour. A JavaScriptCore source can take 2 GB to
compile: `build.sh` runs one job per 2 GB of RAM (`JOBS` to choose).

After changing WebKit's sources in the tree, `./build.sh save` writes them
back into `patches/0001-peos.patch`.

## 3. WebKit

```
./build.sh webkit    # WebKit whole (PORT=WPE), static: hours the first time
./build.sh wpecheck  # the test app, linked as the WebProcess is; into build/webkit
./build.sh webview   # the web view, the WebProcess and the NetworkProcess: build/webkit/webkit
```

Under WSL the toolchain, the sysroot and the packages are copied into
`~/.cache/peos-webkit/mirror` first: compiling from `/mnt/...` is many
times slower. The host also needs GLib's tools (`glib-compile-resources`,
`glib-mkenums`: Ubuntu's `libglib2.0-dev-bin`).

## 4. Trying it

In PeOS's folder, each in QEMU (KVM where there is one):

```
make test-jsc       # a set of checks, the DFG, the FTL, WebAssembly
make test-jsc262    # test262 (python3 tools/test262.py --fetch first)
./build.sh jstests  # JavaScriptCore's stress tests, from WebKit's tag
make test-jstests   # ...each in its own jsc
make bench-jsc      # the same script as Pegasus's engine, timed
make test-wpe       # WebKit in a Starlight window: pages, HTTPS, input
make test-webview   # the web view from a native app: the same through its protocol
make test-pegasus-webkit   # Pegasus with WebKit: input, find, zoom, tabs, back, a download
make test-webkit-media     # a VP9 and Opus video, the same through MediaSource, its sound
make test-webkit-rtc       # a WebRTC call between two connections of a page, camera and microphone
```
