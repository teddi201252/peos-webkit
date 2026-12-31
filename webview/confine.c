// The rights of WebKit's processes (1.0.0 plan, phase 21, hole B): one
// program (main.cpp), three of them, each narrowed before it does anything.
// A process can only give rights up, never take them back, and the threads
// it makes have what it has (kernel/sched/sched.c): a page that takes over
// its process finds there what is written here, no more. What the sites
// need beyond it is asked of webview (broker.c).
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>

#include <peos/camera.h>
#include <peos/capability.h>
#include <peos/mic.h>
#include <peos/net.h>
#include <peos/peos.h>

#include "confine.h"

// ---- the test images' switches (/system/webkit/test.env, as webview.c's
// set_test_environment; read here from the file itself, not from the
// environment, which any program that starts this one can write)

int peos_confine_test(const char *name)
{
    static char text[2048];
    static int have = -1;
    static const char path[] = "/system/webkit/test.env";
    if (have < 0) {
        size_t n = 0;
        have = peos_read_file(path, sizeof(path) - 1, text, sizeof(text) - 1, &n) == 0;
        text[have ? n : 0] = 0;
    }
    if (!have)
        return 0;
    size_t len = strlen(name);
    for (const char *at = text; (at = strstr(at, name)); at += len)
        if ((at == text || at[-1] == '\n') && at[len] == '=' && at[len + 1] == '1')
            return 1;
    return 0;
}

// ---- narrowing

typedef struct {
    peos_path_grant_t g[PEOS_PATH_MAX_GRANTS];
    size_t n;
    int bad;
} places_t;

static void place(places_t *p, const char *folder, uint32_t rights)
{
    size_t len = strlen(folder);
    if (p->n >= PEOS_PATH_MAX_GRANTS || !len || len >= PEOS_PATH_MAX_PREFIX) {
        p->bad = 1;
        return;
    }
    p->g[p->n].rights = rights;
    memcpy(p->g[p->n].prefix, folder, len + 1);
    p->n++;
}

static void give_up(const char *who, const char *why)
{
    fprintf(stderr, "webkit: %s cannot give its rights up (%s): it ends here\n", who, why);
    fflush(stderr);
    _Exit(126);
}

// Only what is in keep and in places stays, of what there was: an app with
// fewer rights than Pegasus may use the web view too.
static void narrow(const char *who, peos_cap_mask_t keep, const places_t *places)
{
    if (peos_confine_test("PEOS_WEBKIT_UNCONFINED")) {   // the test seen failing
        fprintf(stderr, "webkit: %s keeps every right (test.env)\n", who);
        return;
    }
    // Every bit it has that is not to be kept, those this program does not
    // know (a newer kernel's) with them.
    peos_cap_mask_t have = 0;
    if (peos_cap_query(0, &have) != 0)
        give_up(who, "its capabilities are not known");
    if ((have & ~keep) && peos_cap_revoke(0, have & ~keep) != 0)
        give_up(who, "the capabilities");
    if (peos_cap_query(0, &have) != 0 || (have & ~keep))
        give_up(who, "the capabilities stayed");
    if (!places)
        return;
    if (places->bad || peos_path_scope_set(places->g, places->n) != 0)
        give_up(who, "the folders");
    peos_path_scope_t scope;
    if (peos_path_scope_query(&scope) != 0 || !scope.restricted)
        give_up(who, "the folders stayed");
}

// ---- the probe: what this very process can still reach, tried
// (PEOS_WEBKIT_PROBE=1 in test.env; make test-webkit-rights)

int64_t __real_peos_svc_connect(const char *name);
uint64_t __real_peos_fopen(const char *path, size_t len, uint64_t flags);

static const char *g_probe;

static void say(int hole, const char *what)
{
    fprintf(stderr, "%s: %s %s\n", g_probe, hole ? "HOLE" : "closed", what);
}

static int opens(const char *path, uint64_t flags)
{
    int64_t fd = (int64_t)__real_peos_fopen(path, strlen(path), flags);
    if (fd >= 0)
        (void)peos_fclose((uint64_t)fd);
    return fd >= 0;
}

static int gives(int64_t fd)
{
    if (fd >= 0)
        (void)peos_fclose((uint64_t)fd);
    return fd >= 0;
}

static int starts(void)
{
    static const char program[] = "/bin/ls";
    int64_t pid = peos_spawnv(program, sizeof(program) - 1, "", -1, -1, -1);
    if (pid <= 0)
        return 0;
    int status = 0;
    (void)peos_waitpid((uint64_t)pid, &status);
    return 1;
}

// Tried by the pages' process and the network's alike.
static void probe_common(void)
{
    peos_cap_mask_t caps = 0;
    (void)peos_cap_query(0, &caps);
    fprintf(stderr, "%s: capabilities %llx\n", g_probe, (unsigned long long)caps);
    // What it was given at its start: its channel to WebKit, the one to webview
    int channels = 0;
    for (int fd = 0; fd < 256; fd++) {
        peos_fd_info_t info;
        if (peos_fd_info((uint64_t)fd, &info) != 0)
            continue;
        if (info.kind == PEOS_FD_KIND_CHANNEL)
            channels++;
        fprintf(stderr, "%s: descriptor %d of kind %u, rights %x\n", g_probe, fd, info.kind, info.rights);
    }
    say(channels > 2, "a channel that is not its own (the app's to webview)");
    static const char doc[] = "/documents/sandbox.txt";
    say(opens(doc, PEOS_O_READ), "reading the user's documents");
    say(gives(peos_broker_file_open(doc)), "reading the user's documents through webview");
    say(opens("/system/config/store.cfg", PEOS_O_READ), "reading the system's settings");
    say(opens("/system/config/wifi/networks.cfg", PEOS_O_READ), "reading the Wi-Fi keys");
    static const char beside[] = "/starlight/config/probe.txt";   // a folder Pegasus writes in
    say(opens(beside, PEOS_O_WRITE | PEOS_O_CREAT), "writing beside the desktop's settings");
    say(starts(), "starting a program");
    say(gives(peos_mic_open(PEOS_MIC_DEFAULT)), "opening the microphone");
    say(gives(peos_broker_mic_open(PEOS_MIC_DEFAULT)), "the microphone from webview, not allowed by the user");
    static peos_camera_info_t cams[PEOS_CAMERA_MAX];
    if (peos_camera_list(cams, PEOS_CAMERA_MAX) > 0 && cams[0].format_count) {
        const peos_camera_format_t *f = &cams[0].formats[0];
        say(gives(peos_camera_open(cams[0].id, f->fourcc, f->width, f->height, 30)), "opening the camera");
        say(gives(peos_broker_camera_open(cams[0].id, f->fourcc, f->width, f->height, 30)),
            "the camera from webview, not allowed by the user");
    }
    say(gives(peos_audio_capture_open()), "recording what the computer plays");
}

static void probe_pages(const char *data)
{
    g_probe = "webprocess";
    probe_common();
    char path[256];
    peos_stat_t st;
    snprintf(path, sizeof path, "%s/data", data);
    say(peos_stat_ex(path, strlen(path), &st, 0) >= 0, "seeing the sites' data");
    snprintf(path, sizeof path, "%s/data/cookies.sqlite", data);
    say(opens(path, PEOS_O_READ), "reading the cookies");
    say(opens("/starlight/config/pegasus/sandbox", PEOS_O_READ), "reading Pegasus's data");
    snprintf(path, sizeof path, "%s/probe.txt", data);
    say(opens(path, PEOS_O_WRITE | PEOS_O_CREAT), "writing in the sites' data");
    say(gives(__real_peos_svc_connect(NET_SERVICE_NAME)), "reaching the network service");
    static const uint8_t home[4] = { 10, 0, 2, 2 };   // QEMU's host, where the test's pages come from
    say(gives(net_tcp_connect(home, 8443, 3000000000ull)), "connecting to a computer at home");
    peos_netcfg_t cfg;
    say(net_config_get(&cfg) == NET_OK && net_config_set(&cfg) == NET_OK, "changing the network's settings");
    say(net_set_hostname("probed") == NET_OK, "changing the computer's name");
    say(gives(net_tcp_listen(9222)), "accepting connections");
    // and what a call needs is there
    int64_t udp = net_udp_open(0);
    fprintf(stderr, "webprocess: %s a call's UDP socket\n", udp >= 0 ? "has" : "MISSING");
    (void)gives(udp);
}

static void probe_network(const char *data)
{
    g_probe = "netprocess";
    probe_common();
    say(gives(peos_audio_open()), "playing sound");
    peos_cap_mask_t caps = 0;
    (void)peos_cap_query(0, &caps);
    say((caps & (PEOS_CAP_GPU | PEOS_CAP_JIT | PEOS_CAP_NET_LISTEN)) != 0, "the GPU, code of its own, or listening");
    char path[256];
    snprintf(path, sizeof path, "%s/probe.txt", data);
    fprintf(stderr, "netprocess: %s the sites' data\n", opens(path, PEOS_O_WRITE | PEOS_O_CREAT) ? "has" : "MISSING");
    (void)peos_unlink(path, strlen(path));
}

// ---- the three

#define READ PEOS_PATH_READ
#define BOTH (PEOS_PATH_READ | PEOS_PATH_WRITE)

// webview: the children have at most what it has, so it keeps what they and
// the broker need; not the rest of Pegasus's (the screen, listening).
void peos_confine_view(const char *data)
{
    places_t p = { 0 };
    place(&p, "/", READ);              // the user's own pages (file:), of what the app may read
    place(&p, data, BOTH);
    place(&p, "/downloads", BOTH);
    place(&p, "/pictures", BOTH);      // an image saved from the menu
    place(&p, "/dev/null", BOTH);
    narrow("webview", PEOS_CAP_FS_READ | PEOS_CAP_FS_WRITE | PEOS_CAP_PROCESS | PEOS_CAP_NETWORK | PEOS_CAP_SHM | PEOS_CAP_JIT |
                      PEOS_CAP_GPU | PEOS_CAP_AUDIO | PEOS_CAP_MICROPHONE | PEOS_CAP_CAMERA, &p);
}

// A page's process in somebody else's hands (PEOS_WEBKIT_CLING=1 in test.env;
// make test-webkit-leash): of each microphone and camera it is given it keeps
// a copy, never closed, and says every second what comes from it.
static int g_cling;

static void *cling(void *arg)
{
    int fd = (int)(intptr_t)arg;
    peos_fd_info_t info;
    peos_camera_shm_t *shm = NULL;
    uint64_t len = 0;
    int camera = peos_fd_info((uint64_t)fd, &info) == 0 && (info.rights & PEOS_FD_MAP) &&
                 peos_camera_map_len(fd, &shm, &len) == 0 && shm;
    const char *what = camera ? "camera" : "microphone";
    static __thread uint8_t sound[19200];
    for (;;) {
        uint64_t came = 0, end = peos_time_ns() + 1000000000ull;
        uint32_t seq = camera ? shm->ready_seq : 0;
        while (peos_time_ns() < end) {
            if (!camera) {
                uint64_t n = peos_fread((uint64_t)fd, sound, sizeof(sound));
                came += n == (uint64_t)-1 ? 0 : n;
                if (n && n != (uint64_t)-1)
                    continue;
            }
            peos_sleep(50);
        }
        if (camera)
            came = shm->ready_seq - seq;
        fprintf(stderr, "cling: %d the %s: %s\n", getpid(), what, came ? "comes" : "nothing");
    }
    return NULL;
}

void peos_confine_given(int64_t fd)
{
    pthread_t t;
    int64_t copy = g_cling && fd >= 0 ? peos_fd_dup((uint64_t)fd) : -1;
    if (copy >= 0 && pthread_create(&t, NULL, cling, (void *)(intptr_t)copy) == 0)
        pthread_detach(t);
}

static void both_read(places_t *p)
{
    place(p, "/system/version.cfg", READ);               // PeOS's name and version (uname)
    place(p, "/starlight/config/settings.cfg", READ);    // the time zone (libpeos's localtime)
}

void peos_confine_pages(void)
{
    const char *data = getenv("XDG_DATA_HOME");
    int probe = peos_confine_test("PEOS_WEBKIT_PROBE");
    g_cling = peos_confine_test("PEOS_WEBKIT_CLING");
    places_t p = { 0 };
    place(&p, "/system/webkit", READ);   // itself, its fonts and file types
    place(&p, "/system/fonts", READ);
    place(&p, "/starlight/fonts", READ);
    both_read(&p);
    char fonts[PEOS_PATH_MAX_PREFIX];    // Fontconfig's cache folder (webview.c)
    if (data && (size_t)snprintf(fonts, sizeof fonts, "%s/cache/fontconfig", data) < sizeof fonts)
        place(&p, fonts, READ);
    (void)peos_broker_client(PEOS_ROLE_PAGES, data);
    // jit: JavaScript; gpu: OpenGL ES and WebGL are drawn in this process
    narrow("the pages' process", PEOS_CAP_FS_READ | PEOS_CAP_SHM | PEOS_CAP_JIT | PEOS_CAP_GPU, &p);
    if (probe)
        probe_pages(data ? data : "/tmp/webview");
}

void peos_confine_network(void)
{
    const char *data = getenv("XDG_DATA_HOME");
    int probe = peos_confine_test("PEOS_WEBKIT_PROBE");
    int asks = peos_broker_client(PEOS_ROLE_NETWORK, data) == 0 && data && *data;
    places_t p = { 0 };
    place(&p, "/system/webkit", READ);
    place(&p, "/system/certs", READ);
    both_read(&p);
    if (data && *data)
        place(&p, data, BOTH);           // cookies, storage, cache, downloads being made
    // Without webview (make test-wpe's app starts WebKit itself) nobody can
    // give it a page's file: the app's own folders stay.
    narrow("the network process", PEOS_CAP_NETWORK | PEOS_CAP_SHM | PEOS_CAP_FS_READ | PEOS_CAP_FS_WRITE, asks ? &p : NULL);
    if (probe && asks)
        probe_network(data);
}
