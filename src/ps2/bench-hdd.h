#ifndef BENCH_HDD_H
#define BENCH_HDD_H
#include <fileXio_rpc.h>
#include <io_common.h>
#include <sifrpc.h>
#include <unistd.h>
#include "hdd-drivers.h"
#include "usb-module.h"

static inline int mount_game_hdd(const char *partition, int flags)
{
    static SifRpcClientData_t fs __attribute__((aligned(64)));
    if (sceSifBindRpc(&fs, FILEXIO_IRX, 0) < 0) return -EIO;
    if (!fs.server) {
        /* A direct Free McBoot launch can start with only the classic file server. */
        load_from_usb("IOMANX.IRX");
        load_from_usb("FILEXIO.IRX");
        for (unsigned i = 0; !fs.server && i < 25; ++i) {
            if (sceSifBindRpc(&fs, FILEXIO_IRX, 0) < 0) return -EIO;
            if (!fs.server) usleep(10000);
        }
        if (!fs.server) return -ENODEV;
    }
    if (fileXioInit() < 0 || start_hdd() < 0) return -ENODEV;
    int rc = -ENODEV;
    for (int i = 0; i < 25 && rc < 0; i++) {
        rc = fileXioMount("pfs0:", partition, flags);
        if (rc < 0) usleep(100000);
    }
    return rc;
}

#endif
