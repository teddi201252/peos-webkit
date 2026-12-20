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

#define PACKAGE "peos-webkit"
#define VERSION "1.0"

typedef struct {
    GstAudioSink parent;
    int64_t fd;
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
    PeosAudioSink *self = (PeosAudioSink *)sink;
    self->fd = peos_audio_open();
    if (self->fd < 0) {
        g_printerr("peosaudiosink: no sound card: silent\n");
        return TRUE;
    }
    g_printerr("peosaudiosink: the sound out is open\n");   // a line in the log: a page's sound played
    return TRUE;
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
    (void)sink;
    return TRUE;
}

static gboolean sink_close(GstAudioSink *sink)
{
    PeosAudioSink *self = (PeosAudioSink *)sink;
    if (self->fd >= 0)
        (void)peos_fclose((uint64_t)self->fd);
    self->fd = -1;
    return TRUE;
}

static gint sink_write(GstAudioSink *sink, gpointer data, guint length)
{
    PeosAudioSink *self = (PeosAudioSink *)sink;
    (void)data;
    if (self->fd < 0) {   // no card: the time the sound would take (48 kHz, 4 bytes a frame)
        g_usleep((gulong)((guint64)length * 1000000u / (48000u * 4u)));
        return (gint)length;
    }
    uint64_t done = peos_fwrite((uint64_t)self->fd, data, length);   // waits for room
    return done == (uint64_t)-1 ? -1 : (gint)done;
}

static guint sink_delay(GstAudioSink *sink)
{
    (void)sink;
    return 0;   // the stream does not say what it holds yet: the ring's own latency only
}

static void sink_reset(GstAudioSink *sink)
{
    (void)sink;
}

static void peos_audio_sink_init(PeosAudioSink *self)
{
    self->fd = -1;
}

static void peos_audio_sink_class_init(PeosAudioSinkClass *klass)
{
    GstElementClass *element = GST_ELEMENT_CLASS(klass);
    GstAudioSinkClass *audio = GST_AUDIO_SINK_CLASS(klass);
    gst_element_class_set_static_metadata(element, "PeOS audio sink", "Sink/Audio",
                                          "Plays sound with PeOS's playback stream", "PeOS");
    gst_element_class_add_static_pad_template(element, &sink_template);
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
