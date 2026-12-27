// This executable runs *inside the selected application's Flatpak runtime*.
// Resolve display and rendering libraries there, without an extra GTK, archive,
// or C++ runtime dependency. It never maps an X11 window.
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

namespace
{
using Handle = void *;
enum {
    EGL_BLUE_SIZE = 0x3022,
    EGL_GREEN_SIZE = 0x3023,
    EGL_RED_SIZE = 0x3024,
    EGL_NATIVE_VISUAL_ID = 0x302e,
    EGL_SURFACE_TYPE = 0x3033,
    EGL_NONE = 0x3038,
    EGL_RENDERABLE_TYPE = 0x3040,
    EGL_CONTEXT_CLIENT_VERSION = 0x3098,
    EGL_OPENGL_ES_API = 0x30a0,
    EGL_WINDOW_BIT = 4,
    EGL_OPENGL_ES2_BIT = 4,
    GL_RENDERER = 0x1f01,
    GL_COLOR_BUFFER_BIT = 0x4000,
    GL_RGBA = 0x1908,
    GL_UNSIGNED_BYTE = 0x1401
};
int fail(const char *why)
{
    fprintf(stderr, "VirGL runtime probe: %s\n", why);
    return 1;
}
template <typename T> T symbol(Handle library, const char *name)
{
    return reinterpret_cast<T>(dlsym(library, name));
}
} // namespace

int main()
{
    Handle x11 = dlopen("libX11.so.6", RTLD_NOW);
    Handle egl = dlopen("libEGL.so.1", RTLD_NOW);
    if (!x11 || !egl)
        return fail("no X11/EGL");
    auto open = symbol<decltype(&XOpenDisplay)>(x11, "XOpenDisplay");
    auto visuals = symbol<decltype(&XGetVisualInfo)>(x11, "XGetVisualInfo");
    auto colormap = symbol<decltype(&XCreateColormap)>(x11, "XCreateColormap");
    auto window = symbol<decltype(&XCreateWindow)>(x11, "XCreateWindow");
    auto display = symbol<Handle (*)(Display *)>(egl, "eglGetDisplay");
    auto initialize = symbol<unsigned (*)(Handle, int *, int *)>(egl, "eglInitialize");
    auto bind = symbol<unsigned (*)(unsigned)>(egl, "eglBindAPI");
    auto choose = symbol<unsigned (*)(Handle, const int *, Handle *, int, int *)>(egl, "eglChooseConfig");
    auto attribute = symbol<unsigned (*)(Handle, Handle, int, int *)>(egl, "eglGetConfigAttrib");
    auto surface = symbol<Handle (*)(Handle, Handle, Window, const int *)>(egl, "eglCreateWindowSurface");
    auto context = symbol<Handle (*)(Handle, Handle, Handle, const int *)>(egl, "eglCreateContext");
    auto current = symbol<unsigned (*)(Handle, Handle, Handle, Handle)>(egl, "eglMakeCurrent");
    auto proc = symbol<Handle (*)(const char *)>(egl, "eglGetProcAddress");
    if (!open || !visuals || !colormap || !window || !display || !initialize || !bind || !choose || !attribute ||
        !surface || !context || !current || !proc)
        return fail("missing graphics API");
    Display *x = open(nullptr);
    if (!x)
        return fail("X11 unavailable");
    Handle d = display(x);
    if (!d || !initialize(d, nullptr, nullptr) || !bind(EGL_OPENGL_ES_API))
        return fail("EGL display unavailable");

    const int attrs[] = {EGL_SURFACE_TYPE,
                         EGL_WINDOW_BIT,
                         EGL_RENDERABLE_TYPE,
                         EGL_OPENGL_ES2_BIT,
                         EGL_RED_SIZE,
                         8,
                         EGL_GREEN_SIZE,
                         8,
                         EGL_BLUE_SIZE,
                         8,
                         EGL_NONE};
    const int ctx[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    Handle config{};
    int count, id;
    if (!choose(d, attrs, &config, 1, &count) || count < 1 || !attribute(d, config, EGL_NATIVE_VISUAL_ID, &id))
        return fail("no EGL window configuration");
    XVisualInfo query{};
    query.visualid = static_cast<VisualID>(id);
    auto *v = visuals(x, VisualIDMask, &query, &count);
    if (!v || !count)
        return fail("no X11 visual");
    Window root = RootWindow(x, v->screen);
    XSetWindowAttributes a{};
    a.colormap = colormap(x, root, v->visual, AllocNone);
    auto win = window(x, root, 0, 0, 16, 16, 0, v->depth, InputOutput, v->visual, CWColormap, &a);
    auto s = surface(d, config, win, nullptr);
    auto c = context(d, config, nullptr, ctx);
    if (!s || !c || !current(d, s, s, c))
        return fail("cannot render to X11");

    auto name = reinterpret_cast<const char *(*)(unsigned)>(proc("glGetString"));
    auto color = reinterpret_cast<void (*)(float, float, float, float)>(proc("glClearColor"));
    auto clear = reinterpret_cast<void (*)(unsigned)>(proc("glClear"));
    auto read = reinterpret_cast<void (*)(int, int, int, int, unsigned, unsigned, void *)>(proc("glReadPixels"));
    auto error = reinterpret_cast<unsigned (*)()>(proc("glGetError"));
    if (!name || !color || !clear || !read || !error)
        return fail("missing GLES commands");
    const char *renderer = name(GL_RENDERER);
    if (!renderer || !*renderer || strnlen(renderer, 512) == 512 || strpbrk(renderer, "\r\n"))
        return fail("invalid renderer");
    for (int i = 0; i < 2; ++i) {
        color(1 - i, i, 0, 1);
        clear(GL_COLOR_BUFFER_BIT);
        unsigned char pixel[4]{};
        read(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        if (error() || pixel[0] != 255 * (1 - i) || pixel[1] != 255 * i || pixel[2] != 0)
            return fail("pixel readback failed");
    }
    fprintf(stderr, "EGL readback passed, renderer=%s\n", renderer);
    if (!strcasestr(renderer, "virgl") || strcasestr(renderer, "llvmpipe") || strcasestr(renderer, "softpipe") ||
        strcasestr(renderer, "swrast") || strcasestr(renderer, "swiftshader") ||
        strcasestr(renderer, "software") || strcasestr(renderer, "Microsoft Basic Render"))
        return fail("not a usable VirGL renderer");
    // A generic 'virgl' string proves the remote path, not physical GPU use.
    printf("virgl_renderer=%s\n", renderer);
    return 0;
}
