#include "launch-config.h"
    .section .rodata.bench_iop_drivers,"a",@progbits

    .macro driver name, file
    .balign 64
    .global \name, \name\()_end
\name:
    .incbin "\file"
\name\()_end:
    .endm

    driver bench_iomanx, iomanX.irx
    driver bench_filexio, fileXio.irx
    driver bench_dev9, ps2dev9.irx
#if GAME_EXFAT
    driver bench_bdm, bdm.irx
#if GAME_VMC_FATFS
    driver bench_fatfs, ../vmc-fatfs/vmc-fatfs.irx
#else
    driver bench_fatfs, bdmfs_fatfs.irx
#endif
    driver bench_atad, ata_bd.irx
#else
    driver bench_atad, ps2atad.irx
    driver bench_hdd, ps2hdd.irx
    driver bench_pfs, ps2fs.irx
#endif
