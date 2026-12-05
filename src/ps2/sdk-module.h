#ifndef EMOTIONPSX_SDK_MODULE_H
#define EMOTIONPSX_SDK_MODULE_H

#include <loadfile.h>
#include <smod.h>

static inline int ps2_start_module(const char *name, const unsigned char *start, const unsigned char *end)
{
    smod_mod_info_t info;
    if (smod_get_mod_by_name(name, &info) > 0)
        return 0;
    int status = -1;
    int id = SifExecModuleBuffer((void *)start, end - start, 0, NULL, &status);
    return id >= 0 && status == 0 ? 0 : -1;
}

#endif
