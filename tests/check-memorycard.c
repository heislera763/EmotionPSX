#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "config.h"
#include "memorycard.h"
#include "scheduler.h"

PSXConfig psx_config;
uint64_t global_cycles;
enum { FRAME = 0x123 };
static uint8_t physical[MCD_SECTOR_SIZE];
static unsigned reads, writes;
static int inserted = 1, failed_write;

static int read_physical(unsigned slot, unsigned sector, uint8_t *data)
{
    assert(slot == 0 && (sector == 0 || sector == FRAME));
    ++reads;
    if (!inserted) return -1;
    memcpy(data, physical, sizeof physical);
    return 0;
}

static int write_physical(unsigned slot, unsigned sector, const uint8_t *data)
{
    assert(slot == 0 && sector == FRAME);
    ++writes;
    if (failed_write) return -1;
    memcpy(physical, data, sizeof physical);
    return 0;
}

static unsigned command(unsigned slot, uint8_t op, unsigned sector)
{
    MCD_Reset(slot);
    assert(MCD_Tick(slot, 0x81) == 0xff);
    const unsigned flags = MCD_Tick(slot, op);
    assert(MCD_Tick(slot, 0) == 0x5a);
    assert(MCD_Tick(slot, 0) == 0x5d);
    assert(MCD_Tick(slot, sector >> 8) == 0);
    assert(MCD_Tick(slot, sector & 0xff) == (sector >> 8));
    return flags;
}

static void read_card(unsigned slot, unsigned sector, uint8_t *data)
{
    command(slot, 0x52, sector);
    assert(MCD_Tick(slot, 0) == 0x5c);
    assert(MCD_Tick(slot, 0) == 0x5d);
    assert(MCD_Tick(slot, 0) == sector >> 8);
    assert(MCD_Tick(slot, 0) == (sector & 0xff));
    uint8_t checksum = (sector >> 8) ^ sector;
    for (unsigned i = 0; i < MCD_SECTOR_SIZE; ++i) {
        data[i] = MCD_Tick(slot, 0);
        checksum ^= data[i];
    }
    assert(MCD_Tick(slot, 0) == checksum);
    assert(!MCD_IsIdle(slot)); /* The checksum requests the final byte. */
    assert(MCD_Tick(slot, 0) == 0x47);
    assert(MCD_IsIdle(slot));
    assert(MCD_Tick(slot, 0) == 0xff && MCD_IsIdle(slot));
}

static unsigned write_card(unsigned slot, unsigned sector, const uint8_t *data, uint8_t checksum_error)
{
    command(slot, 0x57, sector);
    uint8_t checksum = (sector >> 8) ^ sector;
    for (unsigned i = 0; i < MCD_SECTOR_SIZE; ++i) {
        checksum ^= data[i];
        assert(MCD_Tick(slot, data[i]) == (i ? data[i - 1] : (uint8_t)sector));
    }
    assert(MCD_Tick(slot, checksum ^ checksum_error) == data[MCD_SECTOR_SIZE - 1]);
    assert(MCD_Tick(slot, 0) == 0x5c);
    assert(MCD_Tick(slot, 0) == 0x5d);
    const unsigned status = MCD_Tick(slot, 0);
    assert(MCD_IsIdle(slot));
    return status;
}

int main(void)
{
    static const struct MCDBackend writable = {read_physical, write_physical};
    static const struct MCDBackend read_only = {read_physical, NULL};
    uint8_t data[MCD_SECTOR_SIZE] = {0x12, 0x34, 0x56};
    uint8_t result[MCD_SECTOR_SIZE];
    data[MCD_SECTOR_SIZE - 1] = 0xc7;
    MCD_SetBackend(0, &writable);
    MCD_Init();
    read_card(0, FRAME, result);
    assert(reads == 2 && memcmp(physical, result, sizeof result) == 0);
    assert(write_card(0, MCD_NUM_SECTORS, data, 0) == 0xff && !writes);
    assert(write_card(0, FRAME, data, 1) == 0x4e && !writes);
    failed_write = 1;
    assert(write_card(0, FRAME, data, 0) == 0xff && writes == 1);
    failed_write = 0;
    assert(write_card(0, FRAME, data, 0) == 0x47 && writes == 2);
    assert(command(0, 0x52, FRAME) == 0);
    inserted = 0;
    assert(MCD_Tick(0, 0) == 0x5c);
    assert(MCD_Tick(0, 0) == 0xff && MCD_IsIdle(0) && !MCD_IsLoaded(0));
    unsigned reads_before_retry = reads;
    assert(MCD_Tick(0, 0x81) == 0xff && MCD_IsIdle(0));
    global_cycles = PSX_CPU_FREQ / 2;
    assert(MCD_Tick(0, 0x81) == 0xff && MCD_IsIdle(0) && reads == reads_before_retry + 1);
    inserted = 1;
    global_cycles = PSX_CPU_FREQ - 1;
    assert(MCD_Tick(0, 0x81) == 0xff && MCD_IsIdle(0) && reads == reads_before_retry + 1);
    global_cycles = PSX_CPU_FREQ;
    read_card(0, FRAME, result);
    assert(reads == reads_before_retry + 3 && memcmp(result, data, sizeof result) == 0);
    MCD_SetBackend(0, &read_only);
    assert(write_card(0, FRAME, data, 0) == 0xff && writes == 2);

    char directory[] = "/tmp/emotionpsx-mcd-XXXXXX";
    assert(mkdtemp(directory));
    snprintf(psx_config.mcd2_path, sizeof psx_config.mcd2_path, "%s/card.mcd", directory);
    MCD_Init();
    assert(MCD_IsLoaded(1));
    read_card(1, 0, result);
    assert(result[0] == 'M' && result[1] == 'C');
    read_card(1, 1, result);
    assert(result[0] == 0xa0);
    assert(write_card(1, FRAME, data, 1) == 0x4e);
    MCD_Init();
    read_card(1, FRAME, result);
    assert(!result[0]);
    assert(write_card(1, FRAME, data, 0) == 0x47);
    MCD_Init();
    read_card(1, FRAME, result);
    assert(memcmp(result, data, sizeof result) == 0);
    assert(truncate(psx_config.mcd2_path, 1) == 0);
    MCD_Init();
    assert(!MCD_IsLoaded(1));
    assert(unlink(psx_config.mcd2_path) == 0 && rmdir(directory) == 0);
    puts("memory card protocol, physical callbacks, and virtual persistence passed");
    return 0;
}
