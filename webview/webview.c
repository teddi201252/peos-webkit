// webview: PeOS's web view, WebKit's side (peos/webview.h;
// docs/webkit-port-plan.md, phase 5). A native app (Pegasus) starts it with
// a channel (PEOS_WEBVIEW_FD) and shows its pages in its own window: here
// WebKit's UIProcess makes one web view a page, on PeOS's WPE display in
// its hosted mode (wpe_display_peos_new_hosted): the app's window events
// come over the channel and go to the display as SLUI's; each page's
// frames are copied into a shared memory of its own, whose descriptor and
// changed parts go to the app. argv[1]: the folder for the pages' data.
//
// The same program is WebKit's WebProcess and NetworkProcess (main.cpp):
// one copy of WebKit on the disk.
#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <glib-unix.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wpe/webkit.h>
#include <wpe/peos/wpe-peos.h>

#include <peos/peos.h>
#include <peos/tz.h>
#include <peos/webview.h>

#include "bounds.h"
#include "confine.h"

#define PAGES 64
#define FILES 8                // folders of the user's own pages, a page

int peos_page_pid(WebKitWebView *view);   // main.cpp

typedef struct {
    uint32_t id;               // the app's number; 0: free
    WebKitWebView *web_view;
    WPEView *view;
    int64_t surface_fd;
    uint8_t *surface;          // mapped read-write here, read-only in the app
    uint32_t w, h, stride;     // the page's size; the memory may be larger
    uint64_t surface_len;
    char *menu_image;          // the image of its last PEOS_WV_MENU (PEOS_WV_SAVE_IMAGE)
    uint32_t menu_n;           // which menu: a later one drops those still being asked
    int32_t held;              // PEOS_WV_CAPTURE_*: told to the app
    char *origin;              // of the page there now
    int allowed_pid;           // the process given the microphone or the camera, for origin
    char *files[FILES];        // what the network process may read for it (file_opened)
} page_t;

static int64_t g_fd = -1;
static WPEDisplay *g_display;
static WebKitNetworkSession *g_session;
static page_t g_pages[PAGES];
static GHashTable *g_asks;     // request number -> WebKitPermissionRequest
static int32_t g_next_ask = 1;

// ---- the channel ----

static void send_msg(uint32_t type, uint32_t view, int32_t a, int32_t b, int32_t c, int32_t d,
                     const char *text, int64_t attach_fd)
{
    uint8_t buf[PEOS_CHANNEL_MSG_MAX];
    peos_webview_msg_t m;
    memset(&m, 0, sizeof(m));
    m.type = type;
    m.view = view;
    m.v[0] = a;
    m.v[1] = b;
    m.v[2] = c;
    m.v[3] = d;
    size_t len = text ? strlen(text) : 0;
    if (len > PEOS_WV_TEXT_MAX)
        len = PEOS_WV_TEXT_MAX;
    m.text_len = (uint32_t)len;
    memcpy(buf, &m, sizeof(m));
    if (len)
        memcpy(buf + sizeof(m), text, len);
    peos_channel_msg_t cm;
    memset(&cm, 0, sizeof(cm));
    cm.data = buf;
    cm.len = (uint32_t)(sizeof(m) + len);
    if (attach_fd >= 0) {
        cm.nfds = 1;
        cm.fds[0].fd = (int32_t)attach_fd;
        cm.fds[0].rights = PEOS_FD_RD | PEOS_FD_MAP;
    }
    if (peos_channel_send(g_fd, &cm, 0) < 0)
        exit(0);   // the app is gone
}

static page_t *page_by_id(uint32_t id)
{
    for (int i = 0; i < PAGES; i++)
        if (g_pages[i].id == id && id)
            return &g_pages[i];
    return NULL;
}

static page_t *page_by_view(WPEView *view)
{
    for (int i = 0; i < PAGES; i++)
        if (g_pages[i].id && g_pages[i].view == view)
            return &g_pages[i];
    return NULL;
}

static page_t *page_by_web_view(WebKitWebView *web_view)
{
    for (int i = 0; i < PAGES; i++)
        if (g_pages[i].id && g_pages[i].web_view == web_view)
            return &g_pages[i];
    return NULL;
}

// The page's memory, at least w x h; a new one goes to the app.
static void surface_for(page_t *p, uint32_t w, uint32_t h)
{
    if (!w)
        w = 1;
    if (!h)
        h = 1;
    uint32_t stride = w * 4u;
    uint64_t len = (uint64_t)stride * h;
    if (p->surface && len <= p->surface_len && stride == p->stride) {
        p->w = w;
        p->h = h;
        return;
    }
    if (p->surface)
        (void)peos_munmap((uint64_t)(uintptr_t)p->surface, p->surface_len);
    if (p->surface_fd >= 0)
        (void)close((int)p->surface_fd);
    p->surface = NULL;
    p->surface_fd = peos_shm_create_fd(len);
    if (p->surface_fd < 0)
        return;
    (void)fcntl((int)p->surface_fd, F_SETFD, FD_CLOEXEC);   // a page is not for the other pages' processes
    uint64_t a = peos_shm_view(p->surface_fd, 0, 0, len, PEOS_PROT_READ | PEOS_PROT_WRITE, 0);
    if (a == (uint64_t)-1 || !a)
        return;
    p->surface = (uint8_t *)(uintptr_t)a;
    p->surface_len = len;
    p->w = w;
    p->h = h;
    p->stride = stride;
    memset(p->surface, 0xff, len);   // white until the page draws
    send_msg(PEOS_WV_SURFACE, p->id, (int32_t)w, (int32_t)h, (int32_t)stride, 0, NULL, p->surface_fd);
}

// ---- the display's host ----

static void on_frame(WPEView *view, const guint8 *pixels, guint stride, int width, int height,
                     const WPERectangle *rects, guint n_rects, gpointer data)
{
    (void)data;
    page_t *p = page_by_view(view);
    if (!p || !p->surface || !pixels)
        return;
    if (!wv_rows(stride, width, height))
        return;
    int mw = width < (int)p->w ? width : (int)p->w, mh = height < (int)p->h ? height : (int)p->h;
    WPERectangle whole = { 0, 0, mw, mh };
    if (!n_rects) {
        rects = &whole;
        n_rects = 1;
    }
    int bx0 = mw, by0 = mh, bx1 = 0, by1 = 0;
    for (guint i = 0; i < n_rects; i++) {
        int x0, y0, x1, y1;
        if (!wv_clip(rects[i].x, rects[i].y, rects[i].width, rects[i].height, mw, mh, &x0, &y0, &x1, &y1))
            continue;
        for (int y = y0; y < y1; y++)
            memcpy(p->surface + (size_t)y * p->stride + (size_t)x0 * 4u, pixels + (size_t)y * stride + (size_t)x0 * 4u,
                   (size_t)(x1 - x0) * 4u);
        if (x0 < bx0)
            bx0 = x0;
        if (y0 < by0)
            by0 = y0;
        if (x1 > bx1)
            bx1 = x1;
        if (y1 > by1)
            by1 = y1;
    }
    if (bx1 > bx0 && by1 > by0)
        send_msg(PEOS_WV_DAMAGE, p->id, bx0, by0, bx1 - bx0, by1 - by0, NULL, -1);
}

static void on_cursor(WPEView *view, const char *name, gpointer data)
{
    (void)data;
    page_t *p = page_by_view(view);
    if (!p)
        return;
    slui_cursor_t c = SLUI_CURSOR_ARROW;
    if (!g_strcmp0(name, "pointer"))
        c = SLUI_CURSOR_HAND;
    else if (!g_strcmp0(name, "text") || !g_strcmp0(name, "vertical-text"))
        c = SLUI_CURSOR_TEXT;
    else if (!g_strcmp0(name, "none"))
        c = SLUI_CURSOR_NONE;
    send_msg(PEOS_WV_CURSOR, p->id, (int32_t)c, 0, 0, 0, NULL, -1);
}

static void on_copy(const char *text, gsize length, gpointer data)
{
    (void)data;
    char *t = g_strndup(text, length);
    send_msg(PEOS_WV_COPY, 0, 0, 0, 0, 0, t, -1);
    g_free(t);
}

static void on_paste(gpointer data)
{
    (void)data;
    send_msg(PEOS_WV_PASTE, 0, 0, 0, 0, 0, NULL, -1);
}

// ---- a page's web view ----

static void send_state(page_t *p)
{
    int32_t flags = 0;
    if (webkit_web_view_is_loading(p->web_view))
        flags |= PEOS_WV_STATE_LOADING;
    if (webkit_web_view_can_go_back(p->web_view))
        flags |= PEOS_WV_STATE_CAN_BACK;
    if (webkit_web_view_can_go_forward(p->web_view))
        flags |= PEOS_WV_STATE_CAN_FORWARD;
    const char *uri = webkit_web_view_get_uri(p->web_view);
    if (uri && !strncmp(uri, "https:", 6) && webkit_web_view_get_tls_info(p->web_view, NULL, NULL))
        flags |= PEOS_WV_STATE_SECURE;
    int32_t progress = (int32_t)(webkit_web_view_get_estimated_load_progress(p->web_view) * 1000.0);
    send_msg(PEOS_WV_STATE, p->id, flags, progress, 0, 0, NULL, -1);
}

// What the page holds: the microphone, the camera, the screen. What its
// process says, and what it has open whatever it says (broker.c).
static void tell_capture(page_t *p)
{
    WebKitWebView *v = p->web_view;
    int open = p->allowed_pid && p->allowed_pid == peos_page_pid(v) ? peos_broker_holds(p->allowed_pid) : 0;
    int32_t held = (open & PEOS_BROKER_MICROPHONE ? PEOS_WV_CAPTURE_MICROPHONE : 0) |
                   (open & PEOS_BROKER_CAMERA ? PEOS_WV_CAPTURE_CAMERA : 0);
    if (webkit_web_view_get_microphone_capture_state(v) != WEBKIT_MEDIA_CAPTURE_STATE_NONE)
        held |= PEOS_WV_CAPTURE_MICROPHONE;
    if (webkit_web_view_get_camera_capture_state(v) != WEBKIT_MEDIA_CAPTURE_STATE_NONE)
        held |= PEOS_WV_CAPTURE_CAMERA;
    if (webkit_web_view_get_display_capture_state(v) != WEBKIT_MEDIA_CAPTURE_STATE_NONE)
        held |= PEOS_WV_CAPTURE_SCREEN;
    if (held == p->held)
        return;
    p->held = held;
    send_msg(PEOS_WV_CAPTURE, p->id, held, 0, 0, 0, NULL, -1);
}

static void on_capture(GObject *object, GParamSpec *spec, gpointer data)
{
    (void)spec;
    (void)data;
    page_t *p = page_by_web_view(WEBKIT_WEB_VIEW(object));
    if (p)
        tell_capture(p);
}

void peos_webview_devices(int pid)
{
    for (int i = 0; i < PAGES; i++)
        if (g_pages[i].id && g_pages[i].web_view && g_pages[i].allowed_pid == pid)
            tell_capture(&g_pages[i]);
}

// The page's microphone and camera, taken back.
static void take_back(page_t *p, int what)
{
    if (p->allowed_pid)
        peos_broker_take_back(p->allowed_pid, what);
}

static void on_notify(GObject *object, GParamSpec *spec, gpointer data)
{
    (void)data;
    page_t *p = page_by_web_view(WEBKIT_WEB_VIEW(object));
    if (!p)
        return;
    const char *name = g_param_spec_get_name(spec);
    if (!strcmp(name, "uri"))
        send_msg(PEOS_WV_URI, p->id, 0, 0, 0, 0, webkit_web_view_get_uri(p->web_view), -1);
    else if (!strcmp(name, "title"))
        send_msg(PEOS_WV_TITLE, p->id, 0, 0, 0, 0, webkit_web_view_get_title(p->web_view), -1);
    else
        send_state(p);
}

static gboolean on_load_failed(WebKitWebView *web_view, WebKitLoadEvent event, char *uri, GError *error, gpointer data)
{
    (void)event;
    (void)uri;
    (void)data;
    page_t *p = page_by_web_view(web_view);
    if (p && error && !g_error_matches(error, WEBKIT_NETWORK_ERROR, WEBKIT_NETWORK_ERROR_CANCELLED))
        send_msg(PEOS_WV_FAILED, p->id, 0, 0, 0, 0, error->message, -1);
    return FALSE;   // WebKit's own error page
}

// A link or a script opening a new page: the app makes it (a new tab).
static WebKitWebView *on_create(WebKitWebView *web_view, WebKitNavigationAction *action, gpointer data)
{
    (void)data;
    page_t *p = page_by_web_view(web_view);
    WebKitURIRequest *req = webkit_navigation_action_get_request(action);
    const char *to = req ? webkit_uri_request_get_uri(req) : NULL, *here = p ? p->origin : NULL;
    // A site does not open the user's files: the app would load them as if
    // the user had asked (WebKit stops it in the page's process, which is not
    // to be trusted with it).
    if (to && !g_ascii_strncasecmp(to, "file:", 5) && (!here || g_ascii_strncasecmp(here, "file:", 5)))
        return NULL;
    if (p && req)
        send_msg(PEOS_WV_OPEN, p->id, 0, 0, 0, 0, webkit_uri_request_get_uri(req), -1);
    return NULL;
}

// The page's origin ("https://host[:port]"), as the app keeps its choices.
// Only when a page is committed (page_t.origin has it from then on): while
// another one is being loaded the view's address is already that one's, and a
// site that sends its page to a slow address of another would ask, and be
// allowed, in the other's name.
static char *page_origin(WebKitWebView *web_view)
{
    const char *uri = webkit_web_view_get_uri(web_view);
    GUri *u = uri ? g_uri_parse(uri, G_URI_FLAGS_NONE, NULL) : NULL;
    if (!u)
        return g_strdup("");
    char *o = g_uri_get_port(u) > 0 ? g_strdup_printf("%s://%s:%d", g_uri_get_scheme(u), g_uri_get_host(u), g_uri_get_port(u))
                                    : g_strdup_printf("%s://%s", g_uri_get_scheme(u), g_uri_get_host(u));
    g_uri_unref(u);
    return o;
}

// Another site's page in the view: what the user allowed was the one before's.
static void on_load_changed(WebKitWebView *web_view, WebKitLoadEvent event, gpointer data)
{
    (void)data;
    page_t *p = page_by_web_view(web_view);
    if (!p || event != WEBKIT_LOAD_COMMITTED)
        return;
    char *origin = page_origin(web_view);
    if (g_strcmp0(origin, p->origin)) {
        take_back(p, PEOS_BROKER_MICROPHONE | PEOS_BROKER_CAMERA);
        p->allowed_pid = 0;
        tell_capture(p);
    }
    g_free(p->origin);
    p->origin = origin;
}

static gboolean on_permission(WebKitWebView *web_view, WebKitPermissionRequest *request, gpointer data)
{
    (void)data;
    page_t *p = page_by_web_view(web_view);
    int32_t kind = 0, both = 0;
    if (WEBKIT_IS_NOTIFICATION_PERMISSION_REQUEST(request))
        kind = PEOS_WV_ASK_NOTIFICATIONS;
    else if (WEBKIT_IS_GEOLOCATION_PERMISSION_REQUEST(request))
        kind = PEOS_WV_ASK_LOCATION;
    else if (WEBKIT_IS_USER_MEDIA_PERMISSION_REQUEST(request)) {
        WebKitUserMediaPermissionRequest *m = WEBKIT_USER_MEDIA_PERMISSION_REQUEST(request);
        kind = webkit_user_media_permission_is_for_display_device(m) ? PEOS_WV_ASK_SCREEN
             : webkit_user_media_permission_is_for_video_device(m) ? PEOS_WV_ASK_CAMERA : PEOS_WV_ASK_MICROPHONE;
        both = kind == PEOS_WV_ASK_CAMERA && webkit_user_media_permission_is_for_audio_device(m);
        int devices = kind == PEOS_WV_ASK_SCREEN ? 0 : kind == PEOS_WV_ASK_CAMERA ? PEOS_BROKER_CAMERA : PEOS_BROKER_MICROPHONE;
        if (both)
            devices |= PEOS_BROKER_MICROPHONE;
        g_object_set_data(G_OBJECT(request), "peos-devices", GINT_TO_POINTER(devices));
        g_object_set_data(G_OBJECT(request), "peos-pid", GINT_TO_POINTER(peos_page_pid(web_view)));
        g_object_set_data(G_OBJECT(request), "peos-page", GUINT_TO_POINTER(p ? p->id : 0));   // the answer names only the request
        g_object_set_data_full(G_OBJECT(request), "peos-origin", g_strdup(p ? p->origin : NULL), g_free);
    }
    if (!p || !kind) {
        webkit_permission_request_deny(request);
        return TRUE;
    }
    int32_t n = g_next_ask++;
    g_hash_table_insert(g_asks, GINT_TO_POINTER(n), g_object_ref(request));
    send_msg(PEOS_WV_ASK, p->id, n, kind, both, 0, p->origin, -1);
    return TRUE;
}

// The link under the pointer, for the app's status line.
static void on_target(WebKitWebView *web_view, WebKitHitTestResult *hit, guint modifiers, gpointer data)
{
    (void)modifiers;
    (void)data;
    page_t *p = page_by_web_view(web_view);
    if (!p)
        return;
    const char *link = webkit_hit_test_result_context_is_link(hit) ? webkit_hit_test_result_get_link_uri(hit) : NULL;
    send_msg(PEOS_WV_LINK, p->id, 0, 0, 0, 0, link ? link : "", -1);
}

// ---- a picture pasted (PEOS_WV_PASTE_IMAGE) ----

// Whether the page took it: its own script did (it kept the event), or the
// place is one WebKit puts pictures in. Asked before the paste, in a world of
// its own; answered after the page's listeners ran. No event within 3
// seconds (the paste went to a frame inside the page): nothing is said.
static const char k_paste_taken[] =
    "return new Promise(done => {"
    "  const on = e => {"
    "    clearTimeout(late);"
    "    const t = e.composedPath()[0], el = t instanceof Element ? t : t && t.parentElement;"
    "    const rich = !!el && el.isContentEditable && getComputedStyle(el).webkitUserModify !== 'read-write-plaintext-only';"
    "    setTimeout(() => done(e.defaultPrevented || rich ? 'taken' : 'text'), 0);"
    "  };"
    "  const late = setTimeout(() => { removeEventListener('paste', on, true); done(''); }, 3000);"
    "  addEventListener('paste', on, { capture: true, once: true });"
    "});";

static void on_paste_taken(GObject *object, GAsyncResult *result, gpointer data)
{
    (void)data;
    JSCValue *v = webkit_web_view_call_async_javascript_function_finish(WEBKIT_WEB_VIEW(object), result, NULL);
    if (!v)
        return;
    char *t = jsc_value_to_string(v);
    page_t *p = page_by_web_view(WEBKIT_WEB_VIEW(object));
    if (p && !g_strcmp0(t, "text"))
        send_msg(PEOS_WV_PASTE, p->id, 1, 0, 0, 0, NULL, -1);
    g_free(t);
    g_object_unref(v);
}

static void paste_image(page_t *p, int64_t fd, int32_t len)
{
    if (len <= 0)
        return;
    uint64_t at = peos_shm_view(fd, 0, 0, (uint64_t)len, PEOS_PROT_READ, 0);
    if (!at || at == (uint64_t)-1)
        return;
    GBytes *png = g_bytes_new((const void *)(uintptr_t)at, (gsize)len);
    (void)peos_munmap(at, (uint64_t)len);
    webkit_web_view_call_async_javascript_function(p->web_view, k_paste_taken, -1, NULL, "peos-paste", NULL, NULL,
                                                   on_paste_taken, NULL);
    wpe_display_peos_set_input_view(WPE_DISPLAY_PEOS(g_display), p->view);
    wpe_display_peos_paste_image(WPE_DISPLAY_PEOS(g_display), png);
    g_bytes_unref(png);
}

// ---- the right button's menu: the app's own (PEOS_WV_MENU) ----

// What a menu waits for from the page's process: the text chosen, or what a
// field's editor can do now.
#define MENU_LINK_MAX 2047   // a longer address (data:) is not told
#define MENU_TEXT_MAX 1000   // of the text chosen, enough to search it
typedef struct {
    uint32_t page, n;
    int32_t x, y, flags, waits;
    char *link, *text;
} menu_ask_t;

static void menu_part(menu_ask_t *a)
{
    if (--a->waits > 0)
        return;
    page_t *p = page_by_id(a->page);
    if (p && p->menu_n == a->n) {
        const char *image = p->menu_image && strlen(p->menu_image) <= MENU_LINK_MAX ? p->menu_image : "";
        char *all = g_strdup_printf("%s\n%s\n%s", a->link ? a->link : "", image, a->text ? a->text : "");
        send_msg(PEOS_WV_MENU, p->id, a->x, a->y, a->flags, 0, all, -1);
        g_free(all);
    }
    g_free(a->link);
    g_free(a->text);
    g_free(a);
}

static void on_menu_text(GObject *object, GAsyncResult *result, gpointer data)
{
    menu_ask_t *a = data;
    JSCValue *v = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(object), result, NULL);
    if (v) {
        char *t = jsc_value_to_string(v);
        char *ok = t ? g_utf8_make_valid(t, -1) : NULL;
        if (ok)
            a->text = g_utf8_substring(ok, 0, MIN(g_utf8_strlen(ok, -1), MENU_TEXT_MAX));
        g_free(ok);
        g_free(t);
        g_object_unref(v);
    }
    menu_part(a);
}

static void menu_can(GObject *object, GAsyncResult *result, menu_ask_t *a, int32_t flag)
{
    if (webkit_web_view_can_execute_editing_command_finish(WEBKIT_WEB_VIEW(object), result, NULL))
        a->flags |= flag;
    menu_part(a);
}
static void on_can_undo(GObject *o, GAsyncResult *r, gpointer a) { menu_can(o, r, a, PEOS_WV_MENU_CAN_UNDO); }
static void on_can_redo(GObject *o, GAsyncResult *r, gpointer a) { menu_can(o, r, a, PEOS_WV_MENU_CAN_REDO); }
static void on_can_cut(GObject *o, GAsyncResult *r, gpointer a) { menu_can(o, r, a, PEOS_WV_MENU_CAN_CUT); }
static void on_can_copy(GObject *o, GAsyncResult *r, gpointer a) { menu_can(o, r, a, PEOS_WV_MENU_CAN_COPY); }
static void on_can_paste(GObject *o, GAsyncResult *r, gpointer a) { menu_can(o, r, a, PEOS_WV_MENU_CAN_PASTE); }

// Whether the field may take a picture: rich text, or a textarea, whose
// page may listen for one (GitHub's); a line of text does not.
static const char k_menu_picture[] =
    "(() => { let e = document.activeElement;"
    " while (e && e.shadowRoot && e.shadowRoot.activeElement) e = e.shadowRoot.activeElement;"
    " return !!e && (e.isContentEditable || e.tagName === 'TEXTAREA'); })()";

static void on_menu_picture(GObject *object, GAsyncResult *result, gpointer data)
{
    menu_ask_t *a = data;
    JSCValue *v = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(object), result, NULL);
    if (v) {
        if (jsc_value_to_boolean(v))
            a->flags |= PEOS_WV_MENU_PASTE_IMAGE;
        g_object_unref(v);
    }
    menu_part(a);
}

// The page had its contextmenu event and did not keep it (WebKit tells only
// then). TRUE: WebKit shows no menu of its own.
static gboolean on_context_menu(WebKitWebView *web_view, WebKitContextMenu *menu, WebKitHitTestResult *hit, gpointer data)
{
    (void)data;
    page_t *p = page_by_web_view(web_view);
    if (!p)
        return TRUE;
    menu_ask_t *a = g_new0(menu_ask_t, 1);
    a->page = p->id;
    a->n = ++p->menu_n;
    gint x = 0, y = 0;
    if (webkit_context_menu_get_position(menu, &x, &y)) {
        a->x = x;
        a->y = y;
    }
    g_clear_pointer(&p->menu_image, g_free);
    if (webkit_hit_test_result_context_is_link(hit)) {
        const char *uri = webkit_hit_test_result_get_link_uri(hit);
        a->flags |= PEOS_WV_MENU_LINK;
        if (uri && strlen(uri) <= MENU_LINK_MAX)
            a->link = g_strdup(uri);
    }
    if (webkit_hit_test_result_context_is_image(hit)) {
        a->flags |= PEOS_WV_MENU_IMAGE;
        p->menu_image = g_strdup(webkit_hit_test_result_get_image_uri(hit));
    }
    a->waits = 1;
    if (webkit_hit_test_result_context_is_editable(hit)) {
        a->flags |= PEOS_WV_MENU_FIELD;
        a->waits += 6;
        webkit_web_view_evaluate_javascript(web_view, k_menu_picture, -1, "peos-menu", NULL, NULL, on_menu_picture, a);
        webkit_web_view_can_execute_editing_command(web_view, WEBKIT_EDITING_COMMAND_UNDO, NULL, on_can_undo, a);
        webkit_web_view_can_execute_editing_command(web_view, WEBKIT_EDITING_COMMAND_REDO, NULL, on_can_redo, a);
        webkit_web_view_can_execute_editing_command(web_view, WEBKIT_EDITING_COMMAND_CUT, NULL, on_can_cut, a);
        webkit_web_view_can_execute_editing_command(web_view, WEBKIT_EDITING_COMMAND_COPY, NULL, on_can_copy, a);
        webkit_web_view_can_execute_editing_command(web_view, WEBKIT_EDITING_COMMAND_PASTE, NULL, on_can_paste, a);
    } else if (webkit_hit_test_result_context_is_selection(hit)) {
        // in a world of its own: the page's scripts do not see it, nor change it
        a->flags |= PEOS_WV_MENU_SELECTION;
        a->waits++;
        webkit_web_view_evaluate_javascript(web_view, "String(getSelection())", -1, "peos-menu", NULL, NULL, on_menu_text, a);
    }
    menu_part(a);
    return TRUE;
}

// A site's notification (after the user allowed it): the app shows it.
static gboolean on_notification(WebKitWebView *web_view, WebKitNotification *n, gpointer data)
{
    (void)data;
    page_t *p = page_by_web_view(web_view);
    if (!p)
        return TRUE;
    char *text = g_strdup_printf("%s\n%s\n%s", p->origin ? p->origin : "", webkit_notification_get_title(n) ? webkit_notification_get_title(n) : "",
                                 webkit_notification_get_body(n) ? webkit_notification_get_body(n) : "");
    send_msg(PEOS_WV_NOTIFY, p->id, 0, 0, 0, 0, text, -1);
    g_free(text);
    return TRUE;
}

static void on_terminated(WebKitWebView *web_view, WebKitWebProcessTerminationReason reason, gpointer data)
{
    (void)data;
    page_t *p = page_by_web_view(web_view);
    if (p)
        send_msg(PEOS_WV_GONE, p->id, (int32_t)reason, 0, 0, 0, NULL, -1);
}

static void on_counted(WebKitFindController *find, guint matches, gpointer data)
{
    page_t *p = data;
    (void)find;
    send_msg(PEOS_WV_FOUND, p->id, (int32_t)matches, 0, 0, 0, NULL, -1);
}

static void on_not_found(WebKitFindController *find, gpointer data)
{
    page_t *p = data;
    (void)find;
    send_msg(PEOS_WV_FOUND, p->id, 0, 0, 0, 0, NULL, -1);
}

// ---- a page's loads, in the log (with its console: PEOS_WV_SET_CONSOLE) ----

// The resources that failed or answered with an error, and the media's
// pieces: what a site's player did, to study it.
static void on_resource_data(GObject *object, GAsyncResult *result, gpointer data)
{
    gsize len = 0;
    guchar *bytes = webkit_web_resource_get_data_finish(WEBKIT_WEB_RESOURCE(object), result, &len, NULL);
    fprintf(stderr, "webview: load %u %.160s: %zu bytes came\n", GPOINTER_TO_UINT(data), webkit_web_resource_get_uri(WEBKIT_WEB_RESOURCE(object)), (size_t)len);
    g_free(bytes);
}

static void on_resource_finished(WebKitWebResource *res, gpointer data)
{
    (void)data;
    WebKitURIResponse *r = webkit_web_resource_get_response(res);
    guint status = r ? webkit_uri_response_get_status_code(r) : 0;
    const char *uri = webkit_web_resource_get_uri(res);
    if (uri && strstr(uri, "videoplayback"))   // what came, not what the answer announced
        webkit_web_resource_get_data(res, NULL, on_resource_data, GUINT_TO_POINTER(status));
    else if (status >= 300)
        fprintf(stderr, "webview: load %u %.200s\n", status, uri ? uri : "");
}

static void on_resource_failed(WebKitWebResource *res, GError *error, gpointer data)
{
    (void)data;
    fprintf(stderr, "webview: load failed %.200s: %s\n", webkit_web_resource_get_uri(res), error ? error->message : "");
}

static void on_resource_started(WebKitWebView *web_view, WebKitWebResource *res, WebKitURIRequest *req, gpointer data)
{
    (void)web_view;
    (void)data;
    (void)req;
    g_signal_connect(res, "finished", G_CALLBACK(on_resource_finished), NULL);
    g_signal_connect(res, "failed", G_CALLBACK(on_resource_failed), NULL);
}

// ---- the user's own files, opened as pages (file:) ----

static char *g_data;           // the folder of the pages' data

// The user opened uri in this page: the network process, which has no files
// of the disk, may read it and what is beside it (the page's pictures, its
// style), while the page is there. A folder: what is in it. A file at the
// top of the disk: only it, or that would be the whole disk.
static void file_opened(page_t *p, const char *uri)
{
    char *bare = g_strndup(uri, strcspn(uri, "?#"));
    char *path = g_filename_from_uri(bare, NULL, NULL);
    g_free(bare);
    if (!path)
        return;
    if (!g_file_test(path, G_FILE_TEST_IS_DIR)) {
        char *folder = g_path_get_dirname(path);
        if (strcmp(folder, "/")) {
            g_free(path);
            path = folder;
        } else
            g_free(folder);
    }
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/')
        path[--len] = 0;
    for (int i = 0; i < FILES; i++)
        if (p->files[i] && !strcmp(p->files[i], path)) {
            g_free(path);
            return;
        }
    g_free(p->files[FILES - 1]);
    memmove(p->files + 1, p->files, (FILES - 1) * sizeof(p->files[0]));
    p->files[0] = path;
}

int peos_webview_above_data(const char *path)
{
    return wv_inside(g_data, path);
}

int peos_webview_file_allowed(const char *path, int pid)
{
    if (!wv_plain(path) || wv_inside(path, g_data))
        return 0;
    for (int i = 0; i < PAGES; i++)
        for (int k = 0; g_pages[i].id && k < FILES && (!pid || peos_page_pid(g_pages[i].web_view) == pid); k++)
            if (g_pages[i].files[k] && wv_inside(path, g_pages[i].files[k]))
                return 1;
    return 0;
}

// ---- downloads ----

// The network process writes a download in the pages' data (<data>/downloads),
// the only place it can write; when it is whole it is moved where it goes.
static char *g_incoming;

static void dl_send(WebKitDownload *dl, int32_t state)
{
    int32_t id = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(dl), "peos-id"));
    WebKitWebView *wvw = webkit_download_get_web_view(dl);
    page_t *p = wvw ? page_by_web_view(wvw) : NULL;
    guint64 got = webkit_download_get_received_data_length(dl);
    WebKitURIResponse *r = webkit_download_get_response(dl);
    guint64 all = r ? webkit_uri_response_get_content_length(r) : 0;
    send_msg(PEOS_WV_DOWNLOAD, p ? p->id : 0, id, state, (int32_t)(got / 1024u), (int32_t)(all / 1024u),
             g_object_get_data(G_OBJECT(dl), "peos-to"), -1);
}

static void on_dl_received(WebKitDownload *dl, guint64 len, gpointer data)
{
    (void)len;
    (void)data;
    static gint64 last;
    gint64 now = g_get_monotonic_time();
    if (now - last < 250000)   // four a second at most
        return;
    last = now;
    dl_send(dl, PEOS_WV_DL_PROGRESS);
}

// It does not come: what there is of it goes, and its name, if we made it.
static void dl_drop(WebKitDownload *dl)
{
    const char *part = g_object_get_data(G_OBJECT(dl), "peos-part"), *to = g_object_get_data(G_OBJECT(dl), "peos-to");
    if (part)
        (void)g_unlink(part);
    if (to && g_object_get_data(G_OBJECT(dl), "peos-held"))
        (void)g_unlink(to);
    dl_send(dl, PEOS_WV_DL_FAILED);
}

static void on_dl_moved(GObject *file, GAsyncResult *result, gpointer data)
{
    WebKitDownload *dl = data;
    GError *error = NULL;
    if (g_file_move_finish(G_FILE(file), result, &error))
        dl_send(dl, PEOS_WV_DL_DONE);
    else {
        fprintf(stderr, "webview: a download could not go to %s: %s\n", (const char *)g_object_get_data(G_OBJECT(dl), "peos-to"),
                error->message);
        g_error_free(error);
        dl_drop(dl);
    }
    g_object_unref(dl);
}

// WebKit says it after a failure too.
static void on_dl_finished(WebKitDownload *dl, gpointer data)
{
    (void)data;
    const char *part = g_object_get_data(G_OBJECT(dl), "peos-part"), *to = g_object_get_data(G_OBJECT(dl), "peos-to");
    if (g_object_get_data(G_OBJECT(dl), "peos-failed") || !part || !to)
        return;
    GFile *from = g_file_new_for_path(part), *dest = g_file_new_for_path(to);
    // a rename, or a copy to another disk, in a thread
    g_file_move_async(from, dest, G_FILE_COPY_OVERWRITE, G_PRIORITY_DEFAULT, NULL, NULL, NULL, on_dl_moved, g_object_ref(dl));
    g_object_unref(from);
    g_object_unref(dest);
}

static void on_dl_failed(WebKitDownload *dl, GError *error, gpointer data)
{
    (void)error;
    (void)data;
    g_object_set_data(G_OBJECT(dl), "peos-failed", GINT_TO_POINTER(1));
    dl_drop(dl);
}

// Where the download goes in the end (to). Its name is taken now, with an
// empty file, or another download of the same name would choose it too.
static void dl_to(WebKitDownload *dl, const char *to)
{
    int fd = g_open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd >= 0) {
        g_object_set_data(G_OBJECT(dl), "peos-held", GINT_TO_POINTER(1));
        (void)close(fd);
    }
    char *part = g_strdup_printf("%s/%d", g_incoming, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(dl), "peos-id")));
    g_object_set_data_full(G_OBJECT(dl), "peos-to", g_strdup(to), g_free);
    webkit_download_set_allow_overwrite(dl, TRUE);
    webkit_download_set_destination(dl, part);
    g_object_set_data_full(G_OBJECT(dl), "peos-part", part, g_free);
    dl_send(dl, PEOS_WV_DL_STARTED);
}

// The file: /downloads/<the name the site suggests>, not over another one.
// An image saved from the menu: the file the user chose, over it (the
// picker asked).
static gboolean on_dl_destination(WebKitDownload *dl, char *name, gpointer data)
{
    (void)data;
    const char *chosen = g_object_get_data(G_OBJECT(dl), "peos-path");
    if (chosen) {
        static const char *const kinds[][2] = {
            { "image/jpeg", ".jpg" }, { "image/png", ".png" }, { "image/gif", ".gif" }, { "image/webp", ".webp" },
            { "image/svg+xml", ".svg" }, { "image/avif", ".avif" }, { "image/bmp", ".bmp" }, { "image/x-icon", ".ico" },
            { "image/vnd.microsoft.icon", ".ico" },
        };
        WebKitURIResponse *r = webkit_download_get_response(dl);
        const char *mime = r ? webkit_uri_response_get_mime_type(r) : NULL, *ext = "";
        const char *base = strrchr(chosen, '/') ? strrchr(chosen, '/') + 1 : chosen;
        for (size_t i = 0; !strchr(base, '.') && i < G_N_ELEMENTS(kinds); i++)
            if (!g_ascii_strcasecmp(mime ? mime : "", kinds[i][0]))
                ext = kinds[i][1];
        char *path = g_strconcat(chosen, ext, NULL);
        for (int n = 2; ext[0] && g_file_test(path, G_FILE_TEST_EXISTS) && n < 1000; n++) {   // a name the picker did not ask about
            g_free(path);
            path = g_strdup_printf("%s (%d)%s", chosen, n, ext);
        }
        dl_to(dl, path);
        g_free(path);
        return TRUE;
    }
    char *base = g_path_get_basename(name && *name ? name : "download");
    g_mkdir_with_parents("/downloads", 0755);
    char *path = g_build_filename("/downloads", base, NULL);
    for (int n = 2; g_file_test(path, G_FILE_TEST_EXISTS) && n < 1000; n++) {
        g_free(path);
        char *dot = strrchr(base, '.');
        char *alt = dot && dot != base ? g_strdup_printf("%.*s (%d)%s", (int)(dot - base), base, n, dot)
                                       : g_strdup_printf("%s (%d)", base, n);
        path = g_build_filename("/downloads", alt, NULL);
        g_free(alt);
    }
    dl_to(dl, path);
    g_free(path);
    g_free(base);
    return TRUE;
}

static void on_download(WebKitNetworkSession *session, WebKitDownload *dl, gpointer data)
{
    (void)session;
    (void)data;
    static int32_t next = 1;
    g_object_set_data(G_OBJECT(dl), "peos-id", GINT_TO_POINTER(next++));
    g_signal_connect(dl, "decide-destination", G_CALLBACK(on_dl_destination), NULL);
    g_signal_connect(dl, "received-data", G_CALLBACK(on_dl_received), NULL);
    g_signal_connect(dl, "finished", G_CALLBACK(on_dl_finished), NULL);
    g_signal_connect(dl, "failed", G_CALLBACK(on_dl_failed), NULL);
}

// The image of the page's last menu into path.
static void save_image(page_t *p, const char *path)
{
    if (!p->menu_image || path[0] != '/')
        return;
    // on_download has it when it starts: its file is asked then
    WebKitDownload *dl = webkit_web_view_download_uri(p->web_view, p->menu_image);
    g_object_set_data_full(G_OBJECT(dl), "peos-path", g_strdup(path), g_free);
    g_object_unref(dl);   // WebKit's client keeps it until it ends
}

// ---- the app's messages ----

static void new_page(uint32_t id, uint32_t w, uint32_t h)
{
    if (!id || page_by_id(id))
        return;
    page_t *p = NULL;
    for (int i = 0; i < PAGES && !p; i++)
        if (!g_pages[i].id)
            p = &g_pages[i];
    if (!p)
        return;
    memset(p, 0, sizeof(*p));
    p->id = id;
    p->surface_fd = -1;
    p->web_view = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "display", g_display,
                                               "network-session", g_session, NULL));
    p->view = webkit_web_view_get_wpe_view(p->web_view);
    for (const char *const *n = (const char *const[]){ "uri", "title", "estimated-load-progress", "is-loading", NULL }; *n; n++) {
        char sig[64];
        snprintf(sig, sizeof sig, "notify::%s", *n);
        g_signal_connect(p->web_view, sig, G_CALLBACK(on_notify), NULL);
    }
    for (const char *const *n = (const char *const[]){ "microphone", "camera", "display", NULL }; *n; n++) {
        char sig[64];
        snprintf(sig, sizeof sig, "notify::%s-capture-state", *n);
        g_signal_connect(p->web_view, sig, G_CALLBACK(on_capture), NULL);
    }
    g_signal_connect(p->web_view, "load-changed", G_CALLBACK(on_load_changed), NULL);
    g_signal_connect(p->web_view, "load-failed", G_CALLBACK(on_load_failed), NULL);
    g_signal_connect(p->web_view, "create", G_CALLBACK(on_create), NULL);
    g_signal_connect(p->web_view, "permission-request", G_CALLBACK(on_permission), NULL);
    g_signal_connect(p->web_view, "web-process-terminated", G_CALLBACK(on_terminated), NULL);
    g_signal_connect(p->web_view, "mouse-target-changed", G_CALLBACK(on_target), NULL);
    g_signal_connect(p->web_view, "show-notification", G_CALLBACK(on_notification), NULL);
    g_signal_connect(p->web_view, "context-menu", G_CALLBACK(on_context_menu), NULL);
    WebKitFindController *find = webkit_web_view_get_find_controller(p->web_view);
    g_signal_connect(find, "counted-matches", G_CALLBACK(on_counted), p);
    g_signal_connect(find, "found-text", G_CALLBACK(on_counted), p);
    g_signal_connect(find, "failed-to-find-text", G_CALLBACK(on_not_found), p);
    surface_for(p, w, h);
    if (p->view)
        wpe_display_peos_resize_view(p->view, (int)p->w, (int)p->h);
}

static void close_page(page_t *p)
{
    take_back(p, PEOS_BROKER_MICROPHONE | PEOS_BROKER_CAMERA);
    if (p->view && g_display)
        wpe_display_peos_set_input_view(WPE_DISPLAY_PEOS(g_display), NULL);
    if (p->web_view) {
        webkit_web_view_try_close(p->web_view);
        g_object_unref(p->web_view);
    }
    if (p->surface)
        (void)peos_munmap((uint64_t)(uintptr_t)p->surface, p->surface_len);
    if (p->surface_fd >= 0)
        (void)close((int)p->surface_fd);
    g_free(p->menu_image);
    g_free(p->origin);
    for (int i = 0; i < FILES; i++)
        g_free(p->files[i]);
    memset(p, 0, sizeof(*p));
}

// ---- the sites' data ----

// What WebKit keeps for origin's site ("https://host[:port]"): its
// cookies, storage and cache, by the site's name (a domain).
static void on_fetched(GObject *object, GAsyncResult *result, gpointer data)
{
    WebKitWebsiteDataManager *manager = WEBKIT_WEBSITE_DATA_MANAGER(object);
    char *host = data;
    GList *all = webkit_website_data_manager_fetch_finish(manager, result, NULL), *gone = NULL;
    for (GList *l = all; l; l = l->next) {
        const char *name = webkit_website_data_get_name(l->data);
        size_t hl = strlen(host), nl = name ? strlen(name) : 0;
        if (nl && (!strcmp(host, name) || (hl > nl && host[hl - nl - 1] == '.' && !strcmp(host + hl - nl, name))))
            gone = g_list_prepend(gone, l->data);
    }
    if (gone)
        webkit_website_data_manager_remove(manager, WEBKIT_WEBSITE_DATA_ALL, gone, NULL, NULL, NULL);
    g_list_free(gone);
    g_list_free_full(all, (GDestroyNotify)webkit_website_data_unref);
    g_free(host);
}

static void forget(const char *origin)
{
    WebKitWebsiteDataManager *manager = webkit_network_session_get_website_data_manager(g_session);
    if (!origin[0]) {
        webkit_website_data_manager_clear(manager, WEBKIT_WEBSITE_DATA_ALL, 0, NULL, NULL, NULL);
        return;
    }
    GUri *u = g_uri_parse(origin, G_URI_FLAGS_NONE, NULL);
    if (!u)
        return;
    char *host = g_strdup(g_uri_get_host(u));
    g_uri_unref(u);
    if (host)
        webkit_website_data_manager_fetch(manager, WEBKIT_WEBSITE_DATA_ALL, NULL, on_fetched, host);
}

static void handle(const peos_webview_msg_t *m, const char *text)
{
    page_t *p = page_by_id(m->view);
    switch (m->type) {
    case PEOS_WV_HELLO:
        send_msg(PEOS_WV_READY, 0, (int32_t)PEOS_WEBVIEW_ABI, 0, 0, 0, NULL, -1);
        break;
    case PEOS_WV_NEW:
        new_page(m->view, (uint32_t)m->v[0], (uint32_t)m->v[1]);
        break;
    case PEOS_WV_CLOSE:
        if (p)
            close_page(p);
        break;
    case PEOS_WV_INPUT:
        if (p)
            wpe_display_peos_set_input_view(WPE_DISPLAY_PEOS(g_display), p->view);
        break;
    case PEOS_WV_RESIZE:
        if (p && m->v[0] > 0 && m->v[1] > 0) {
            surface_for(p, (uint32_t)m->v[0], (uint32_t)m->v[1]);
            wpe_display_peos_resize_view(p->view, (int)p->w, (int)p->h);
        }
        break;
    case PEOS_WV_LOAD:
        if (p && text[0]) {
            if (!g_ascii_strncasecmp(text, "file:", 5))
                file_opened(p, text);
            webkit_web_view_load_uri(p->web_view, text);
        }
        break;
    case PEOS_WV_NAV:
        if (!p)
            break;
        switch (m->v[0]) {
        case PEOS_WV_NAV_BACK:
            webkit_web_view_go_back(p->web_view);
            break;
        case PEOS_WV_NAV_FORWARD:
            webkit_web_view_go_forward(p->web_view);
            break;
        case PEOS_WV_NAV_RELOAD:
            webkit_web_view_reload(p->web_view);
            break;
        case PEOS_WV_NAV_STOP:
            webkit_web_view_stop_loading(p->web_view);
            break;
        default:
            break;
        }
        break;
    case PEOS_WV_EVENT: {
        if (m->v[0] == SLUI_EVENT_SCREEN) {
            // the screen's size (SLUI SDK 1.0.39): the display's, no page's,
            // and no page takes the input for it
            slui_event_t ev;
            memset(&ev, 0, sizeof(ev));
            ev.type = SLUI_EVENT_SCREEN;
            ev.value = (uint32_t)m->v[2];
            ev.value2 = (uint32_t)m->v[3];
            wpe_display_peos_handle_event(WPE_DISPLAY_PEOS(g_display), &ev);
            break;
        }
        if (!p)
            break;
        slui_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = (slui_event_type_t)m->v[0];
        ev.id = (uint32_t)m->v[1];
        ev.value = (uint32_t)m->v[2];
        ev.value2 = (uint32_t)m->v[3];
        ev.keycode = (uint16_t)((uint32_t)m->v[4] & 0xffffu);
        ev.mods = (uint16_t)((uint32_t)m->v[4] >> 16);
        ev.wheel = m->v[5];
        ev.text = text;
        ev.text_len = m->text_len;
        wpe_display_peos_set_input_view(WPE_DISPLAY_PEOS(g_display), p->view);
        wpe_display_peos_handle_event(WPE_DISPLAY_PEOS(g_display), &ev);
        break;
    }
    case PEOS_WV_FIND: {
        if (!p)
            break;
        WebKitFindController *find = webkit_web_view_get_find_controller(p->web_view);
        if (m->v[0] & PEOS_WV_FIND_CLOSE)
            webkit_find_controller_search_finish(find);
        else if ((m->v[0] & PEOS_WV_FIND_NEXT) && text[0] && !g_strcmp0(webkit_find_controller_get_search_text(find), text))
            webkit_find_controller_search_next(find);
        else if ((m->v[0] & PEOS_WV_FIND_PREVIOUS) && text[0] && !g_strcmp0(webkit_find_controller_get_search_text(find), text))
            webkit_find_controller_search_previous(find);
        else if (text[0]) {
            guint32 opts = WEBKIT_FIND_OPTIONS_WRAP_AROUND;
            if (!(m->v[0] & PEOS_WV_FIND_CASE))
                opts |= WEBKIT_FIND_OPTIONS_CASE_INSENSITIVE;
            // the matches come with found-text (a count apart would take
            // their marks away: WebKit's count unmarks)
            webkit_find_controller_search(find, text, opts, 1000);
        } else
            webkit_find_controller_search_finish(find);
        break;
    }
    case PEOS_WV_ZOOM:
        if (p && m->v[0] > 0)
            webkit_web_view_set_zoom_level(p->web_view, m->v[0] / 100.0);
        break;
    case PEOS_WV_PDF:
        // WPE has no printing yet: phase 5, step 4
        if (p)
            send_msg(PEOS_WV_PDF_DONE, p->id, 0, 0, 0, 0, NULL, -1);
        break;
    case PEOS_WV_PERMISSION: {
        WebKitPermissionRequest *req = g_hash_table_lookup(g_asks, GINT_TO_POINTER(m->v[0]));
        if (req) {
            if (m->v[1] && m->v[2] && WEBKIT_IS_USER_MEDIA_PERMISSION_REQUEST(req)) {
                // the pictures' memory, for peosscreensrc in the page's process
                char id[32];
                snprintf(id, sizeof id, "peos-screen:%u", (unsigned)m->v[2]);
                webkit_user_media_permission_request_allow_screen(WEBKIT_USER_MEDIA_PERMISSION_REQUEST(req), id, text);
            } else if (m->v[1]) {
                // the process that asked opens them (broker.c), if the page is still in it
                int devices = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(req), "peos-devices"));
                int pid = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(req), "peos-pid"));
                page_t *asked = page_by_id(GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(req), "peos-page")));
                // (and still shows the site the user answered about)
                const char *origin = g_object_get_data(G_OBJECT(req), "peos-origin");
                if (asked && devices && pid && pid == peos_page_pid(asked->web_view) && !g_strcmp0(origin, asked->origin)) {
                    peos_broker_allow(pid, devices);
                    asked->allowed_pid = pid;
                }
                webkit_permission_request_allow(req);
            } else
                webkit_permission_request_deny(req);
            g_hash_table_remove(g_asks, GINT_TO_POINTER(m->v[0]));
        }
        break;
    }
    case PEOS_WV_STOP_CAPTURE:
        if (p && (m->v[0] & PEOS_WV_CAPTURE_SCREEN))
            webkit_web_view_set_display_capture_state(p->web_view, WEBKIT_MEDIA_CAPTURE_STATE_NONE);
        if (p && (m->v[0] & PEOS_WV_CAPTURE_CAMERA))
            webkit_web_view_set_camera_capture_state(p->web_view, WEBKIT_MEDIA_CAPTURE_STATE_NONE);
        if (p && (m->v[0] & PEOS_WV_CAPTURE_MICROPHONE))
            webkit_web_view_set_microphone_capture_state(p->web_view, WEBKIT_MEDIA_CAPTURE_STATE_NONE);
        // asked above to stop; and stopped, whatever its process does
        if (p)
            take_back(p, (m->v[0] & PEOS_WV_CAPTURE_CAMERA ? PEOS_BROKER_CAMERA : 0) |
                         (m->v[0] & PEOS_WV_CAPTURE_MICROPHONE ? PEOS_BROKER_MICROPHONE : 0));
        break;
    case PEOS_WV_FORGET:
        forget(text);
        break;
    case PEOS_WV_EDIT:
        if (p && m->v[0] == PEOS_WV_EDIT_DELETE)
            webkit_web_view_execute_editing_command(p->web_view, "Delete");
        else if (p && m->v[0] == PEOS_WV_EDIT_SELECT_ALL)
            webkit_web_view_execute_editing_command(p->web_view, WEBKIT_EDITING_COMMAND_SELECT_ALL);
        break;
    case PEOS_WV_SAVE_IMAGE:
        if (p)
            save_image(p, text);
        break;
    case PEOS_WV_SET:
        if (p && m->v[0] == PEOS_WV_SET_CONSOLE) {
            webkit_settings_set_enable_write_console_messages_to_stdout(webkit_web_view_get_settings(p->web_view), text[0] == '1');
            if (text[0] == '1') {
                // and its loads that failed (on_resource_started)
                g_signal_connect(p->web_view, "resource-load-started", G_CALLBACK(on_resource_started), NULL);
                // A probe for the surveys (make webkit-site WKSITE_FILES): a
                // script run in every frame of the page, when the image has one.
                gchar *probe = NULL;
                if (g_file_get_contents("/system/webkit/probe.js", &probe, NULL, NULL)) {
                    WebKitUserScript *us = webkit_user_script_new(probe, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
                                                                  WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
                    webkit_user_content_manager_add_script(webkit_web_view_get_user_content_manager(p->web_view), us);
                    webkit_user_script_unref(us);
                    g_free(probe);
                    fprintf(stderr, "webview: probe.js in every frame\n");
                }
            }
        }
        else if (p && m->v[0] == PEOS_WV_SET_USER_AGENT)
            webkit_settings_set_user_agent(webkit_web_view_get_settings(p->web_view), text[0] ? text : NULL);
        break;
    default:
        break;
    }
}

static gboolean on_channel(int fd, GIOCondition cond, gpointer data)
{
    (void)fd;
    (void)cond;
    (void)data;
    for (;;) {
        static uint8_t buf[PEOS_CHANNEL_MSG_MAX + 1];
        peos_channel_msg_t cm;
        memset(&cm, 0, sizeof(cm));
        cm.data = buf;
        cm.len = PEOS_CHANNEL_MSG_MAX;
        int64_t r = peos_channel_recv(g_fd, &cm, PEOS_CHANNEL_NONBLOCK);
        if (r == PEOS_CHANNEL_AGAIN)
            return G_SOURCE_CONTINUE;
        if (r < 0)
            exit(0);   // the app closed the channel: the pages end with it
        peos_webview_msg_t m;
        memset(&m, 0, sizeof(m));
        if (cm.len >= sizeof(m))
            memcpy(&m, buf, sizeof(m));
        if (m.type == PEOS_WV_PASTE_IMAGE && cm.nfds && page_by_id(m.view))
            paste_image(page_by_id(m.view), cm.fds[0].fd, m.v[0]);
        for (uint32_t i = 0; i < cm.nfds; i++)
            (void)peos_fclose((uint64_t)cm.fds[i].fd);
        if (cm.len < sizeof(m))
            continue;
        uint32_t tl = m.text_len;
        if (tl > cm.len - sizeof(m))
            tl = cm.len - (uint32_t)sizeof(m);
        char text[PEOS_CHANNEL_MSG_MAX];
        memcpy(text, buf + sizeof(m), tl);
        text[tl] = '\0';
        m.text_len = tl;
        handle(&m, text);
    }
}

// The time zone the user chose in Settings ("timezone=" in Starlight's
// settings.cfg; none: PeOS's default, as libpeos's localtime), as TZ for
// WebKit: JavaScript's dates and Intl ask ICU, which reads TZ, not PeOS's
// setting; the pages' processes inherit it. A page saw UTC before
// (docs/webkit-port-plan.md, question 7). Read once: a change in Settings
// is seen by the next web view.
static void set_time_zone(void)
{
    if (getenv("TZ"))
        return;
    gchar *cfg = NULL;
    const char *zone = PEOS_TZ_DEFAULT;
    gchar *found = NULL;
    if (g_file_get_contents("/starlight/config/settings.cfg", &cfg, NULL, NULL)) {
        for (char *line = cfg; line && *line;) {
            char *next = strchr(line, '\n');
            if (next)
                *next++ = '\0';
            if (!strncmp(line, "timezone=", 9)) {
                found = g_strstrip(g_strdup(line + 9));
                break;
            }
            line = next;
        }
    }
    // a name PeOS knows (peos_tz_find gives 0, UTC, for any other)
    if (found && (peos_tz_find(found) || !strcmp(found, peos_tz_list[0].name)))
        zone = found;
    g_setenv("TZ", zone, TRUE);
    g_free(found);
    g_free(cfg);
}

// The test images' environment (make webkit-site WKSITE_FILES=<file>:
// system/webkit/test.env): its NAME=value lines before WebKit starts, which
// its processes inherit, such as JSC's options (JSC_useJIT=false: the
// interpreter alone, docs/webkit-port-plan.md question 7). No image of the
// system has the file.
static void set_test_environment(void)
{
    gchar *env = NULL;
    if (!g_file_get_contents("/system/webkit/test.env", &env, NULL, NULL))
        return;
    for (char *line = env; line && *line;) {
        char *next = strchr(line, '\n');
        if (next)
            *next++ = '\0';
        g_strstrip(line);
        char *eq = strchr(line, '=');
        if (line[0] != '#' && eq && eq != line) {
            *eq = '\0';
            g_setenv(line, eq + 1, TRUE);
            fprintf(stderr, "webview: test environment %s=%s\n", line, eq + 1);
        }
        line = next;
    }
    g_free(env);
}

// What an end in the middle left in folder: the downloads that were coming,
// and the media being played.
static void remove_left(const char *folder)
{
    GDir *dir = g_dir_open(folder, 0, NULL);
    if (!dir)
        return;
    GPtrArray *old = g_ptr_array_new_with_free_func(g_free);
    for (const char *name; (name = g_dir_read_name(dir));)
        g_ptr_array_add(old, g_build_filename(folder, name, NULL));
    g_dir_close(dir);
    for (guint i = 0; i < old->len; i++)
        (void)g_unlink(old->pdata[i]);
    if (old->len)
        fprintf(stderr, "webview: %u files left in %s removed\n", old->len, folder);
    g_ptr_array_free(old, TRUE);
}

int webview_main(int argc, char **argv)
{
    const char *fd_text = getenv(PEOS_WEBVIEW_FD_ENV);
    if (!fd_text) {
        fprintf(stderr, "webview: started by an app (peos_webview_open), with %s\n", PEOS_WEBVIEW_FD_ENV);
        return 2;
    }
    g_fd = strtol(fd_text, NULL, 10);
    // the app's channel: a page's process with it would hear the keys typed
    // in the other pages, and speak to the app as webview
    (void)fcntl((int)g_fd, F_SETFD, FD_CLOEXEC);
    const char *data = argc > 1 && argv[1][0] ? argv[1] : "/tmp/webview";
    g_data = g_strdup(data);
    peos_confine_view(data);
    // where the pages' processes find the fonts and the file types (the
    // engine's own, beside it), and where WebKit keeps its own things:
    // before WebKit starts them, as they inherit them
    g_setenv("FONTCONFIG_FILE", "/system/webkit/fonts.conf", FALSE);
    g_setenv("XDG_DATA_DIRS", "/system/webkit", FALSE);
    char *cache = g_build_filename(data, "cache", NULL), *conf = g_build_filename(data, "config", NULL);
    g_setenv("XDG_CACHE_HOME", cache, TRUE);
    g_setenv("XDG_CONFIG_HOME", conf, TRUE);
    g_setenv("XDG_DATA_HOME", data, TRUE);
    // the pages' processes' output: the app's errors, as webview's (the
    // pages' console with PEOS_WV_SET_CONSOLE)
    g_setenv("PEOS_WEBKIT_STDOUT", "1", TRUE);
    set_time_zone();
    set_test_environment();
    // where webview keeps the media being played, for the pages' processes
    // (broker.c; WebKit's default is /var/tmp)
    char *media = g_build_filename(cache, "media", NULL);
    g_mkdir_with_parents(media, 0700);
    remove_left(media);
    g_setenv("WPE_SHELL_MEDIA_DISK_CACHE_PATH", media, TRUE);
    g_free(media);
    g_incoming = g_build_filename(data, "downloads", NULL);
    g_mkdir_with_parents(g_incoming, 0700);
    remove_left(g_incoming);

    // Fontconfig looks for its folder in every page's process, which cannot
    // make it; none, and it complains in the log each time
    char *fonts = g_build_filename(cache, "fontconfig", NULL);
    g_mkdir_with_parents(fonts, 0700);
    g_free(fonts);

    static const WPEDisplayPeOSHost host = { on_frame, on_cursor, on_copy, on_paste };
    g_display = wpe_display_peos_new_hosted(&host, NULL);
    GError *error = NULL;
    if (!wpe_display_connect(g_display, &error)) {
        fprintf(stderr, "webview: %s\n", error ? error->message : "no display");
        return 1;
    }
    char *site_data = g_build_filename(data, "data", NULL);
    g_session = webkit_network_session_new(site_data, cache);
    // WebKit keeps the cookies in memory unless told a file: without it every
    // login kept in one was gone when the browser closed
    char *cookies = g_build_filename(site_data, "cookies.sqlite", NULL);
    webkit_cookie_manager_set_persistent_storage(webkit_network_session_get_cookie_manager(g_session), cookies,
                                                 WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
    g_free(cookies);
    g_free(site_data);
    g_free(cache);
    g_free(conf);
    g_signal_connect(g_session, "download-started", G_CALLBACK(on_download), NULL);
    g_asks = g_hash_table_new_full(NULL, NULL, NULL, g_object_unref);

    g_unix_fd_add((int)g_fd, G_IO_IN | G_IO_HUP, on_channel, NULL);
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    g_main_loop_run(loop);
    return 0;
}
