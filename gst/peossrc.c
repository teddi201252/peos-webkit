// PeOS's microphone and cameras as GStreamer sources (docs/webkit-port-plan.md,
// phase 6, step 4): what getUserMedia captures in WebKit.
//
//   peosaudiosrc   the microphone (peos_mic_open: 48 kHz, 16-bit, stereo; a
//                  read waits for 10 ms of it). Needs "microphone".
//   peosvideosrc   a camera (peos_camera_open): its frames as they come, YUY2
//                  when it gives one up to 1280x720 (raw video), else MJPEG
//                  (image/jpeg, for jpegdec). Needs "camera".
//   peosdeviceprovider  lists them as devices ("Audio/Source", "Video/Source"):
//                  WebKit finds the capture devices with a GstDeviceMonitor.
//
// A plugin linked in (GST_PLUGIN_BUILD_STATIC): gst_plugin_peossrc_register.
#include <gst/audio/gstaudiosrc.h>
#include <gst/base/gstpushsrc.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <string.h>

#include <peos/camera.h>
#include <peos/mic.h>
#include <peos/peos.h>

#define PACKAGE "peos-webkit"
#define VERSION "1.0"

// ---- the microphone ----

typedef struct {
    GstAudioSrc parent;
    int64_t fd;
} PeosAudioSrc;

typedef struct {
    GstAudioSrcClass parent_class;
} PeosAudioSrcClass;

G_DEFINE_TYPE(PeosAudioSrc, peos_audio_src, GST_TYPE_AUDIO_SRC)

#define PEOS_MIC_CAPS "audio/x-raw, format=(string)S16LE, layout=(string)interleaved, rate=(int)48000, channels=(int)2"

static GstStaticPadTemplate audio_src_template =
    GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS(PEOS_MIC_CAPS));

static gboolean mic_open(GstAudioSrc *src)
{
    PeosAudioSrc *self = (PeosAudioSrc *)src;
    self->fd = peos_mic_open(PEOS_MIC_DEFAULT);
    if (self->fd < 0) {
        GST_ELEMENT_ERROR(src, RESOURCE, OPEN_READ, ("No microphone (or no \"microphone\" capability)"), (NULL));
        return FALSE;
    }
    return TRUE;
}

static gboolean mic_prepare(GstAudioSrc *src, GstAudioRingBufferSpec *spec)
{
    (void)src;
    spec->segsize = 48000 / 100 * GST_AUDIO_INFO_BPF(&spec->info);   // 10 ms, as the stream gives it
    spec->segtotal = 10;
    return TRUE;
}

static gboolean mic_unprepare(GstAudioSrc *src)
{
    (void)src;
    return TRUE;
}

static gboolean mic_close(GstAudioSrc *src)
{
    PeosAudioSrc *self = (PeosAudioSrc *)src;
    if (self->fd >= 0)
        (void)peos_fclose((uint64_t)self->fd);
    self->fd = -1;
    return TRUE;
}

static guint mic_read(GstAudioSrc *src, gpointer data, guint length, GstClockTime *timestamp)
{
    PeosAudioSrc *self = (PeosAudioSrc *)src;
    (void)timestamp;
    guint got = 0;
    while (got < length) {
        uint64_t n = peos_fread((uint64_t)self->fd, (uint8_t *)data + got, length - got);   // waits for 10 ms of sound
        if (n == (uint64_t)-1 || n == 0)
            return got ? got : (guint)-1;
        got += (guint)n;
    }
    return got;
}

static guint mic_delay(GstAudioSrc *src)
{
    (void)src;
    return 0;
}

static void mic_reset(GstAudioSrc *src)
{
    (void)src;
}

static void peos_audio_src_init(PeosAudioSrc *self)
{
    self->fd = -1;
}

static void peos_audio_src_class_init(PeosAudioSrcClass *klass)
{
    GstElementClass *element = GST_ELEMENT_CLASS(klass);
    GstAudioSrcClass *audio = GST_AUDIO_SRC_CLASS(klass);
    gst_element_class_set_static_metadata(element, "PeOS microphone", "Source/Audio", "Records with PeOS's microphone", "PeOS");
    gst_element_class_add_static_pad_template(element, &audio_src_template);
    audio->open = mic_open;
    audio->prepare = mic_prepare;
    audio->unprepare = mic_unprepare;
    audio->close = mic_close;
    audio->read = mic_read;
    audio->delay = mic_delay;
    audio->reset = mic_reset;
}

// ---- a camera ----

typedef struct {
    GstPushSrc parent;
    guint camera_id;            // 0: the first one listed
    int64_t fd;
    peos_camera_shm_t *shm;
    uint64_t shm_len;
    uint32_t fourcc, width, height, fps;
    volatile gint flushing;
} PeosVideoSrc;

typedef struct {
    GstPushSrcClass parent_class;
} PeosVideoSrcClass;

G_DEFINE_TYPE(PeosVideoSrc, peos_video_src, GST_TYPE_PUSH_SRC)

enum { PROP_0, PROP_CAMERA_ID };

static GstStaticPadTemplate video_src_template = GST_STATIC_PAD_TEMPLATE(
    "src", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS("video/x-raw, format=(string)YUY2, width=(int)[1, 4096], height=(int)[1, 4096], framerate=(fraction)[0/1, 120/1]; "
                    "image/jpeg, width=(int)[1, 4096], height=(int)[1, 4096], framerate=(fraction)[0/1, 120/1]"));

// The format to open: YUY2 up to 1280x720, the largest; else the MJPEG
// nearest 1280x720 from below. false: none it can give.
static gboolean camera_choose(const peos_camera_info_t *info, uint32_t *fourcc, uint32_t *w, uint32_t *h)
{
    const peos_camera_format_t *best = NULL;
    for (uint32_t pass = 0; pass < 2 && !best; pass++) {
        uint32_t want = pass == 0 ? PEOS_CAMERA_FOURCC_YUY2 : PEOS_CAMERA_FOURCC_MJPG;
        for (uint32_t i = 0; i < info->format_count && i < PEOS_CAMERA_FORMATS_MAX; i++) {
            const peos_camera_format_t *f = &info->formats[i];
            if (f->fourcc != want || f->width > 1280 || f->height > 720)
                continue;
            if (!best || (uint32_t)f->width * f->height > (uint32_t)best->width * best->height)
                best = f;
        }
    }
    if (!best)
        return FALSE;
    *fourcc = best->fourcc;
    *w = best->width;
    *h = best->height;
    return TRUE;
}

// The camera's info: id 0 the first one.
static gboolean camera_find(guint id, peos_camera_info_t *out)
{
    static peos_camera_info_t list[PEOS_CAMERA_MAX];
    int64_t n = peos_camera_list(list, PEOS_CAMERA_MAX);
    for (int64_t i = 0; i < n && i < (int64_t)PEOS_CAMERA_MAX; i++) {
        if (id == 0 || list[i].id == id) {
            *out = list[i];
            return TRUE;
        }
    }
    return FALSE;
}

static gboolean video_start(GstBaseSrc *base)
{
    PeosVideoSrc *self = (PeosVideoSrc *)base;
    static peos_camera_info_t info;
    if (!camera_find(self->camera_id, &info) || !camera_choose(&info, &self->fourcc, &self->width, &self->height)) {
        GST_ELEMENT_ERROR(base, RESOURCE, NOT_FOUND, ("No camera that gives YUY2 or MJPEG"), (NULL));
        return FALSE;
    }
    self->fps = 30;
    self->fd = peos_camera_open(info.id, self->fourcc, self->width, self->height, self->fps);
    if (self->fd < 0 || peos_camera_map_len(self->fd, &self->shm, &self->shm_len) < 0 || !self->shm) {
        if (self->fd >= 0)
            (void)peos_fclose((uint64_t)self->fd);
        self->fd = -1;
        GST_ELEMENT_ERROR(base, RESOURCE, OPEN_READ, ("The camera did not open (busy, or no \"camera\" capability)"), (NULL));
        return FALSE;
    }
    g_atomic_int_set(&self->flushing, 0);
    return TRUE;
}

static gboolean video_stop(GstBaseSrc *base)
{
    PeosVideoSrc *self = (PeosVideoSrc *)base;
    if (self->fd >= 0)
        (void)peos_fclose((uint64_t)self->fd);   // the camera stops
    if (self->shm)
        (void)peos_munmap((uint64_t)(uintptr_t)self->shm, self->shm_len);
    self->fd = -1;
    self->shm = NULL;
    return TRUE;
}

static GstCaps *video_get_caps(GstBaseSrc *base, GstCaps *filter)
{
    PeosVideoSrc *self = (PeosVideoSrc *)base;
    GstCaps *caps;
    if (self->fd < 0) {
        caps = gst_pad_get_pad_template_caps(GST_BASE_SRC_PAD(base));
    } else if (self->fourcc == PEOS_CAMERA_FOURCC_YUY2) {
        caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "YUY2", "width", G_TYPE_INT, (int)self->width,
                                   "height", G_TYPE_INT, (int)self->height, "framerate", GST_TYPE_FRACTION, (int)self->fps, 1, NULL);
    } else {
        caps = gst_caps_new_simple("image/jpeg", "width", G_TYPE_INT, (int)self->width, "height", G_TYPE_INT, (int)self->height,
                                   "framerate", GST_TYPE_FRACTION, (int)self->fps, 1, NULL);
    }
    if (filter) {
        GstCaps *both = gst_caps_intersect_full(filter, caps, GST_CAPS_INTERSECT_FIRST);
        gst_caps_unref(caps);
        caps = both;
    }
    return caps;
}

static gboolean video_unlock(GstBaseSrc *base)
{
    g_atomic_int_set(&((PeosVideoSrc *)base)->flushing, 1);
    return TRUE;
}

static gboolean video_unlock_stop(GstBaseSrc *base)
{
    g_atomic_int_set(&((PeosVideoSrc *)base)->flushing, 0);
    return TRUE;
}

static GstFlowReturn video_create(GstPushSrc *push, GstBuffer **out)
{
    PeosVideoSrc *self = (PeosVideoSrc *)push;
    for (;;) {
        if (g_atomic_int_get(&self->flushing))
            return GST_FLOW_FLUSHING;
        const uint8_t *data = NULL;
        uint32_t bytes = 0, seq = 0;
        int r = peos_camera_take(self->shm, &data, &bytes, &seq);
        if (r < 0)
            return GST_FLOW_EOS;   // unplugged, or it could not start
        if (r > 0 && bytes) {
            GstBuffer *buf = gst_buffer_new_allocate(NULL, bytes, NULL);
            gst_buffer_fill(buf, 0, data, bytes);
            *out = buf;
            return GST_FLOW_OK;
        }
        // a new frame or the end; a look at flushing at least every 50 ms
        peos_wait_item_t item = { (int32_t)self->fd, PEOS_WAIT_READ, 0 };
        (void)peos_wait(&item, 1, 50000000ull);
    }
}

static void video_set_property(GObject *object, guint id, const GValue *value, GParamSpec *spec)
{
    if (id == PROP_CAMERA_ID)
        ((PeosVideoSrc *)object)->camera_id = g_value_get_uint(value);
    else
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void video_get_property(GObject *object, guint id, GValue *value, GParamSpec *spec)
{
    if (id == PROP_CAMERA_ID)
        g_value_set_uint(value, ((PeosVideoSrc *)object)->camera_id);
    else
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void peos_video_src_init(PeosVideoSrc *self)
{
    self->fd = -1;
    gst_base_src_set_live(GST_BASE_SRC(self), TRUE);
    gst_base_src_set_format(GST_BASE_SRC(self), GST_FORMAT_TIME);
    gst_base_src_set_do_timestamp(GST_BASE_SRC(self), TRUE);
}

static void peos_video_src_class_init(PeosVideoSrcClass *klass)
{
    GObjectClass *object = G_OBJECT_CLASS(klass);
    GstElementClass *element = GST_ELEMENT_CLASS(klass);
    GstBaseSrcClass *base = GST_BASE_SRC_CLASS(klass);
    GstPushSrcClass *push = GST_PUSH_SRC_CLASS(klass);
    object->set_property = video_set_property;
    object->get_property = video_get_property;
    g_object_class_install_property(object, PROP_CAMERA_ID,
                                    g_param_spec_uint("camera-id", "Camera", "PeOS's camera id (0: the first)", 0, G_MAXUINT, 0,
                                                      G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
    gst_element_class_set_static_metadata(element, "PeOS camera", "Source/Video", "Captures with a PeOS camera", "PeOS");
    gst_element_class_add_static_pad_template(element, &video_src_template);
    base->start = video_start;
    base->stop = video_stop;
    base->get_caps = video_get_caps;
    base->unlock = video_unlock;
    base->unlock_stop = video_unlock_stop;
    push->create = video_create;
}

// ---- the devices ----

typedef struct {
    GstDevice parent;
    gboolean camera;
    guint camera_id;
} PeosDevice;

typedef struct {
    GstDeviceClass parent_class;
} PeosDeviceClass;

G_DEFINE_TYPE(PeosDevice, peos_device, GST_TYPE_DEVICE)

static GstElement *device_create_element(GstDevice *device, const gchar *name)
{
    PeosDevice *self = (PeosDevice *)device;
    if (!self->camera)
        return gst_element_factory_make("peosaudiosrc", name);
    GstElement *e = gst_element_factory_make("peosvideosrc", name);
    if (e)
        g_object_set(e, "camera-id", self->camera_id, NULL);
    return e;
}

static void peos_device_init(PeosDevice *self)
{
    (void)self;
}

static void peos_device_class_init(PeosDeviceClass *klass)
{
    GST_DEVICE_CLASS(klass)->create_element = device_create_element;
}

typedef struct {
    GstDeviceProvider parent;
} PeosDeviceProvider;

typedef struct {
    GstDeviceProviderClass parent_class;
} PeosDeviceProviderClass;

G_DEFINE_TYPE(PeosDeviceProvider, peos_device_provider, GST_TYPE_DEVICE_PROVIDER)

static GList *provider_probe(GstDeviceProvider *provider)
{
    (void)provider;
    GList *devices = NULL;
    peos_mic_info_t mic;
    if (peos_mic_info(&mic) >= 0 && mic.current) {
        GstCaps *caps = gst_caps_from_string(PEOS_MIC_CAPS);
        PeosDevice *d = g_object_new(peos_device_get_type(), "display-name", "PeOS microphone", "caps", caps,
                                     "device-class", "Audio/Source", NULL);
        gst_caps_unref(caps);
        devices = g_list_append(devices, d);
    }
    static peos_camera_info_t list[PEOS_CAMERA_MAX];
    int64_t n = peos_camera_list(list, PEOS_CAMERA_MAX);
    for (int64_t i = 0; i < n && i < (int64_t)PEOS_CAMERA_MAX; i++) {
        uint32_t fourcc, w, h;
        if (!camera_choose(&list[i], &fourcc, &w, &h))
            continue;
        GstCaps *caps = fourcc == PEOS_CAMERA_FOURCC_YUY2
                            ? gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "YUY2", "width", G_TYPE_INT, (int)w,
                                                  "height", G_TYPE_INT, (int)h, "framerate", GST_TYPE_FRACTION, 30, 1, NULL)
                            : gst_caps_new_simple("image/jpeg", "width", G_TYPE_INT, (int)w, "height", G_TYPE_INT, (int)h,
                                                  "framerate", GST_TYPE_FRACTION, 30, 1, NULL);
        PeosDevice *d = g_object_new(peos_device_get_type(), "display-name", list[i].name[0] ? list[i].name : "PeOS camera",
                                     "caps", caps, "device-class", "Video/Source", NULL);
        gst_caps_unref(caps);
        d->camera = TRUE;
        d->camera_id = list[i].id;
        devices = g_list_append(devices, d);
    }
    return devices;
}

static void peos_device_provider_init(PeosDeviceProvider *self)
{
    (void)self;
}

static void peos_device_provider_class_init(PeosDeviceProviderClass *klass)
{
    GstDeviceProviderClass *provider = GST_DEVICE_PROVIDER_CLASS(klass);
    provider->probe = provider_probe;
    gst_device_provider_class_set_static_metadata(provider, "PeOS devices", "Source/Audio/Video",
                                                  "PeOS's microphone and cameras", "PeOS");
}

static gboolean plugin_init(GstPlugin *plugin)
{
    return gst_element_register(plugin, "peosaudiosrc", GST_RANK_PRIMARY, peos_audio_src_get_type()) &&
           gst_element_register(plugin, "peosvideosrc", GST_RANK_PRIMARY, peos_video_src_get_type()) &&
           gst_device_provider_register(plugin, "peosdeviceprovider", GST_RANK_PRIMARY, peos_device_provider_get_type());
}

GST_PLUGIN_DEFINE(GST_VERSION_MAJOR, GST_VERSION_MINOR, peossrc, "PeOS's microphone and cameras", plugin_init, VERSION, "LGPL",
                  PACKAGE, "https://github.com/teddi201252/peos-webkit")
