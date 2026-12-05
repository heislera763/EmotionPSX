#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "iso_fs.h"
#include "iso_image.h"

static uint8_t disc[25][ISO_SECTOR_SIZE];

int ISO_IsLoaded(void) { return 1; }

int ISO_ReadSector(uint32_t lba, uint8_t *out)
{
    if (lba >= sizeof disc / sizeof *disc) return -1;
    memcpy(out, disc[lba], ISO_SECTOR_SIZE);
    return 0;
}

static unsigned entry(uint8_t *record, const char *name, uint8_t lba, uint16_t size, int flags)
{
    unsigned len = strlen(name);
    record[0] = (33 + len + 1) & ~1u;
    record[2] = lba;
    record[10] = size;
    record[11] = size >> 8;
    record[25] = flags;
    record[32] = len;
    memcpy(record + 33, name, len);
    return record[0];
}

int main(void)
{
    uint32_t lba, size;
    disc[16][0] = 1;
    memcpy(disc[16] + 1, "CD001", 5);
    entry(disc[16] + 156, "", 18, 4096, 2);
    entry(disc[18], "ROOT.BIN;1", 23, 123, 0);
    entry(disc[19], "SUBDIR", 20, 2048, 2);
    entry(disc[20], "CHILD", 21, 2048, 2);
    entry(disc[21], "GAME.EXE;1", 24, 321, 0);
    assert(ISOFS_Init() == 0);
    assert(ISOFS_FindFile("ROOT.bin", &lba, &size) == 0 && lba == 23 && size == 123);
    assert(ISOFS_FindFile("subdir/child\\game.exe;1", &lba, &size) == 0 && lba == 24 && size == 321);
    assert(ISOFS_FindFile("subdir", &lba, &size) < 0);
    assert(ISOFS_FindFile("ROOT.BIN/subdir", &lba, &size) < 0);
    assert(ISOFS_FindFile("game.exe", &lba, &size) < 0);
    disc[21][32] = 240;
    assert(ISOFS_FindFile("subdir/child/game.exe", &lba, &size) < 0);
    puts("Nested ISO boot path checks passed");
    return 0;
}
