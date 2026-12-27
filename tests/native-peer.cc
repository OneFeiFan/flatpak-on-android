// Isolated Linux session peer for the Android end-to-end tests.
#include <gtk/gtk.h>
#include <gdk/gdkx.h>
#include <X11/Xatom.h>
#include <X11/extensions/XTest.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
namespace fs = std::filesystem;
static void marker(const char *file) { std::ofstream(file).put('\n'); }
static bool await(const char *file)
{
    auto end = g_get_monotonic_time() + 45000000;
    while (!fs::exists(file) && g_get_monotonic_time() < end) {
        while (g_main_context_iteration(nullptr, false)) {
        }
        g_usleep(15000);
    }
    return fs::exists(file);
}
int main(int argc, char **argv)
{
    gtk_init(&argc, &argv);
    auto *d = gdk_x11_display_get_xdisplay(gdk_display_get_default());
    if (argc == 1 || std::string(argv[1]) == "consent") {
        auto root = DefaultRootWindow(d);
        auto list = XInternAtom(d, "_NET_CLIENT_LIST_STACKING", False);
        auto until = g_get_monotonic_time() + (argc == 1 ? 1000000 : 36000000);
        do {
            Atom type;
            int format;
            unsigned long count, left;
            unsigned char *bytes = nullptr;
            if (XGetWindowProperty(d, root, list, 0, 512, False, XA_WINDOW, &type, &format, &count, &left,
                                   &bytes) == Success &&
                type == XA_WINDOW && format == 32) {
                for (unsigned long i = count; i; --i) {
                    auto w = reinterpret_cast<Window *>(bytes)[i - 1];
                    char *name = nullptr;
                    if (!XFetchName(d, w, &name) || !name)
                        continue;
                    std::string text(name);
                    XFree(name);
                    XWindowAttributes a{};
                    if (!XGetWindowAttributes(d, w, &a) || a.map_state != IsViewable)
                        continue;
                    if (argc == 1)
                        std::cout << "window=" << text << " " << a.width << "x" << a.height << "\n";
                    if (argc == 3 && text == argv[2] &&
                        (text == "Share Linux desktop" || text == "Share Linux X11 display" ||
                         text == "Share Android camera" || text == "Choose a Linux screen source")) {
                        if (text == "Choose a Linux screen source") {
                            std::cerr << "Window selection must be explicit\n";
                            return 3;
                        }
                        g_usleep(250000);
                        XSetInputFocus(d, w, RevertToParent, CurrentTime);
                        auto alt = XKeysymToKeycode(d, XK_Alt_L), s = XKeysymToKeycode(d, XK_s);
                        XTestFakeKeyEvent(d, alt, True, CurrentTime);
                        XTestFakeKeyEvent(d, s, True, CurrentTime);
                        XTestFakeKeyEvent(d, s, False, CurrentTime);
                        XTestFakeKeyEvent(d, alt, False, CurrentTime);
                        XSync(d, False);
                        std::cout << "accepted=" << text << "\n";
                        XFree(bytes);
                        return 0;
                    }
                }
            }
            if (bytes)
                XFree(bytes);
            if (argc == 1) {
                auto *screen = gdk_get_default_root_window();
                auto *pix = gdk_pixbuf_get_from_window(screen, 0, 0, gdk_window_get_width(screen),
                                                       gdk_window_get_height(screen));
                if (!pix)
                    return 2;
                int w = gdk_pixbuf_get_width(pix), h = gdk_pixbuf_get_height(pix), diff = 0;
                auto *p = gdk_pixbuf_get_pixels(pix);
                for (int y = 0; y < h; y += 11)
                    for (int x = 0; x < w; x += 11)
                        if (memcmp(p, p + y * gdk_pixbuf_get_rowstride(pix) + x * gdk_pixbuf_get_n_channels(pix),
                                   3))
                            ++diff;
                std::cout << "screen=" << w << "x" << h << " distinct_samples=" << diff << "\n";
                g_object_unref(pix);
                return diff ? 0 : 1;
            }
            g_usleep(150000);
        } while (g_get_monotonic_time() < until);
        return 1;
    }
    if (argc != 3 || chdir(argv[2]))
        return 2;
    bool png = std::string(argv[1]) == "png";
    auto *cb = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    if (png) {
        auto *pix = gdk_pixbuf_new(GDK_COLORSPACE_RGB, false, 8, 2, 2);
        gdk_pixbuf_fill(pix, 0xa14070ff);
        gtk_clipboard_set_image(cb, pix);
        g_object_unref(pix);
    } else
        gtk_clipboard_set_text(cb, "Linux → Flatpak 剪贴板 café\n", -1);
    marker("local-ready");
    if (!await("remote-ready"))
        return 3;
    if (png) {
        auto *p = gtk_clipboard_wait_for_image(cb);
        if (!p || gdk_pixbuf_get_width(p) != 2 || gdk_pixbuf_get_height(p) != 2 ||
            memcmp(gdk_pixbuf_get_pixels(p), "\x23\x65\xc7", 3))
            return 4;
        g_object_unref(p);
    } else {
        auto *text = gtk_clipboard_wait_for_text(cb);
        std::string expected;
        for (int i = 0; i < 5000; i++)
            expected += "Flatpak → Linux 遠程 café\n";
        if (!text || expected != text)
            return 5;
        g_free(text);
    }
    marker("pasted");
    if (!await("closed"))
        return 6;
    if (png ? gtk_clipboard_wait_is_image_available(cb) : gtk_clipboard_wait_is_text_available(cb))
        return 7;
    gtk_clipboard_set_text(cb, "Linux clipboard after remote session", -1);
    marker("local-restored");
    std::cout << "linux_clipboard_peer=pass\n";
    return 0;
}
