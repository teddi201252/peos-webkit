// peosaudiosink: GStreamer's sound out on PeOS (docs/webkit-port-plan.md,
// phase 6). PeOS's playback stream (peos_audio_open) takes 48 kHz, 16-bit,
// stereo PCM and a write waits for room: a GstAudioSink, whose ring buffer
// thread writes the segments. What comes in another shape is made so by
// audioconvert and audioresample, which playbin and WebKit put before the
// sink. Its rank makes autoaudiosink choose it. With no sound card (or no
// "audio" capability) it plays nothing at the sound's own pace: the video
// goes on, silent. A plugin linked in (GST_PLUGIN_BUILD_STATIC):
// gst_plugin_peos_register.
#include <gst/audio/gstaudiosink.h>
#include <gst/gst.h>

#include <peos/peos.h>

#include "../webview/confine.h"   // the sound out comes from webview

#define PACKAGE "peos-webkit"
#define VERSION "1.0"

typedef struct {
    GstAudioSink parent;
    int64_t fd;         // PeOS's playback stream, from the first sound to the pause; -1: none
    gboolean refused;   // it did not open: silent, asked again every second (again)
    gint64 again, clock;
    GMutex lock;        // fd: the ring buffer's thread writes, a pause (sink_reset) lets it go
} PeosAudioSink;

typedef struct {
    GstAudioSinkClass parent_class;
} PeosAudioSinkClass;

G_DEFINE_TYPE(PeosAudioSink, peos_audio_sink, GST_TYPE_AUDIO_SINK)

static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE(
    "sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS("audio/x-raw, format=(string)S16LE, layout=(string)interleaved, rate=(int)48000, channels=(int)2"));

static gboolean sink_open(GstAudioSink *sink)
{
    // Not opened here: a page keeps tens of sounds ready (Discord's notices) and
    // PeOS mixes so many at once. sink_write opens it at the first sound.
    PeosAudioSink *self = (PeosAudioSink *)sink;
    self->fd = -1;
    self->refused = FALSE;
    return TRUE;
}

static void let_go(PeosAudioSink *self)
{
    g_mutex_lock(&self->lock);
    if (self->fd >= 0)
        (void)peos_fclose((uint64_t)self->fd);
    self->fd = -1;
    self->refused = FALSE;
    g_mutex_unlock(&self->lock);
}

static gboolean sink_prepare(GstAudioSink *sink, GstAudioRingBufferSpec *spec)
{
    (void)sink;
    // segments of 10 ms (1920 bytes), 20 of them: 200 ms in the ring
    spec->segsize = 48000 / 100 * GST_AUDIO_INFO_BPF(&spec->info);
    spec->segtotal = 20;
    return TRUE;
}

static gboolean sink_unprepare(GstAudioSink *sink)
{
    let_go((PeosAudioSink *)sink);
    return TRUE;
}

static gboolean sink_close(GstAudioSink *sink)
{
    let_go((PeosAudioSink *)sink);
    return TRUE;
}

static gint sink_write(GstAudioSink *sink, gpointer data, guint length)
{
    PeosAudioSink *self = (PeosAudioSink *)sink;
    g_mutex_lock(&self->lock);
    if (self->fd < 0) {
        gint64 now = g_get_monotonic_time();
        if (!self->refused || now >= self->again) {
            self->fd = peos_broker_audio_open();
            if (self->fd >= 0) {
                g_printerr("peosaudiosink: the sound out is open\n");   // a line in the log: a page's sound played
            } else {
                if (!self->refused) {
                    g_printerr("peosaudiosink: no sound card, or no room in the mixer: silent\n");
                    self->clock = now;
                }
                self->refused = TRUE;
                self->again = now + 1000000;   // asked again: a place may be free
            }
        }
    }
    if (self->fd < 0) {   // silent, in the time the sound takes (48 kHz, 4 bytes a frame), by the clock:
                          // Web Audio goes at this pace, and a call's voice with it
        gint64 now = g_get_monotonic_time();
        if (self->clock < now - 100000)
            self->clock = now;
        self->clock += (gint64)length * 1000000 / (48000 * 4);
        gint64 until = self->clock;
        g_mutex_unlock(&self->lock);
        if (until > now)
            g_usleep((gulong)(until - now));
        return (gint)length;
    }
    self->refused = FALSE;
    uint64_t done = peos_fwrite((uint64_t)self->fd, data, length);   // waits for room
    g_mutex_unlock(&self->lock);
    return done == (uint64_t)-1 ? -1 : (gint)done;
}

static guint sink_delay(GstAudioSink *sink)
{
    (void)sink;
    return 0;   // the stream does not say what it holds yet: the ring's own latency only
}

// A pause or a seek: what was given plays to its end (a segment or two), the
// place in the mixer is another sound's until the next one of ours.
static void sink_reset(GstAudioSink *sink)
{
    let_go((PeosAudioSink *)sink);
}

static void sink_finalize(GObject *object)
{
    g_mutex_clear(&((PeosAudioSink *)object)->lock);
    G_OBJECT_CLASS(peos_audio_sink_parent_class)->finalize(object);
}

static void peos_audio_sink_init(PeosAudioSink *self)
{
    self->fd = -1;
    g_mutex_init(&self->lock);
}

static void peos_audio_sink_class_init(PeosAudioSinkClass *klass)
{
    GstElementClass *element = GST_ELEMENT_CLASS(klass);
    GstAudioSinkClass *audio = GST_AUDIO_SINK_CLASS(klass);
    gst_element_class_set_static_metadata(element, "PeOS audio sink", "Sink/Audio",
                                          "Plays sound with PeOS's playback stream", "PeOS");
    gst_element_class_add_static_pad_template(element, &sink_template);
    G_OBJECT_CLASS(klass)->finalize = sink_finalize;
    audio->open = sink_open;
    audio->prepare = sink_prepare;
    audio->unprepare = sink_unprepare;
    audio->close = sink_close;
    audio->write = sink_write;
    audio->delay = sink_delay;
    audio->reset = sink_reset;
}

static gboolean plugin_init(GstPlugin *plugin)
{
    return gst_element_register(plugin, "peosaudiosink", GST_RANK_PRIMARY + 10, peos_audio_sink_get_type());
}

GST_PLUGIN_DEFINE(GST_VERSION_MAJOR, GST_VERSION_MINOR, peos, "PeOS's sound", plugin_init, VERSION, "LGPL",
                  PACKAGE, "https://github.com/teddi201252/peos-webkit")
