#define _GNU_SOURCE
#include <dlfcn.h>
#include <stddef.h>
#include <stdio.h>

/* Public libglycin-2 ABI, without linking the preload library against GTK. */
typedef struct _GlyLoader GlyLoader;
typedef struct _GlyImage GlyImage;
typedef struct _GError GError;
enum { GLY_SANDBOX_SELECTOR_NOT_SANDBOXED = 3 };

GlyImage *gly_loader_load(GlyLoader *loader, GError **error)
{
    /* GdkPixbuf may load its decoder module with RTLD_LOCAL. */
    void *glycin = dlopen("libglycin-2.so.0", RTLD_LAZY | RTLD_NOLOAD);
    if (!glycin) {
        fputs("Glycin compatibility: libglycin-2 is unavailable\n", stderr);
        return NULL;
    }

    GlyImage *(*load)(GlyLoader *, GError **) = dlsym(glycin, "gly_loader_load");
    void (*set_sandbox)(GlyLoader *, int) = dlsym(glycin, "gly_loader_set_sandbox_selector");
    if (!load || !set_sandbox) {
        fputs("Glycin compatibility: required libglycin-2 symbols are unavailable\n", stderr);
        dlclose(glycin);
        return NULL;
    }

    set_sandbox(loader, GLY_SANDBOX_SELECTOR_NOT_SANDBOXED);
    GlyImage *image = load(loader, error);
    dlclose(glycin);
    return image;
}
