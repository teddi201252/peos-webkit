// What each of WebKit's three processes may do (confine.c), and what the
// two that work for the sites must ask webview for (broker.c). 1.0.0 plan,
// phase 21, hole B: they ran with every right of Pegasus.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The rights and the folders given up, before anything of WebKit runs. The
// process ends when it cannot: it never goes on with too much.
void peos_confine_view(const char *data);     // webview (WebKit's UI process)
void peos_confine_pages(void);                // WPEWebProcess: the sites' code
void peos_confine_network(void);              // WPENetworkProcess
// Whether /system/webkit/test.env (no image of the system has it) says name=1.
int peos_confine_test(const char *name);

// ---- broker.c, the processes' side

#define PEOS_BROKER_ENV "PEOS_WEBKIT_BROKER"  // the descriptor of the channel to webview

enum { PEOS_ROLE_VIEW = 0, PEOS_ROLE_PAGES, PEOS_ROLE_NETWORK };
// From now on this process asks webview over the channel in the
// environment; own: the folder it keeps for itself. 0: there is a channel.
int peos_broker_client(int role, const char *own);
int64_t peos_broker_audio_open(void);         // as peos_audio_open
int64_t peos_broker_mic_open(uint32_t which); // as peos_mic_open, once the user allowed the page
int64_t peos_broker_camera_open(uint32_t id, uint32_t fourcc, uint32_t width, uint32_t height, uint32_t fps);
void peos_confine_given(int64_t fd);          // (a test's: confine.c)
int64_t peos_broker_file_open(const char *path);   // the network process: a file of a page the user opened

// ---- broker.c, webview's side (its main loop)

#define PEOS_BROKER_MICROPHONE 1
#define PEOS_BROKER_CAMERA 2
// The user allowed a page to use them: the process it runs in may open them.
void peos_broker_allow(int pid, int what);
// No more: what it has open of them ends now, whatever copies it made
// (peos_capture_leash), and it opens no other until the user allows it again.
void peos_broker_take_back(int pid, int what);
// What it has open now: the kernel's word, not the process's.
int peos_broker_holds(int pid);
// webview.c: what a process has open changed
void peos_webview_devices(int pid);
// webview.c: whether the network process may read this path (a page of the
// user's own files is open there); pid: only if that page is in this process
int peos_webview_file_allowed(const char *path, int pid);
int peos_webview_above_data(const char *path);   // a folder the pages' data is in

#ifdef __cplusplus
}
#endif
