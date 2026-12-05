/* PS-X EXE file and ISO disc executable loader */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "emotion.h"
#include "iso_fs.h"
#include "iso_image.h"
#include "loader.h"

static void apply_exe_registers(R3000CPU *c, const PSEXE_Header *hdr)
{
    c->pc = hdr->pc0;
    c->regs[28] = hdr->gp0;
    if (hdr->s_addr != 0u) {
        c->regs[29] = hdr->s_addr + hdr->s_size;
        c->regs[30] = c->regs[29];
    }
    c->regs[4] = 0;
    c->regs[5] = 0;
}

int Load_PSX_EXE(const char *filename, R3000CPU *c)
{
    int fd = open(filename, O_RDONLY);
    if (fd < 0)
        return -1;

    PSEXE_Header hdr;
    if (read(fd, &hdr, sizeof hdr) != (ssize_t)sizeof hdr) {
        close(fd);
        return -2;
    }
    if (memcmp(hdr.id, "PS-X EXE", 8) != 0) {
        close(fd);
        return -3;
    }

    uint32_t phys = hdr.t_addr & 0x1FFFFFFFu;
    if (phys + hdr.t_size > PSX_RAM_SIZE) {
        close(fd);
        return -4;
    }

    lseek(fd, 2048, SEEK_SET);
    uint8_t *dst = psx_ram + phys;
    uint32_t done = 0;
    while (done < hdr.t_size) {
        uint32_t chunk = hdr.t_size - done;
        if (chunk > 65536u)
            chunk = 65536u;
        ssize_t got = read(fd, dst + done, chunk);
        if (got <= 0)
            break;
        done += (uint32_t)got;
    }
    close(fd);

    apply_exe_registers(c, &hdr);
    return 0;
}

void PSX_SetArgs(const char **args, int argLen)
{
    const uint32_t base = 0x1F800000u;
    if (!args || argLen <= 0) {
        *(uint32_t *)scratchpad_buf = 0u;
        return;
    }
    if (argLen > 16)
        argLen = 16;

    const uint32_t table_off = 4u;
    const uint32_t str_off = 4u + 16u * 4u;
    const size_t max_str = PSX_SCRATCHPAD_SIZE - str_off;
    size_t used = 0;
    int count = 0;

    for (; count < argLen; ++count) {
        const char *s = args[count] ? args[count] : "";
        size_t len = strlen(s) + 1u;
        if (used + len > max_str)
            break;
        *(uint32_t *)(scratchpad_buf + table_off + (uint32_t)count * 4u) =
            base + str_off + (uint32_t)used;
        memcpy(scratchpad_buf + str_off + used, s, len);
        used += len;
    }
    *(uint32_t *)scratchpad_buf = (uint32_t)count;
}

int Load_PSX_EXE_FromISO(R3000CPU *c)
{
    char boot_path[256];
    if (ISOFS_ReadBootPath(boot_path, sizeof boot_path) < 0)
        return -1;

    size_t len = strlen(boot_path);
    if (len >= 2u && boot_path[len - 2u] == ';' && boot_path[len - 1u] == '1')
        boot_path[len - 2u] = '\0';

    uint32_t exe_lba = 0, exe_size = 0;
    if (ISOFS_FindFile(boot_path, &exe_lba, &exe_size) < 0)
        return -2;

    uint8_t hdr_buf[ISO_SECTOR_SIZE];
    if (ISOFS_ReadFile(exe_lba, ISO_SECTOR_SIZE, hdr_buf, sizeof hdr_buf) < (int)sizeof hdr_buf)
        return -3;

    PSEXE_Header hdr;
    memcpy(&hdr, hdr_buf, sizeof hdr);
    if (memcmp(hdr.id, "PS-X EXE", 8) != 0)
        return -4;

    uint32_t phys = hdr.t_addr & 0x1FFFFFFFu;
    if (phys + hdr.t_size > PSX_RAM_SIZE)
        return -5;

    uint32_t sectors = (hdr.t_size + ISO_SECTOR_SIZE - 1u) / ISO_SECTOR_SIZE;
    uint32_t rem = hdr.t_size;
    uint8_t *dst = psx_ram + phys;

    for (uint32_t s = 0; s < sectors; ++s) {
        uint8_t sector[ISO_SECTOR_SIZE];
        if (ISO_ReadSector(exe_lba + 1u + s, sector) < 0)
            break;
        uint32_t chunk = rem > ISO_SECTOR_SIZE ? ISO_SECTOR_SIZE : rem;
        memcpy(dst, sector, chunk);
        dst += chunk;
        rem -= chunk;
    }

    apply_exe_registers(c, &hdr);
    return 0;
}
