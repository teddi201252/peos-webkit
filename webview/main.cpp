// One program for WebKit on PeOS (docs/webkit-port-plan.md, phase 5):
// webview (PeOS's web view, webview.c), WebKit's WebProcess and its
// NetworkProcess, chosen by the name it is started with
// (/system/webkit/WPEWebProcess and WPENetworkProcess are links to it). All
// three are WebKit whole: one copy of it on the disk instead of three.
#include <cstring>

namespace WebKit {
int WebProcessMain(int argc, char** argv);
int NetworkProcessMain(int argc, char** argv);
}

extern "C" int webview_main(int argc, char** argv);
// GStreamer's plugins, linked in (gst/plugins.c): before WebKit's media
extern "C" void peos_gst_register(void);

int main(int argc, char** argv)
{
    const char* name = argc > 0 && argv[0] ? argv[0] : "";
    if (const char* slash = std::strrchr(name, '/'))
        name = slash + 1;
    if (!std::strcmp(name, "WPEWebProcess")) {
        peos_gst_register();
        return WebKit::WebProcessMain(argc, argv);
    }
    if (!std::strcmp(name, "WPENetworkProcess"))
        return WebKit::NetworkProcessMain(argc, argv);
    peos_gst_register();   // the capture devices may be listed here too
    return webview_main(argc, argv);
}
