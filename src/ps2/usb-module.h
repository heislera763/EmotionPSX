#ifndef BENCH_USB_MODULE_H
#define BENCH_USB_MODULE_H
#include <errno.h>
#include <loadfile.h>
#include <stdio.h>

static inline int load_from_usb(const char *name)
{
    const char *const roots[] = {"usb0:/", "mass:/"};
    for (unsigned i = 0; i < sizeof roots / sizeof roots[0]; ++i) {
        char path[32];
        snprintf(path, sizeof path, "%s%s", roots[i], name);
        int status = -1;
        if (SifLoadStartModule(path, 0, NULL, &status) >= 0 && status >= 0) return 0;
    }
    return -ENOENT;
}
#endif
