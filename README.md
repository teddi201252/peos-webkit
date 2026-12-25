# WebKit on PeOS

This is the port of [WPE WebKit](https://wpewebkit.org) 2.54.5 to
[PeOS](https://github.com/teddi201252): the engine that **Pegasus**, PeOS's
browser, moves to for PeOS 1.0. Pegasus keeps its name, its interface and
its design; WebKit draws the pages and runs their JavaScript, in processes
of its own.

The port goes step by step. Today **Pegasus shows the sites with
WebKit**, through PeOS's **web view**: a program of its own (`webview/`,
WebKit's UIProcess) that a native app starts and talks to over a PeOS
channel, with PeOS's protocol (`peos/webview.h`, in PeOS's SDK). The app
sends the window's events and commands (go to, back, find, zoom), the web
view answers with the page's frames in shared memory and its state
(address, title, loading, downloads, permissions). One program on the disk
is the web view, WebKit's WebProcess and its NetworkProcess. Pages come
over HTTPS, the mouse, the keyboard and PeOS's clipboard work, and
**JavaScriptCore** runs with its interpreter and every JIT (Baseline, DFG,
FTL, WebAssembly). **The media** go through GStreamer, static, with
PeOS's sound, microphone and cameras: `<video>`, `<audio>`, MediaSource,
Web Audio and WebRTC calls. **The GPU**: where there is one (the Intel GPU,
or virtio-gpu's 3D in a virtual machine), pages are drawn and composited
with OpenGL ES through Mesa's EGL for PeOS, and WebGL runs on ANGLE over
it; without one, on the CPU.

It is also meant as an example: how a big C++ program written for Linux
meets a system that is not POSIX. PeOS has no signals, no `fork`, and never
lets a page be writable and executable at once; the changes for that are
small, and listed below.

| I want to... | Go to |
| --- | --- |
| **Rebuild** JavaScriptCore for PeOS | [docs/BUILDING.md](docs/BUILDING.md) (needs PeOS's tree, which is private) |
| See **what the port changes** in WebKit | [What the patch does](#what-the-patch-does) |
| See **how well it works** | [Where it stands](#where-it-stands) |

## The files

| File or folder | What it is |
| --- | --- |
| `build.sh` | downloads the WPE release (checked by SHA-256), unpacks it under git, applies the patch, builds with CMake and Ninja and PeOS's toolchain |
| `patches/0001-peos.patch` | every change to WebKit's sources, against the release |
| `webview/` | PeOS's web view (`webview.c`, GLib and WebKit's API) and the one `main` of the web view, the WebProcess and the NetworkProcess (`main.cpp`) |
| `data/` | what goes beside it in `/system/webkit`: Fontconfig's configuration (the pages' fonts and CSS families) and the web's file types |
| `gst/` | GStreamer on PeOS: the plugins linked in and registered at the start (`plugins.c`: no `dlopen`, no registry), PeOS's sound (`peosaudiosink.c`), its microphone, its cameras and the screen a page shares (`peossrc.c`) |
| `LICENSE` | the GNU LGPL 2.1, WebKit's licence; each file the patch touches keeps its own (LGPL 2.1 or BSD) |

## What the patch does

- **PeOS is a system WebKit knows**: `OS(PEOS)`, from the compiler's
  `__peos__`, among the Unix-like systems; libpas, JavaScriptCore's memory
  allocator, has its own `BOS_PEOS` / `PAS_OS_PEOS`.
- **Locks and time**: libpas waits on PeOS's address waits
  (`peos_wait_word`, `peos_wake`) instead of futexes; random numbers come
  from `peos_random` (there is no `/dev/urandom`); the process's memory
  from `peos_proc_memory`.
- **The garbage collector looks at other threads' stacks** by stopping them
  and reading their registers. On Linux that takes a signal; PeOS has three
  calls instead, `peos_thread_suspend`, `peos_thread_resume` and
  `peos_thread_regs`, which work only on threads of one's own process.
  Without signals JavaScriptCore uses its polling traps, and WebAssembly
  checks its bounds in code.
- **PeOS's display for the WPE Platform API** (`wpe/peos`): the page is
  the body of the app's Starlight window. The window speaks Starlight's
  protocol (SLUI) on the app's standard input and output, and its pixels
  are shared memory. The WebProcess draws with OpenGL ES (or on the CPU,
  with no GPU) and reads the frame back into a shared bitmap; the display
  copies only what changed into the window. Starlight tells the window the
  screen's size, the pages' `screen.width`.
  Mouse, wheel, keys (the characters from the user's layout), the cursor,
  and Starlight's clipboard become WebKit's events. PeOS copies and pastes
  with Caps+A and Caps+S, in pages too: they reach WebKit's editor as the
  keyboard's Copy and Paste keys, while Ctrl+C and Ctrl+V reach the page
  as plain keys and copy nothing.
- **EGL linked in**: Mesa's EGL for PeOS is part of the program (no
  `dlopen`): the WebProcess opens a surfaceless display, and ANGLE asks it
  for its functions directly. Without a GPU there is no EGL display, and
  acceleration and WebGL are off.
- **All static**: WebKit's parts are static libraries; GLib's TLS module
  (glib-networking with OpenSSL) is linked in and loaded by the
  NetworkProcess itself.
- **The JIT never has a page writable and executable at once.** Its code
  memory is shared memory seen twice: read and execute (where code runs,
  with the `jit` capability) and read and write (where JavaScriptCore writes
  it, at a fixed distance: `performJITMemcpy`). PeOS refuses a view that is
  both.

The pieces of the C library WebKit needs and PeOS's own library does not
have (`ucontext.h`, the 16-byte atomics, `pthread_getattr_np`...) are in
PeOS's compatibility library, libpeos-compat, not in this patch.

## Where it stands

Inside PeOS, in QEMU with KVM (December 2026):

- **WebKit in a window**: a test app opened from Starlight's launcher loads
  a local page in about 200 ms and the same page over HTTPS in about
  470 ms; their colours are checked pixel by pixel in the window, their
  title and DOM through JavaScript; then QEMU clicks, types, copies and
  pastes through Starlight's clipboard, and scrolls with the wheel.

- **test262**, the official ECMAScript tests: 39,663 of 40,116 pass
  (98.87%). Almost all the others are proposals newer than JavaScriptCore
  2.54.
- **JavaScriptCore's own stress tests** (`JSTests/stress`, each in its own
  `jsc`): 5,201 of 5,207 pass (99.88%), the sampling profiler's included.
- **Against Pegasus's own engine**, the same script: 573 ms against
  2,654 ms, 4.6 times faster.

The plan goes on with WebKit itself: a WPE backend for PeOS's windows and
input, then the browser app, the media and the GPU; now the sites that
matter (YouTube, Discord) on real machines.
