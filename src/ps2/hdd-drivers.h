#ifndef PS2_BENCH_HDD_DRIVERS_H
#define PS2_BENCH_HDD_DRIVERS_H
#include <debug.h>
#include <errno.h>
#include <loadfile.h>
#include <smod.h>
#include <stdio.h>

/* A USB launch may have only R3Z's file server and USB drivers running. */
static int start_hdd(void)
{
    static const struct { const char *module, *file; } drivers[] = {
        {"dev9", "PS2DEV9.IRX"}, {"atad", "PS2ATAD.IRX"},
        {"hdd_driver", "PS2HDD.IRX"}, {"pfs_driver", "PS2FS.IRX"}
    };
    static const char *const devices[] = {"usb0:/", "mass:/"};
    smod_mod_info_t info;
    for (unsigned i = 0; i < sizeof drivers / sizeof *drivers; ++i) {
        if (smod_get_mod_by_name(drivers[i].module, &info) > 0)
            continue;
        char path[40];
        int id = -1, status = -1;
        for (unsigned d = 0; d < sizeof devices / sizeof *devices; ++d) {
            snprintf(path, sizeof path, "%s%s", devices[d], drivers[i].file);
            id = SifLoadStartModule(path, 0, NULL, &status);
            if (id >= 0) break;
        }
        if (id < 0 || status < 0 || smod_get_mod_by_name(drivers[i].module, &info) <= 0) {
            scr_printf("Driver %s failed (%d, %d)\n", drivers[i].file, id, status);
            return -ENODEV;
        }
    }
    return 0;
}
#endif
