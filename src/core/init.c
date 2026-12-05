/* EmotionPSX top-level machine bring-up */
#include <stdio.h>
#include "emotion.h"
#include "gpu.h"
#include "iso_fs.h"
#include "iso_image.h"
#include "mdec.h"
#include "memorycard.h"
#include "psx_sio.h"

extern char        psx_exe_filename_buf[];
extern const char *psx_exe_filename;
extern int         psx_boot_mode;
extern const char **psx_host_args;
extern int         psx_host_argc;
extern char        disc_image_path[];

void Emotion_Init(void)
{
    printf("=== EmotionPSX Initializing ===\n");
    fflush(stdout);

    GPU_Init();
    Init_Memory();
    Init_Interrupts();
    CDROM_Init();
    MDEC_Init();
    MCD_Init();
    SIO_ResetPads();

    if (psx_host_argc > 0 && psx_host_args)
        PSX_SetArgs(psx_host_args, psx_host_argc);

    if (psx_exe_filename && ISO_HasDiscExtension(psx_exe_filename)) {
        psx_boot_mode = BOOT_MODE_ISO;
        if (ISO_Open(psx_exe_filename) < 0 || ISOFS_Init() < 0)
            return;

        char boot_path[256];
        (void)ISOFS_ReadBootPath(boot_path, sizeof boot_path);
        CDROM_InsertDisc();
        psx_exe_filename_buf[0] = '\0';
    } else {
        psx_boot_mode = BOOT_MODE_EXE;
        if (disc_image_path[0] != '\0' && ISO_Open(disc_image_path) >= 0)
            CDROM_InsertDisc();
    }

    if (Load_BIOS("openbios.bin") < 0)
        return;

    Init_CPU();
    Init_Dynarec();
    fflush(stdout);

    Run_CPU();

    printf("=== Execution Ended ===\n");
    fflush(stdout);
}
