/* Probe the application runtime's X11/EGL path before enabling GPU graphics. */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

enum {
    EGL_BLUE_SIZE = 0x3022, EGL_GREEN_SIZE = 0x3023, EGL_RED_SIZE = 0x3024,
    EGL_NATIVE_VISUAL_ID = 0x302e, EGL_SURFACE_TYPE = 0x3033, EGL_NONE = 0x3038,
    EGL_RENDERABLE_TYPE = 0x3040, EGL_CONTEXT_CLIENT_VERSION = 0x3098, EGL_OPENGL_ES_API = 0x30a0,
    EGL_WINDOW_BIT = 4, EGL_OPENGL_ES2_BIT = 4,
    GL_RENDERER = 0x1f01, GL_COLOR_BUFFER_BIT = 0x4000, GL_RGBA = 0x1908, GL_UNSIGNED_BYTE = 0x1401,
};

typedef void *Handle;
typedef unsigned (*EglInitialize)(Handle, int *, int *);
typedef unsigned (*EglBindApi)(unsigned);
typedef unsigned (*EglChooseConfig)(Handle, const int *, Handle *, int, int *);
typedef unsigned (*EglGetConfigAttrib)(Handle, Handle, int, int *);
typedef Handle (*EglCreateWindow)(Handle, Handle, Window, const int *);
typedef Handle (*EglCreateContext)(Handle, Handle, Handle, const int *);
typedef unsigned (*EglMakeCurrent)(Handle, Handle, Handle, Handle);
typedef void *(*EglGetProcAddress)(const char *);
typedef const char *(*GlGetString)(unsigned);
typedef void (*GlClearColor)(float, float, float, float);
typedef void (*GlClear)(unsigned);
typedef void (*GlReadPixels)(int, int, int, int, unsigned, unsigned, void *);

#define LOAD(type, name, library) type name = (type)dlsym(library, #name); if (!name) return 1
#define XLOAD(name) __typeof__(&name) fn_##name = (__typeof__(&name))dlsym(x11, #name); if (!fn_##name) return 1

static int unavailable(const char *step)
{
    fprintf(stderr, "EGL hardware probe: %s\n", step);
    return 1;
}

int main(void)
{
    void *x11 = dlopen("libX11.so.6", RTLD_NOW);
    void *egl = dlopen("libEGL.so.1", RTLD_NOW);
    if (!x11 || !egl) return unavailable("X11 or EGL library unavailable");

    typedef Handle (*GetDisplay)(Handle);
    XLOAD(XOpenDisplay);
    XLOAD(XGetVisualInfo);
    XLOAD(XCreateColormap);
    XLOAD(XCreateWindow);
    LOAD(GetDisplay, eglGetDisplay, egl);
    LOAD(EglInitialize, eglInitialize, egl);
    LOAD(EglBindApi, eglBindAPI, egl);
    LOAD(EglChooseConfig, eglChooseConfig, egl);
    LOAD(EglGetConfigAttrib, eglGetConfigAttrib, egl);
    LOAD(EglCreateWindow, eglCreateWindowSurface, egl);
    LOAD(EglCreateContext, eglCreateContext, egl);
    LOAD(EglMakeCurrent, eglMakeCurrent, egl);
    LOAD(EglGetProcAddress, eglGetProcAddress, egl);

    Display *x = fn_XOpenDisplay(NULL);
    if (!x) return unavailable("X11 display unavailable");
    Handle display = eglGetDisplay(x);
    if (!display || !eglInitialize(display, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API))
        return unavailable("EGL display unavailable");

    const int config_attribs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                  EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
    const int context_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    Handle config;
    int count, visual_id;
    if (!eglChooseConfig(display, config_attribs, &config, 1, &count) || count < 1 ||
        !eglGetConfigAttrib(display, config, EGL_NATIVE_VISUAL_ID, &visual_id))
        return unavailable("no EGL window config");
    XVisualInfo query = {.visualid = (VisualID)visual_id};
    XVisualInfo *visual = fn_XGetVisualInfo(x, VisualIDMask, &query, &count);
    if (!visual || count < 1) return unavailable("no matching X11 visual");
    Window root = RootWindow(x, visual->screen);
    XSetWindowAttributes attrs = {.colormap = fn_XCreateColormap(x, root, visual->visual, AllocNone)};
    /* Keep the probe window unmapped. The application's real window is created after this check. */
    Window window = fn_XCreateWindow(x, root, 0, 0, 16, 16, 0, visual->depth, InputOutput,
                                     visual->visual, CWColormap, &attrs);
    Handle surface = eglCreateWindowSurface(display, config, window, NULL);
    Handle context = eglCreateContext(display, config, NULL, context_attribs);
    if (!surface || !context || !eglMakeCurrent(display, surface, surface, context))
        return unavailable("could not create an EGL window context");

    GlGetString name = (GlGetString)eglGetProcAddress("glGetString");
    GlClearColor color = (GlClearColor)eglGetProcAddress("glClearColor");
    GlClear clear = (GlClear)eglGetProcAddress("glClear");
    GlReadPixels readback = (GlReadPixels)eglGetProcAddress("glReadPixels");
    if (!name || !color || !clear || !readback) return 1;
    const char *renderer = name(GL_RENDERER);
    if (!renderer || (!strstr(renderer, "Adreno") && strncmp(renderer, "FD", 2)))
        return unavailable("renderer is not Adreno hardware");
    color(1, 0, 0, 1);
    clear(GL_COLOR_BUFFER_BIT);
    uint8_t rgba[4] = {0};
    readback(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    if (rgba[0] != 255 || rgba[1] || rgba[2]) return unavailable("pixel readback failed");
    printf("hardware_renderer=%s\n", renderer);
    return 0;
}
