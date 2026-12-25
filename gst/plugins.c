// GStreamer's plugins linked into WebKit's WebProcess (docs/webkit-port-plan.md,
// phase 6). PeOS has no dlopen, so GStreamer is built without its registry
// and the plugins are static libraries: each is registered here, before
// WebKit asks for an element (gst_init is the same call WebKit makes; the
// second is a no-op). The list is the media of the web: containers, VP8
// and VP9, Opus, parsers, conversion, playbin and decodebin3, appsrc and
// appsink, the calls' (webrtcbin, ICE, DTLS, SRTP, SCTP), PeOS's sound
// (peosaudiosink.c) and its microphone and cameras (peossrc.c). PEOS_GST_PLUGINS in
// build.sh links the same.
#include <gst/gst.h>

#define PLUGINS(X) \
    X(coreelements) X(typefindfunctions) X(app) X(playback) X(audioconvert) X(audioresample) X(audiomixer) \
    X(audiorate) X(videoconvertscale) X(videorate) X(volume) X(gio) X(opus) X(matroska) X(isomp4) X(vpx) \
    X(audioparsers) X(wavparse) X(id3demux) X(interleave) X(rtp) X(rtpmanager) X(autodetect) X(videoparsersbad) \
    X(audiofx) X(subenc) X(opusparse) X(mpg123) X(level) \
    X(audiotestsrc) X(videotestsrc) X(dtmf) X(alaw) X(mulaw) X(inter) X(webrtc) X(dtls) X(srtp) X(sctp) X(nice) \
    X(peos) X(peossrc)

#define DECLARE(name) GST_PLUGIN_STATIC_DECLARE(name);
PLUGINS(DECLARE)

void peos_gst_register(void)
{
    gst_init(NULL, NULL);
#define REGISTER(name) GST_PLUGIN_STATIC_REGISTER(name);
    PLUGINS(REGISTER)
}
