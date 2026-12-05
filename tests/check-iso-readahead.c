#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "iso_image.h"

enum { SECTORS = 21 };
static unsigned reads, seeks, fail_large_read, partial_before_error;

off_t __real_lseek(int fd, off_t offset, int whence);
off_t __wrap_lseek(int fd, off_t offset, int whence)
{
    ++seeks;
    return __real_lseek(fd, offset, whence);
}

ssize_t __real_read(int fd, void *data, size_t bytes);

ssize_t __wrap_read(int fd, void *data, size_t bytes)
{
    ++reads;
    if (fail_large_read && bytes > RAW_SECTOR_SIZE) {
        if (partial_before_error) {
            partial_before_error = 0;
            return __real_read(fd, data, 128);
        }
        errno = EIO;
        return -1;
    }
    return __real_read(fd, data, bytes);
}

static uint8_t image_byte(unsigned id, unsigned lba, unsigned offset)
{
    return (uint8_t)(id + 7 * lba + offset / 7);
}

static void make_image(char *path, unsigned id, unsigned size)
{
    int fd = mkstemp(path);
    assert(fd >= 0);
    for (unsigned lba = 0; lba < SECTORS; ++lba) {
        uint8_t sector[RAW_SECTOR_SIZE];
        for (unsigned i = 0; i < size; ++i)
            sector[i] = image_byte(id, lba, i);
        if (size == RAW_SECTOR_SIZE) {
            memset(sector + 1, 0xff, 10);
            sector[0] = sector[11] = 0;
            sector[15] = 2;
        }
        assert(write(fd, sector, size) == size);
    }
    assert(close(fd) == 0);
}

static void check_sector(unsigned id, unsigned lba, unsigned offset, int raw)
{
    uint8_t data[RAW_SECTOR_SIZE];
    unsigned length = raw ? RAW_SECTOR_SIZE - 12 : ISO_SECTOR_SIZE;
    assert((raw ? ISO_ReadRawData(lba, data) : ISO_ReadSector(lba, data)) == 0);
    for (unsigned i = 0; i < length; ++i) {
        unsigned location = i + offset;
        uint8_t expected = raw && location == 15 ? 2 : image_byte(id, lba, location);
        assert(data[i] == expected);
    }
}

static void check_cue_layout(void)
{
    char directory[] = "/tmp/emotionpsx-cue-XXXXXX";
    assert(mkdtemp(directory));
    char cue_path[512], data_path[512], extra_path[512];
    snprintf(cue_path, sizeof cue_path, "%s/disc.CUE", directory);
    snprintf(data_path, sizeof data_path, "%s/disc image.bin", directory);
    snprintf(extra_path, sizeof extra_path, "%s/big.bin", directory);
    FILE *data = fopen(data_path, "wb");
    assert(data);
    uint8_t raw[2352];
    for (unsigned i = 0; i < 5; ++i) {
        memset(raw, 0xab + i, i < 3 ? 2048 : 2352);
        unsigned bytes = i < 3 ? 2048 : 2352;
        assert(fwrite(raw, 1, bytes, data) == bytes);
    }
    assert(!fclose(data));
    data = fopen(extra_path, "wb");
    assert(data);
    for (unsigned i = 0; i < sizeof raw; i += 4) {
        raw[i] = 0x8d;
        raw[i + 1] = 0x27;
        raw[i + 2] = 0x32;
        raw[i + 3] = 0x53;
    }
    assert(fwrite(raw, 1, sizeof raw, data) == sizeof raw);
    assert(!fclose(data));
    FILE *cue = fopen(cue_path, "w");
    assert(cue);
    assert(fputs("\xef\xbb\xbf" "FILE \"disc image.bin\" BINARY\r\n"
                 "  TRACK 01 MODE1/2048\r\n"
                 "    INDEX 00 00:00:00\r\n"
                 "    INDEX 01 00:00:01\r\n"
                 "  TRACK 02 AUDIO\n"
                 "    PREGAP 00:00:01\n"
                 "    INDEX 00 00:00:03\n"
                 "    INDEX 01 00:00:04\n"
                 "    POSTGAP 00:00:02\n"
                 "FILE big.bin MOTOROLA\n"
                 "  TRACK 03 AUDIO\n"
                 "    INDEX 01 00:00:00", cue) >= 0);
    assert(!fclose(cue));

    uint32_t start;
    struct ISOPosition pos;
    int16_t pcm[CDDA_SECTOR_FRAMES * 2];
    assert(!ISO_Open(cue_path));
    assert(ISO_GetTrackCount() == 3 && ISO_GetSectorCount() == 8);
    assert(!ISO_GetTrackStart(2, &start) && start == 4);
    assert(!ISO_GetTrackStart(3, &start) && start == 7);
    assert(!ISO_ReadSector(0, raw) && raw[0] == 0xac && raw[2047] == 0xac);
    assert(!ISO_ReadSector(1, raw) && raw[0] == 0xad);
    assert(ISO_ReadRawData(1, raw) < 0 && ISO_ReadSector(2, raw) < 0);
    assert(!ISO_GetPosition(2, &pos) && pos.track == 2 && pos.index == 0 && pos.audio);
    assert(!ISO_ReadAudio(2, pcm));
    for (unsigned i = 0; i < sizeof pcm / sizeof *pcm; ++i) assert(!pcm[i]);
    assert(!ISO_ReadAudio(3, pcm) && pcm[0] == (int16_t)0xaeae);
    assert(!ISO_ReadAudio(4, pcm) && pcm[0] == (int16_t)0xafaf);
    assert(!ISO_GetPosition(4, &pos) && pos.track == 2 && pos.index == 1 && pos.track_start == 4);
    assert(!ISO_ReadAudio(6, pcm) && !pcm[0]);
    assert(!ISO_ReadAudio(7, pcm) && pcm[0] == (int16_t)0x8d27 && pcm[1] == 0x3253);
    assert(ISO_ReadAudio(8, pcm) < 0);
    assert(!ISO_ReadSector(0, raw) && raw[0] == 0xac); /* Reopen the earlier BIN. */

    cue = fopen(cue_path, "w");
    assert(cue && fputs("FILE missing.bin BINARY\n  TRACK 01 AUDIO\n    INDEX 01 00:00:00\n", cue) >= 0);
    assert(!fclose(cue));
    assert(ISO_Open(cue_path) < 0 && ISO_GetTrackCount() == 3);
    assert(!ISO_ReadAudio(7, pcm) && pcm[0] == (int16_t)0x8d27);
    ISO_Close();
    assert(!ISO_IsLoaded() && !ISO_GetTrackCount());
    assert(!unlink(cue_path) && !unlink(data_path) && !unlink(extra_path) && !rmdir(directory));
}

int main(void)
{
    char first[] = "/tmp/ps2-raw-first-XXXXXX";
    char next[] = "/tmp/ps2-raw-next-XXXXXX";
    char cooked[] = "/tmp/ps2-cooked-XXXXXX";
    make_image(first, 12, RAW_SECTOR_SIZE);
    make_image(next, 37, RAW_SECTOR_SIZE);
    make_image(cooked, 91, ISO_SECTOR_SIZE);

    assert(ISO_Open(first) == 0);
    reads = seeks = 0;
    check_sector(12, 2, 12, 1);
    check_sector(12, 3, 12, 1);
    check_sector(12, 4, 24, 0);
    assert(reads == 2 && seeks == 1);
    for (unsigned lba = 5; lba < SECTORS; ++lba)
        check_sector(12, lba, 12, 1);
    assert(reads == 3 && seeks == 1); /* Both sequential windows continue at the cursor. */
    ISO_Close();
    assert(ISO_Open(next) == 0);
    check_sector(37, 4, 24, 0); /* LBA 4 was cached on the previous disc. */
    check_sector(37, 19, 24, 0);
    check_sector(37, 20, 12, 1);
    uint8_t data[RAW_SECTOR_SIZE];
    assert(ISO_ReadRawData(SECTORS, data) < 0);

    assert(ISO_Open(cooked) == 0);
    check_sector(91, 0, 0, 0);
    fail_large_read = partial_before_error = 1;
    reads = seeks = 0;
    check_sector(91, 1, 0, 0);
    assert(reads == 3 && seeks == 1); /* Seek back after a partial prefetch and EIO. */
    assert(ISO_ReadRawData(1, data) < 0);
    ISO_Close();
    fail_large_read = 0;
    check_cue_layout();

    unlink(first);
    unlink(next);
    unlink(cooked);
    return 0;
}
