// What the processes that work for the sites may not do themselves, asked of
// webview (1.0.0 plan, phase 21, hole B).
//
// WPEWebProcess runs the sites' code: it has no network, no devices, no
// writing. It still plays sound, hears the microphone the user allowed and
// has the calls' UDP sockets (WebRTC's are GStreamer's, in that process).
// webview, which knows what the user allowed, opens them and passes the
// descriptor: with it the process reads or writes that one thing, and the
// data does not go through webview.
// WPENetworkProcess has the network and the sites' data; the files of a
// page of the user's own (file:) come to it through a pipe.
//
// Each process has a channel to webview (PEOS_BROKER_ENV). A request is a
// message on it with one end of a new channel, where the answer comes: the
// threads of a process ask at the same time.
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <glib-unix.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <peos/camera.h>
#include <peos/mic.h>
#include <peos/net.h>
#include <peos/peos.h>

#include "confine.h"

enum { ASK_NET = 1, ASK_AUDIO, ASK_MIC, ASK_CAMERA, ASK_STAT, ASK_OPEN, ASK_LIST, ASK_MEDIA };

typedef struct {
    uint32_t op;
    uint32_t a[5];
    uint32_t path_len;          // the path follows
} ask_t;

// A media file's requests (ASK_MEDIA), each answered with an int64_t: the
// bytes are in the memory the two share.
#define MEDIA_WINDOW 65536u
#define MEDIA_MAX (8ull << 30)  // of one process, all its files together
typedef struct {
    uint64_t at;
    uint32_t len, write;
} media_ask_t;

typedef struct {
    int64_t result;             // the call's own; a descriptor comes attached
    peos_stat_t st;             // ASK_STAT
} answer_t;

#define ASK_PATH_MAX (PEOS_CHANNEL_MSG_MAX - sizeof(ask_t))

// ---- the processes' side

static int g_role = PEOS_ROLE_VIEW;
static int64_t g_broker = -1;
static char g_own[PEOS_PATH_MAX_PREFIX];

int peos_broker_client(int role, const char *own)
{
    const char *fd = getenv(PEOS_BROKER_ENV);
    g_role = role;
    g_broker = fd && *fd ? strtol(fd, NULL, 10) : -1;
    if (own)
        g_strlcpy(g_own, own, sizeof(g_own));
    return g_broker >= 0 ? 0 : -1;
}

// The request sent: the end where its answer comes, or -1.
static int64_t ask(uint32_t op, const uint32_t a[5], const char *path, size_t path_len)
{
    if (g_broker < 0 || path_len > ASK_PATH_MAX)
        return -1;
    int64_t pair[2];
    if (peos_channel_create(pair) != 0)
        return -1;
    uint8_t buf[PEOS_CHANNEL_MSG_MAX];
    ask_t q;
    memset(&q, 0, sizeof(q));
    q.op = op;
    if (a)
        memcpy(q.a, a, sizeof(q.a));
    q.path_len = (uint32_t)path_len;
    memcpy(buf, &q, sizeof(q));
    if (path_len)
        memcpy(buf + sizeof(q), path, path_len);
    peos_channel_msg_t m;
    memset(&m, 0, sizeof(m));
    m.data = buf;
    m.len = (uint32_t)(sizeof(q) + path_len);
    m.nfds = 1;
    m.fds[0].fd = (int32_t)pair[1];
    m.fds[0].rights = PEOS_FD_RIGHTS_ALL;
    int64_t r = peos_channel_send(g_broker, &m, 0);
    (void)peos_fclose((uint64_t)pair[1]);
    if (r == 0)
        return pair[0];
    (void)peos_fclose((uint64_t)pair[0]);
    return -1;
}

// The answer: its result, or the descriptor that came with it.
static int64_t ask_wait(uint32_t op, const uint32_t a[5], const char *path, size_t path_len, answer_t *out)
{
    int64_t end = ask(op, a, path, path_len);
    if (end < 0)
        return -1;
    answer_t ans;
    memset(&ans, 0, sizeof(ans));
    ans.result = -1;
    peos_channel_msg_t m;
    memset(&m, 0, sizeof(m));
    m.data = &ans;
    m.len = sizeof(ans);
    int64_t r = peos_channel_recv(end, &m, 0);   // webview gone: closed, -1
    (void)peos_fclose((uint64_t)end);
    if (r < 0 || m.len != sizeof(ans))
        ans.result = -1;
    if (r >= 0 && m.nfds) {
        if (ans.result >= 0)
            ans.result = m.fds[0].fd;
        else
            (void)peos_fclose((uint64_t)m.fds[0].fd);
    }
    if (out)
        *out = ans;
    return ans.result;
}

int64_t peos_broker_audio_open(void)
{
    return g_broker < 0 ? peos_audio_open() : ask_wait(ASK_AUDIO, NULL, NULL, 0, NULL);
}

int64_t peos_broker_mic_open(uint32_t which)
{
    uint32_t a[5] = { which, 0, 0, 0, 0 };
    int64_t fd = g_broker < 0 ? peos_mic_open(which) : ask_wait(ASK_MIC, a, NULL, 0, NULL);
    peos_confine_given(fd);
    return fd;
}

int64_t peos_broker_camera_open(uint32_t id, uint32_t fourcc, uint32_t width, uint32_t height, uint32_t fps)
{
    uint32_t a[5] = { id, fourcc, width, height, fps };
    int64_t fd = g_broker < 0 ? peos_camera_open(id, fourcc, width, height, fps) : ask_wait(ASK_CAMERA, a, NULL, 0, NULL);
    peos_confine_given(fd);
    return fd;
}

int64_t peos_broker_file_open(const char *path)
{
    return ask_wait(ASK_OPEN, NULL, path, strlen(path), NULL);
}

// libpeos's own calls, for all of WebKit and its libraries (the link's
// --wrap, build.sh webview): the same as always but in the two processes.

int64_t __real_peos_svc_connect(const char *name);
int64_t __wrap_peos_svc_connect(const char *name)
{
    if (g_role == PEOS_ROLE_PAGES && g_broker >= 0 && name && !strcmp(name, NET_SERVICE_NAME))
        return ask(ASK_NET, NULL, NULL, 0);   // the request to netd goes on it as it is
    return __real_peos_svc_connect(name);
}

// path is folder, or something in it.
static int under(const char *path, size_t len, const char *folder)
{
    size_t n = strlen(folder);
    return n && len >= n && !memcmp(path, folder, n) && (len == n || path[n] == '/');
}

// The folders other systems have and PeOS does not, where WebKit and its
// libraries look all the same (/etc/machine-info, /proc/sys...): nothing is
// there, and it is answered here. Asked of the kernel, a narrowed process
// hears "not allowed", which GLib tells the log each time.
static int elsewhere(const char *path, size_t len)
{
    static const char *const folders[] = { "/etc", "/proc", "/sys", "/usr", "/var", "/run", "/mnt", "/packages", "/.flatpak-info",
                                           "/dev/urandom", "/system/config/ssl", "/public_suffix_list.dat" };
    for (size_t i = 0; g_role != PEOS_ROLE_VIEW && path && i < G_N_ELEMENTS(folders); i++)
        if (under(path, len, folders[i]))
            return 1;
    // of the sites' data the pages' process has the fonts' list alone
    if (g_role == PEOS_ROLE_PAGES && path && under(path, len, g_own)) {
        size_t n = strlen(g_own);
        return !under(path + n, len - n, "/cache/fontconfig");
    }
    return 0;
}

// A path this process does not have of its own: webview is asked.
static int others_file(const char *path, size_t len)
{
    static const char *const own[] = { "/system/webkit", "/system/fonts", "/system/certs", "/system/version.cfg",
                                      "/dev", "/starlight/fonts", "/starlight/config/settings.cfg" };   // confine.c
    if (g_role == PEOS_ROLE_VIEW || g_broker < 0 || !path || !len || path[0] != '/' || under(path, len, g_own))
        return 0;
    for (size_t i = 0; i < G_N_ELEMENTS(own); i++)
        if (under(path, len, own[i]))
            return 0;
    return 1;
}

// ---- the media being played
//
// GStreamer keeps what it downloads of a film or a sound in a file, to go
// back in it (a site's server may not give a piece again). The pages'
// process writes no files: webview keeps it, reads and writes it for the
// process, and removes it at the end. Here it is a descriptor as any other:
// the channel to webview, with the calls on a file sent there.
#define MEDIA_FDS 1024
typedef struct {
    pthread_mutex_t lock;
    uint8_t *window;
    uint64_t at, size;
} media_t;
static media_t *g_media[MEDIA_FDS];

static media_t *media_of(uint64_t fd)
{
    return g_role == PEOS_ROLE_PAGES && fd < MEDIA_FDS ? __atomic_load_n(&g_media[fd], __ATOMIC_ACQUIRE) : NULL;
}

static int64_t media_open(void)
{
    int64_t end = ask(ASK_MEDIA, NULL, NULL, 0);
    if (end < 0)
        return -1;
    answer_t ans;
    peos_channel_msg_t m;
    memset(&m, 0, sizeof(m));
    m.data = &ans;
    m.len = sizeof(ans);
    int64_t got = peos_channel_recv(end, &m, 0);
    media_t *f = NULL;
    if (got >= 0 && m.nfds && end < MEDIA_FDS && (f = calloc(1, sizeof(*f)))) {
        uint64_t w = peos_shm_view(m.fds[0].fd, 0, 0, MEDIA_WINDOW, PEOS_PROT_READ | PEOS_PROT_WRITE, 0);
        if (!w || w == (uint64_t)-1) {
            free(f);
            f = NULL;
        } else
            f->window = (uint8_t *)(uintptr_t)w;
    }
    for (uint32_t i = 0; got >= 0 && i < m.nfds; i++)
        (void)peos_fclose((uint64_t)m.fds[i].fd);
    if (!f) {
        (void)peos_fclose((uint64_t)end);
        return -1;
    }
    pthread_mutex_init(&f->lock, NULL);
    __atomic_store_n(&g_media[end], f, __ATOMIC_RELEASE);
    return end;
}

static uint64_t media_io(uint64_t fd, media_t *f, void *to, const void *from, size_t len)
{
    size_t done = 0;
    int bad = 0;
    pthread_mutex_lock(&f->lock);
    while (done < len) {
        media_ask_t q = { f->at, (uint32_t)(len - done < MEDIA_WINDOW ? len - done : MEDIA_WINDOW), from != NULL };
        if (from)
            memcpy(f->window, (const uint8_t *)from + done, q.len);
        int64_t n = -1;
        peos_channel_msg_t m;
        memset(&m, 0, sizeof(m));
        m.data = &q;
        m.len = sizeof(q);
        if (peos_channel_send((int64_t)fd, &m, 0) == 0) {
            memset(&m, 0, sizeof(m));
            m.data = &n;
            m.len = sizeof(n);
            if (peos_channel_recv((int64_t)fd, &m, 0) < 0 || m.len != sizeof(n))
                n = -1;
        }
        if (n < 0 || n > (int64_t)q.len) {
            bad = 1;
            break;
        }
        if (to)
            memcpy((uint8_t *)to + done, f->window, (size_t)n);
        f->at += (uint64_t)n;
        if (from && f->at > f->size)
            f->size = f->at;
        done += (size_t)n;
        if ((uint32_t)n < q.len)   // the end of the file
            break;
    }
    pthread_mutex_unlock(&f->lock);
    return bad && !done ? (uint64_t)-1 : done;
}

uint64_t __real_peos_fread(uint64_t fd, void *buf, size_t len);
uint64_t __wrap_peos_fread(uint64_t fd, void *buf, size_t len)
{
    media_t *f = media_of(fd);
    return f ? media_io(fd, f, buf, NULL, len) : __real_peos_fread(fd, buf, len);
}

uint64_t __real_peos_fwrite(uint64_t fd, const void *buf, size_t len);
uint64_t __wrap_peos_fwrite(uint64_t fd, const void *buf, size_t len)
{
    media_t *f = media_of(fd);
    return f ? media_io(fd, f, NULL, buf, len) : __real_peos_fwrite(fd, buf, len);
}

// stdio's own write
uint64_t __real_peos_write_fd(uint64_t fd, const void *buf, size_t len);
uint64_t __wrap_peos_write_fd(uint64_t fd, const void *buf, size_t len)
{
    media_t *f = media_of(fd);
    return f ? media_io(fd, f, NULL, buf, len) : __real_peos_write_fd(fd, buf, len);
}

uint64_t __real_peos_fseek(uint64_t fd, size_t at);
uint64_t __wrap_peos_fseek(uint64_t fd, size_t at)
{
    media_t *f = media_of(fd);
    if (!f)
        return __real_peos_fseek(fd, at);
    pthread_mutex_lock(&f->lock);
    f->at = at;
    pthread_mutex_unlock(&f->lock);
    return 0;
}

uint64_t __real_peos_fsize(uint64_t fd);
uint64_t __wrap_peos_fsize(uint64_t fd)
{
    media_t *f = media_of(fd);
    return f ? f->size : __real_peos_fsize(fd);
}

uint64_t __real_peos_fclose(uint64_t fd);
uint64_t __wrap_peos_fclose(uint64_t fd)
{
    media_t *f = media_of(fd);
    if (f) {   // webview removes the file when the channel closes
        __atomic_store_n(&g_media[fd], NULL, __ATOMIC_RELEASE);
        (void)peos_munmap((uint64_t)(uintptr_t)f->window, MEDIA_WINDOW);
        pthread_mutex_destroy(&f->lock);
        free(f);
    }
    return __real_peos_fclose(fd);
}

static int media_path(const char *path, size_t len)
{
    const char *folder = getenv("WPE_SHELL_MEDIA_DISK_CACHE_PATH");
    return g_role == PEOS_ROLE_PAGES && g_broker >= 0 && folder && under(path, len, folder);
}

uint64_t __real_peos_unlink(const char *path, size_t len);
uint64_t __wrap_peos_unlink(const char *path, size_t len)
{
    return media_path(path, len) ? 0 : __real_peos_unlink(path, len);
}

uint64_t __real_peos_fopen(const char *path, size_t len, uint64_t flags);
uint64_t __wrap_peos_fopen(const char *path, size_t len, uint64_t flags)
{
    if ((flags & PEOS_O_CREAT) && media_path(path, len))
        return (uint64_t)media_open();
    if (elsewhere(path, len))
        return (uint64_t)-1;
    // the pages' process writes no file (Fontconfig tries a hundred names)
    if (g_role == PEOS_ROLE_PAGES && (flags & (PEOS_O_WRITE | PEOS_O_CREAT | PEOS_O_TRUNC)) && !under(path, len, "/dev"))
        return (uint64_t)-1;
    if (g_role == PEOS_ROLE_NETWORK && !(flags & (PEOS_O_WRITE | PEOS_O_CREAT | PEOS_O_TRUNC)) && others_file(path, len))
        return (uint64_t)ask_wait(ASK_OPEN, NULL, path, len, NULL);
    return __real_peos_fopen(path, len, flags);
}

// WebKit sizes its shared memories (the drawings, the scripts) with
// ftruncate(): a file first, then a memory (compat/src/fs.c). For the pages'
// process, which writes no file, the kernel would stop at the first.
int64_t __real_peos_ftruncate(uint64_t fd, uint64_t size);
int64_t __wrap_peos_ftruncate(uint64_t fd, uint64_t size)
{
    return g_role == PEOS_ROLE_PAGES ? PEOS_FS_ENOTSUP : __real_peos_ftruncate(fd, size);
}

int64_t __real_peos_stat_ex(const char *path, size_t len, peos_stat_t *out, uint32_t flags);
int64_t __wrap_peos_stat_ex(const char *path, size_t len, peos_stat_t *out, uint32_t flags)
{
    if (elsewhere(path, len))
        return PEOS_FS_ENOENT;
    // (the pages' process too: WebKit there looks whether what a page of the
    // user's names is on the same disk as it)
    if (!others_file(path, len))
        return __real_peos_stat_ex(path, len, out, flags);
    uint32_t a[5] = { flags, 0, 0, 0, 0 };
    answer_t ans;
    int64_t r = ask_wait(ASK_STAT, a, path, len, &ans);
    if (r >= 0 && out)
        *out = ans.st;
    return r;
}

// A folder's names come in a shared memory.
uint64_t __real_peos_readdir(const char *path, size_t len, char *out, size_t cap);
uint64_t __wrap_peos_readdir(const char *path, size_t len, char *out, size_t cap)
{
    // cap may carry PEOS_READDIR_LINKS: webview takes it out
    if (elsewhere(path, len))
        return (uint64_t)-1;
    if (g_role != PEOS_ROLE_NETWORK || !others_file(path, len))
        return __real_peos_readdir(path, len, out, cap);
    uint32_t a[5] = { (uint32_t)cap, (uint32_t)((uint64_t)cap >> 32), 0, 0, 0 };
    answer_t ans;
    int64_t fd = ask_wait(ASK_LIST, a, path, len, &ans);
    if (fd < 0)
        return (uint64_t)-1;
    uint64_t n = ans.st.size, r = (uint64_t)-1;   // the bytes of the names
    uint64_t at = peos_shm_view(fd, 0, 0, n + 1, PEOS_PROT_READ, 0);
    if (at && at != (uint64_t)-1) {
        memcpy(out, (const void *)(uintptr_t)at, n);
        (void)peos_munmap(at, n + 1);
        r = n;
    }
    (void)peos_fclose((uint64_t)fd);
    return r;
}

// ---- webview's side

typedef struct {
    int refs;                   // the process's own, and one a file
    uint64_t bytes;             // of the files there are now
    int64_t gone[2];            // a channel, its second end closed when the process is
} media_all_t;

typedef struct {
    int fd, pid, role;
    int allowed;                // PEOS_BROKER_*
    int relays;                 // requests to netd still going
    struct relay *first;        // these
    struct hold *holds;         // the microphones and cameras it has open
    media_all_t *media;         // the media files kept for it
} child_t;

// A microphone or a camera given to a process: it can keep a copy of the
// descriptor whatever it says, so its stream is on a leash held here.
typedef struct hold {
    struct hold *next;
    child_t *child;
    int what;                   // PEOS_BROKER_*
    int leash;                  // peos_capture_leash: closed, the stream ends
    guint src;
} hold_t;

#define HOLDS_MAX 16            // open at once by one process

static GPtrArray *g_children;   // child_t
#define MEDIA_FILES 256         // of one process, at once
#define RELAYS_MAX 128          // of one process, at once
#define ASKS_A_TURN 64          // of one process, before the others and the user's keys
#define FEEDS_MAX 256           // files being read for the pages of the user's own

static void keep(int64_t fd) { (void)fcntl((int)fd, F_SETFD, FD_CLOEXEC); }   // not for the processes started later

static child_t *child_by_pid(int pid)
{
    for (guint i = 0; g_children && i < g_children->len; i++) {
        child_t *c = g_ptr_array_index(g_children, i);
        if (c->pid == pid && pid > 0)
            return c;
    }
    return NULL;
}

void peos_broker_allow(int pid, int what)
{
    child_t *c = child_by_pid(pid);
    if (c && c->role == PEOS_ROLE_PAGES)
        c->allowed |= what;
}

// The leash let go: the stream ends, if it had not.
static void hold_end(hold_t *h)
{
    hold_t **at = &h->child->holds;
    while (*at != h)
        at = &(*at)->next;
    *at = h->next;
    g_source_remove(h->src);
    (void)close(h->leash);
    g_free(h);
}

static gboolean on_hold_over(int fd, GIOCondition cond, gpointer data)
{
    (void)fd;
    (void)cond;
    hold_t *h = data;
    int pid = h->child->pid;
    hold_end(h);
    peos_webview_devices(pid);
    return G_SOURCE_CONTINUE;   // (removed above)
}

// 0: fd is not to be given (no leash, or too many open).
static int hold_new(child_t *c, int what, int64_t fd)
{
    int n = 0;
    for (hold_t *h = c->holds; h; h = h->next)
        n++;
    int64_t leash = n < HOLDS_MAX ? peos_capture_leash(fd) : -1;
    if (leash < 0)
        return 0;
    keep(leash);
    hold_t *h = g_new0(hold_t, 1);
    h->child = c;
    h->what = what;
    h->leash = (int)leash;
    h->next = c->holds;
    c->holds = h;
    h->src = g_unix_fd_add(h->leash, G_IO_IN, on_hold_over, h);
    return 1;
}

void peos_broker_take_back(int pid, int what)
{
    child_t *c = child_by_pid(pid);
    if (!c)
        return;
    c->allowed &= ~what;
    int took = 0;
    for (hold_t *h = c->holds, *next; h; h = next) {
        next = h->next;
        if (h->what & what) {
            hold_end(h);
            took++;
        }
    }
    if (took)
        peos_webview_devices(pid);
}

int peos_broker_holds(int pid)
{
    child_t *c = child_by_pid(pid);
    int what = 0;
    for (hold_t *h = c ? c->holds : NULL; h; h = h->next)
        what |= h->what;
    return what;
}

static void refused(const child_t *c, const char *what)
{
    static int said;
    if (said++ < 64)
        g_printerr("webview: %s %d asked for %s: no\n", c->role == PEOS_ROLE_PAGES ? "the pages' process" : "the network process",
                   c->pid, what);
}

// fd goes with the answer, and is closed here.
static void answer(int64_t end, const answer_t *ans, int64_t fd, uint32_t rights)
{
    peos_channel_msg_t m;
    memset(&m, 0, sizeof(m));
    m.data = (void *)ans;
    m.len = sizeof(*ans);
    if (fd >= 0) {
        m.nfds = 1;
        m.fds[0].fd = (int32_t)fd;
        m.fds[0].rights = rights;
    }
    (void)peos_channel_send(end, &m, PEOS_CHANNEL_NONBLOCK);
    if (fd >= 0)
        (void)close((int)fd);
}

// ---- a request to netd

typedef struct relay {
    child_t *child;             // there as long as this is: on_child
    struct relay *next;
    int client, svc;
    guint client_src, svc_src;
} relay_t;

static void relay_end(relay_t *r)
{
    relay_t **at = &r->child->first;
    while (*at != r)
        at = &(*at)->next;
    *at = r->next;
    r->child->relays--;
    if (r->client_src)
        g_source_remove(r->client_src);
    if (r->svc_src)
        g_source_remove(r->svc_src);
    if (r->client >= 0)
        (void)close(r->client);
    if (r->svc >= 0)
        (void)close(r->svc);
    g_free(r);
}

// An address of the internet: not this computer's, nor the home's network.
static int public_ip(const uint8_t ip[4])
{
    return !(ip[0] == 0 || ip[0] == 10 || ip[0] == 127 || ip[0] >= 224 || (ip[0] == 100 && (ip[1] & 0xc0) == 64) ||
             (ip[0] == 169 && ip[1] == 254) || (ip[0] == 172 && (ip[1] & 0xf0) == 16) || (ip[0] == 192 && ip[1] == 168));
}

// What a call needs of netd (libnice): its sockets, names, this computer's
// addresses. TCP is for a relay (TURN) out on the internet: a page's process
// taken over must not talk to the router or a computer at home.
static int net_allowed(const net_req_t *q)
{
    switch (q->op) {
    case NET_OP_UDP_OPEN:
        return q->port == 0 || q->port >= 1024;
    case NET_OP_TCP_CONNECT:
        return public_ip(q->ip);
    case NET_OP_RESOLVE:
    case NET_OP_CONFIG_GET:
    case NET_OP_IF_GET:
    case NET_OP_WAIT_ADDRESS:
        return 1;
    default:
        return 0;
    }
}

static gboolean on_netd(int fd, GIOCondition cond, gpointer data)
{
    (void)cond;
    relay_t *r = data;
    uint8_t buf[PEOS_CHANNEL_MSG_MAX];
    peos_channel_msg_t m;
    memset(&m, 0, sizeof(m));
    m.data = buf;
    m.len = sizeof(buf);
    int64_t got = peos_channel_recv(fd, &m, PEOS_CHANNEL_NONBLOCK);
    if (got == PEOS_CHANNEL_AGAIN)
        return G_SOURCE_CONTINUE;
    if (got >= 0) {
        (void)peos_channel_send(r->client, &m, PEOS_CHANNEL_NONBLOCK);   // the connection with it
        for (uint32_t i = 0; i < m.nfds; i++)
            (void)peos_fclose((uint64_t)m.fds[i].fd);
    }
    r->svc_src = 0;   // this source ends with the return
    relay_end(r);
    return G_SOURCE_REMOVE;
}

static gboolean on_net_client(int fd, GIOCondition cond, gpointer data)
{
    (void)cond;
    relay_t *r = data;
    child_t *c = r->child;
    net_req_t q;
    peos_channel_msg_t m;
    memset(&m, 0, sizeof(m));
    m.data = &q;
    m.len = sizeof(q);
    int64_t got = peos_channel_recv(fd, &m, PEOS_CHANNEL_NONBLOCK);
    if (got == PEOS_CHANNEL_AGAIN)
        return G_SOURCE_CONTINUE;
    for (uint32_t i = 0; got >= 0 && i < m.nfds; i++)
        (void)peos_fclose((uint64_t)m.fds[i].fd);
    // given up, or a second request: over
    if (got < 0 || r->svc >= 0 || m.len != sizeof(q))
        goto end;
    if (!net_allowed(&q)) {
        char what[64];
        g_snprintf(what, sizeof what, "the network (%u, %u.%u.%u.%u:%u)", q.op, q.ip[0], q.ip[1], q.ip[2], q.ip[3], q.port);
        refused(c, what);
        net_rep_t rep;
        memset(&rep, 0, sizeof(rep));
        rep.op = q.op;
        rep.status = NET_ERR_DENIED;
        memset(&m, 0, sizeof(m));
        m.data = &rep;
        m.len = sizeof(rep);
        (void)peos_channel_send(fd, &m, PEOS_CHANNEL_NONBLOCK);
        goto end;
    }
    int64_t svc;
    for (int i = 0; (svc = peos_svc_connect(NET_SERVICE_NAME)) == PEOS_CHANNEL_AGAIN && i < 100; i++)
        (void)peos_sleep(1);   // netd's queue of new ones is short (netclient.c)
    if (svc < 0)
        goto end;
    r->svc = (int)svc;
    keep(svc);
    memset(&m, 0, sizeof(m));
    m.data = &q;
    m.len = sizeof(q);
    if (peos_channel_send(svc, &m, PEOS_CHANNEL_NONBLOCK) != 0)
        goto end;
    r->svc_src = g_unix_fd_add(r->svc, G_IO_IN | G_IO_HUP, on_netd, r);
    return G_SOURCE_CONTINUE;   // from here on: whether it is given up
end:
    r->client_src = 0;
    relay_end(r);
    return G_SOURCE_REMOVE;
}

// ---- the files of the user's own pages

typedef struct {
    int file, pipe;
} feed_t;

static int g_feeds;

static gpointer feed(gpointer data)
{
    feed_t *f = data;
    uint8_t *buf = g_malloc(65536);
    for (ssize_t n; (n = read(f->file, buf, 65536)) > 0;) {
        uint64_t at = 0;
        while (at < (uint64_t)n) {
            uint64_t k = peos_fwrite((uint64_t)f->pipe, buf + at, (size_t)n - at);   // waits for its reader
            if (k == 0 || k == (uint64_t)-1)
                goto out;   // the reader closed it
            at += k;
        }
    }
out:
    g_free(buf);
    (void)close(f->pipe);
    (void)close(f->file);
    g_free(f);
    g_atomic_int_add(&g_feeds, -1);
    return NULL;
}

static int64_t open_fed(const char *path)
{
    peos_stat_t st;
    if (g_atomic_int_get(&g_feeds) >= FEEDS_MAX)   // each is a thread, as long as its reader likes
        return -1;
    if (peos_stat_ex(path, strlen(path), &st, 0) < 0 || st.kind != PEOS_STAT_FILE)
        return -1;
    int file = open(path, O_RDONLY | O_CLOEXEC);
    if (file < 0)
        return -1;
    uint64_t ends[2];
    if (peos_pipe(ends) == (uint64_t)-1) {
        (void)close(file);
        return -1;
    }
    keep((int64_t)ends[0]);
    keep((int64_t)ends[1]);
    feed_t *f = g_new0(feed_t, 1);
    f->file = file;
    f->pipe = (int)ends[1];
    g_atomic_int_add(&g_feeds, 1);
    GThread *t = g_thread_try_new("file", feed, f, NULL);
    if (!t) {
        g_atomic_int_add(&g_feeds, -1);
        (void)close(file);
        (void)close((int)ends[0]);
        (void)close((int)ends[1]);
        g_free(f);
        return -1;
    }
    g_thread_unref(t);
    return (int64_t)ends[0];
}

static int64_t list_shared(const char *path, uint64_t cap, uint64_t *len)
{
    uint64_t room = cap & ~(uint64_t)PEOS_READDIR_LINKS;
    if (!room || room > (16u << 20))
        return -1;
    char *names = g_try_malloc(room + 1);
    uint64_t n = names ? peos_readdir(path, strlen(path), names, cap) : (uint64_t)-1;
    int64_t fd = -1;
    if ((int64_t)n >= 0 && n <= room && (fd = peos_shm_create_fd(n + 1)) >= 0) {
        keep(fd);
        uint64_t at = peos_shm_view(fd, 0, 0, n + 1, PEOS_PROT_READ | PEOS_PROT_WRITE, 0);
        if (at && at != (uint64_t)-1) {
            memcpy((void *)(uintptr_t)at, names, n);
            (void)peos_munmap(at, n + 1);
            *len = n;
        } else {
            (void)close((int)fd);
            fd = -1;
        }
    }
    g_free(names);
    return fd;
}

// ---- the media being played, kept for a page's process

typedef struct {
    int end, file;
    uint8_t *window;
    char *path;
    uint64_t size;
    media_all_t *all;           // its process's (child_t.media)
} keep_media_t;

static void media_unref(media_all_t *all)
{
    if (g_atomic_int_dec_and_test(&all->refs)) {
        (void)close((int)all->gone[0]);
        g_free(all);
    }
}

// Room for the file to be `size` bytes long: a page must not fill the disk.
static int media_room(keep_media_t *k, uint64_t size)
{
    if (size <= k->size)
        return 1;
    uint64_t more = size - k->size;
    if (__atomic_add_fetch(&k->all->bytes, more, __ATOMIC_RELAXED) > MEDIA_MAX) {
        (void)__atomic_sub_fetch(&k->all->bytes, more, __ATOMIC_RELAXED);
        return 0;
    }
    k->size = size;
    return 1;
}

static void media_end(keep_media_t *k)
{
    if (k->file >= 0)
        (void)close(k->file);
    if (k->path)
        (void)g_unlink(k->path);
    if (k->window)
        (void)peos_munmap((uint64_t)(uintptr_t)k->window, MEDIA_WINDOW);
    (void)close(k->end);
    (void)__atomic_sub_fetch(&k->all->bytes, k->size, __ATOMIC_RELAXED);
    media_unref(k->all);
    g_free(k->path);
    g_free(k);
}

static gpointer media_serve(gpointer data)
{
    keep_media_t *k = data;
    for (;;) {
        // Until the process closes its end, or is gone itself: it may have
        // given us the other end too, and that one we would never see close.
        peos_wait_item_t w[2] = { { k->end, PEOS_WAIT_READ, 0 }, { (int32_t)k->all->gone[0], PEOS_WAIT_READ, 0 } };
        if (peos_wait(w, 2, PEOS_WAIT_FOREVER) <= 0 || w[1].revents)
            break;
        media_ask_t q;
        peos_channel_msg_t m;
        memset(&m, 0, sizeof(m));
        m.data = &q;
        m.len = sizeof(q);
        int64_t r = peos_channel_recv(k->end, &m, PEOS_CHANNEL_NONBLOCK);
        if (r == PEOS_CHANNEL_AGAIN)
            continue;
        if (r < 0)   // closed: the media is over
            break;
        for (uint32_t i = 0; i < m.nfds; i++)
            (void)peos_fclose((uint64_t)m.fds[i].fd);
        int64_t n = -1;
        if (m.len == sizeof(q) && q.len <= MEDIA_WINDOW && q.at <= MEDIA_MAX - MEDIA_WINDOW &&
            (!q.write || media_room(k, q.at + q.len)) && lseek(k->file, (off_t)q.at, SEEK_SET) >= 0)
            n = q.write ? write(k->file, k->window, q.len) : read(k->file, k->window, q.len);
        memset(&m, 0, sizeof(m));
        m.data = &n;
        m.len = sizeof(n);
        if (peos_channel_send(k->end, &m, PEOS_CHANNEL_NONBLOCK) != 0)   // (it asks one thing at a time)
            break;
    }
    media_end(k);
    return NULL;
}

// The file and its thread; the window's memory goes with the answer. end is
// the thread's from here, or closed.
static void media_start(child_t *c, int64_t end)
{
    static unsigned number;
    const char *folder = getenv("WPE_SHELL_MEDIA_DISK_CACHE_PATH");
    answer_t ans;
    memset(&ans, 0, sizeof(ans));
    keep_media_t *k = g_new0(keep_media_t, 1);
    k->end = (int)end;
    k->file = -1;
    k->all = c->media;
    int count = g_atomic_int_add(&c->media->refs, 1);   // one of them is the process's own
    int64_t shm = -1;
    if (folder && count <= MEDIA_FILES) {
        k->path = g_strdup_printf("%s/%u", folder, ++number);
        k->file = g_open(k->path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        shm = peos_shm_create_fd(MEDIA_WINDOW);
        uint64_t w = shm >= 0 ? peos_shm_view(shm, 0, 0, MEDIA_WINDOW, PEOS_PROT_READ | PEOS_PROT_WRITE, 0) : 0;
        k->window = w == (uint64_t)-1 ? NULL : (uint8_t *)(uintptr_t)w;
    }
    GThread *t = NULL;
    if (k->file >= 0 && k->window) {
        // Answered before the thread is there: it closes end when the process
        // does, and the number may be another process's channel by then.
        answer(end, &ans, shm, PEOS_FD_RD | PEOS_FD_WR | PEOS_FD_MAP);
        shm = -1;
        t = g_thread_try_new("media", media_serve, k, NULL);
    }
    if (t) {
        g_thread_unref(t);
        return;
    }
    if (shm >= 0)
        (void)close((int)shm);
    refused(c, "one more media file");
    media_end(k);
}

// ---- a process's requests

static void serve(child_t *c, const ask_t *q, const char *path, int64_t end)
{
    answer_t ans;
    memset(&ans, 0, sizeof(ans));
    ans.result = -1;
    int64_t fd = -1;
    uint32_t rights = PEOS_FD_RD | PEOS_FD_WAIT;
    int pages = c->role == PEOS_ROLE_PAGES;
    if (q->op == ASK_NET && pages && c->relays < RELAYS_MAX) {
        relay_t *r = g_new0(relay_t, 1);
        r->child = c;
        r->next = c->first;
        c->first = r;
        r->client = (int)end;
        r->svc = -1;
        c->relays++;
        r->client_src = g_unix_fd_add(r->client, G_IO_IN | G_IO_HUP, on_net_client, r);
        return;   // end is the relay's
    }
    if (q->op == ASK_MEDIA && pages) {
        media_start(c, end);
        return;
    }
    if (q->op == ASK_AUDIO && pages) {
        fd = peos_audio_open();
        rights = PEOS_FD_WR | PEOS_FD_WAIT;
    } else if (q->op == ASK_MIC && pages) {
        if (c->allowed & PEOS_BROKER_MICROPHONE)
            fd = peos_mic_open(q->a[0]);
        else
            refused(c, "the microphone, which the user did not allow");
    } else if (q->op == ASK_CAMERA && pages) {
        rights |= PEOS_FD_MAP;
        if (c->allowed & PEOS_BROKER_CAMERA)
            fd = peos_camera_open(q->a[0], q->a[1], q->a[2], q->a[3], q->a[4]);
        else
            refused(c, "the camera, which the user did not allow");
    } else if (q->op == ASK_STAT) {
        // what a file is: for a page of the user's own, and of the folders above
        // the data (SQLite follows the path of its files from the top)
        if (peos_webview_file_allowed(path, pages ? c->pid : 0) || (!pages && peos_webview_above_data(path)))
            ans.result = peos_stat_ex(path, strlen(path), &ans.st, q->a[0]);
        else
            ans.result = PEOS_FS_EACCES;
    } else if (!pages && (q->op == ASK_OPEN || q->op == ASK_LIST)) {
        if (!peos_webview_file_allowed(path, 0))
            refused(c, path);
        else if (q->op == ASK_OPEN)
            fd = open_fed(path);
        else {
            rights = PEOS_FD_RD | PEOS_FD_MAP;
            fd = list_shared(path, (uint64_t)q->a[0] | ((uint64_t)q->a[1] << 32), &ans.st.size);
        }
    } else {
        refused(c, "something that is not its own");
    }
    int device = q->op == ASK_MIC ? PEOS_BROKER_MICROPHONE : q->op == ASK_CAMERA ? PEOS_BROKER_CAMERA : 0;
    if (fd >= 0 && device && !hold_new(c, device, fd)) {
        (void)peos_fclose((uint64_t)fd);
        fd = -1;
    }
    if (fd >= 0) {
        keep(fd);
        ans.result = 0;
    } else if (q->op == ASK_CAMERA && fd < -1) {
        ans.result = fd;   // PEOS_CAMERA_ERR_*: busy, none
    }
    answer(end, &ans, fd, rights);
    (void)close((int)end);
    if (fd >= 0 && device)
        peos_webview_devices(c->pid);
}

static gboolean on_child(int fd, GIOCondition cond, gpointer data)
{
    (void)cond;
    child_t *c = data;
    for (int turn = 0; turn < ASKS_A_TURN; turn++) {
        uint8_t buf[PEOS_CHANNEL_MSG_MAX + 1];
        peos_channel_msg_t m;
        memset(&m, 0, sizeof(m));
        m.data = buf;
        m.len = PEOS_CHANNEL_MSG_MAX;
        int64_t r = peos_channel_recv(fd, &m, PEOS_CHANNEL_NONBLOCK);
        if (r == PEOS_CHANNEL_AGAIN)
            return G_SOURCE_CONTINUE;
        if (r < 0) {   // the process is gone
            g_ptr_array_remove(g_children, c);
            while (c->first)
                relay_end(c->first);
            while (c->holds)
                hold_end(c->holds);
            (void)close((int)c->media->gone[1]);
            media_unref(c->media);
            (void)close(fd);
            g_free(c);
            return G_SOURCE_REMOVE;
        }
        ask_t q;
        if (m.nfds != 1 || m.len < sizeof(q)) {
            for (uint32_t i = 0; i < m.nfds; i++)
                (void)peos_fclose((uint64_t)m.fds[i].fd);
            continue;
        }
        memcpy(&q, buf, sizeof(q));
        keep(m.fds[0].fd);
        if (q.path_len != m.len - sizeof(q) || memchr(buf + sizeof(q), 0, q.path_len)) {
            (void)close(m.fds[0].fd);
            continue;
        }
        buf[m.len] = 0;
        serve(c, &q, (const char *)buf + sizeof(q), m.fds[0].fd);
    }
    return G_SOURCE_CONTINUE;   // the rest at the next turn
}

// WebKit starts its processes with this (ProcessLauncherGLib.cpp): each gets
// its channel to webview, its own to WebKit, and nothing else that is open
// here: they got the app's channel too (the keys typed in every page, and
// webview's own voice), and the memory of the other pages.
GSubprocess *__real_g_subprocess_launcher_spawnv(GSubprocessLauncher *self, const gchar *const *argv, GError **error);
GSubprocess *__wrap_g_subprocess_launcher_spawnv(GSubprocessLauncher *self, const gchar *const *argv, GError **error)
{
    int role = g_str_has_suffix(argv[0], "/WPEWebProcess") ? PEOS_ROLE_PAGES
             : g_str_has_suffix(argv[0], "/WPENetworkProcess") ? PEOS_ROLE_NETWORK : -1;
    int64_t pair[2], gone[2];
    if (role < 0 || peos_channel_create(gone) != 0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s: not started", argv[0]);
        return NULL;
    }
    if (peos_channel_create(pair) != 0) {
        (void)close((int)gone[0]);
        (void)close((int)gone[1]);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s: not started", argv[0]);
        return NULL;
    }
    for (int fd = 3; fd < 1024; fd++)
        if (peos_fd_rights((uint64_t)fd) >= 0)
            keep(fd);
    // It cannot pass its end on: with us holding both, it would never be seen
    // to close when the process ends.
    (void)peos_fd_restrict((uint64_t)pair[1], PEOS_FD_RD | PEOS_FD_WR | PEOS_FD_WAIT);
    char number[16];
    g_snprintf(number, sizeof number, "%d", (int)pair[1]);
    g_subprocess_launcher_setenv(self, PEOS_BROKER_ENV, number, TRUE);
    g_subprocess_launcher_take_fd(self, (int)pair[1], (int)pair[1]);   // closed here with the launcher
    GSubprocess *p = __real_g_subprocess_launcher_spawnv(self, argv, error);
    const char *id = p ? g_subprocess_get_identifier(p) : NULL;
    if (!id) {
        (void)close((int)pair[0]);
        (void)close((int)gone[0]);
        (void)close((int)gone[1]);
        return p;
    }
    child_t *c = g_new0(child_t, 1);
    c->fd = (int)pair[0];
    c->pid = atoi(id);
    c->role = role;
    c->media = g_new0(media_all_t, 1);
    c->media->refs = 1;
    memcpy(c->media->gone, gone, sizeof(gone));
    if (!g_children)
        g_children = g_ptr_array_new();
    g_ptr_array_add(g_children, c);
    g_unix_fd_add(c->fd, G_IO_IN | G_IO_HUP, on_child, c);
    return p;
}
