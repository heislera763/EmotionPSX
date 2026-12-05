/* ISO 9660 (ECMA-119) directory lookup and SYSTEM.CNF boot path parser */
#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "iso_fs.h"
#include "iso_image.h"

static struct {
    uint32_t root_lba;
    uint32_t root_size;
    int      ready;
} fs;

static inline uint32_t load_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int name_equals_iso(const char *iso_name, size_t iso_len,
                           const char *target, size_t target_len)
{
    if (iso_len >= 2u && iso_name[iso_len - 2u] == ';' && iso_name[iso_len - 1u] == '1')
        iso_len -= 2u;
    if (target_len >= 2u && target[target_len - 2u] == ';' && target[target_len - 1u] == '1')
        target_len -= 2u;
    if (iso_len > 0u && iso_name[iso_len - 1u] == '.')
        --iso_len;
    if (iso_len != target_len)
        return 0;
    for (size_t i = 0; i < iso_len; ++i) {
        if (toupper((unsigned char)iso_name[i]) != toupper((unsigned char)target[i]))
            return 0;
    }
    return 1;
}

int ISOFS_Init(void)
{
    uint8_t pvd[ISO_SECTOR_SIZE];
    memset(&fs, 0, sizeof fs);

    if (!ISO_IsLoaded())
        return -1;
    if (ISO_ReadSector(16u, pvd) < 0)
        return -2;
    if (pvd[0] != 0x01u || memcmp(pvd + 1, "CD001", 5) != 0)
        return -3;

    char vol[33];
    memcpy(vol, pvd + 40, 32);
    vol[32] = '\0';
    for (int i = 31; i >= 0 && vol[i] == ' '; --i)
        vol[i] = '\0';

    const uint8_t *root = pvd + 156;
    fs.root_lba  = load_le32(root + 2);
    fs.root_size = load_le32(root + 10);
    fs.ready     = 1;

    printf("[ISOFS] Primary Volume Descriptor found at LBA 16\n");
    printf("[ISOFS] Volume ID: \"%s\"\n", vol);
    printf("[ISOFS] Root directory: LBA %" PRIu32 ", size %" PRIu32 " bytes\n",
           fs.root_lba, fs.root_size);
    return 0;
}

static int lookup_entry(uint32_t dir_lba, uint32_t dir_bytes,
                        const char *name, size_t len, int want_dir,
                        uint32_t *out_lba, uint32_t *out_size)
{
    uint8_t sector[ISO_SECTOR_SIZE];
    while (dir_bytes > 0u) {
        if (ISO_ReadSector(dir_lba++, sector) < 0)
            return -1;
        uint32_t limit = dir_bytes < ISO_SECTOR_SIZE ? dir_bytes : ISO_SECTOR_SIZE;
        for (uint32_t pos = 0; pos < limit; ) {
            const uint8_t *rec = sector + pos;
            uint32_t rec_len = rec[0];
            if (!rec_len)
                break;
            if (rec_len > limit - pos || rec_len < 34u || rec[32] > rec_len - 33u)
                return -1;
            int is_dir = (rec[25] & 2u) != 0u;
            if (is_dir == want_dir &&
                name_equals_iso((const char *)rec + 33, rec[32], name, len)) {
                *out_lba  = load_le32(rec + 2);
                *out_size = load_le32(rec + 10);
                return 0;
            }
            pos += rec_len;
        }
        dir_bytes -= limit;
    }
    return -1;
}

int ISOFS_FindFile(const char *name, uint32_t *lba_out, uint32_t *size_out)
{
    if (!fs.ready || !name)
        return -1;
    uint32_t lba = fs.root_lba;
    uint32_t size = fs.root_size;

    while (*name) {
        name += strspn(name, "/\\");
        size_t seg = strcspn(name, "/\\");
        if (!seg)
            return -1;
        int is_dir = name[seg] != '\0';
        if (lookup_entry(lba, size, name, seg, is_dir, &lba, &size) < 0)
            return -1;
        if (!is_dir) {
            *lba_out = lba;
            *size_out = size;
            return 0;
        }
        name += seg;
    }
    return -1;
}

int ISOFS_ReadFile(uint32_t file_lba, uint32_t file_size,
                   uint8_t *buf, uint32_t buf_size)
{
    if (!fs.ready)
        return -1;
    uint32_t want = file_size < buf_size ? file_size : buf_size;
    uint32_t sectors = (want + ISO_SECTOR_SIZE - 1u) / ISO_SECTOR_SIZE;
    uint32_t done = 0;

    for (uint32_t s = 0; s < sectors; ++s) {
        uint8_t sector[ISO_SECTOR_SIZE];
        if (ISO_ReadSector(file_lba + s, sector) < 0)
            return done ? (int)done : -1;
        uint32_t chunk = want - done;
        if (chunk > ISO_SECTOR_SIZE)
            chunk = ISO_SECTOR_SIZE;
        memcpy(buf + done, sector, chunk);
        done += chunk;
    }
    return (int)done;
}

int ISOFS_ReadBootPath(char *boot_path, size_t max_len)
{
    uint32_t cnf_lba = 0, cnf_size = 0;
    if (ISOFS_FindFile("SYSTEM.CNF", &cnf_lba, &cnf_size) < 0)
        return -1;
    if (cnf_size > ISO_SECTOR_SIZE)
        cnf_size = ISO_SECTOR_SIZE;

    uint8_t raw[ISO_SECTOR_SIZE];
    int got = ISOFS_ReadFile(cnf_lba, cnf_size, raw, sizeof raw);
    if (got < 0)
        return -2;
    if ((size_t)got >= sizeof raw)
        got = (int)(sizeof raw - 1u);
    raw[got] = '\0';

    const char *p = (const char *)raw;
    boot_path[0] = '\0';
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            ++p;
        if (strncasecmp(p, "BOOT", 4) == 0) {
            p += 4;
            while (*p == ' ' || *p == '\t') ++p;
            if (*p == '=') ++p;
            while (*p == ' ' || *p == '\t') ++p;
            if (strncasecmp(p, "cdrom", 5) == 0) {
                p += 5;
                if (*p >= '0' && *p <= '9') ++p;
                if (*p == ':') ++p;
                if (*p == '\\' || *p == '/') ++p;
            }
            size_t n = 0;
            while (*p && *p != '\r' && *p != '\n' && n + 1u < max_len) {
                boot_path[n++] = (*p == '\\') ? '/' : *p;
                ++p;
            }
            while (n > 0u && (boot_path[n - 1u] == ' ' || boot_path[n - 1u] == '\t'))
                --n;
            boot_path[n] = '\0';
            return 0;
        }
        while (*p && *p != '\n')
            ++p;
    }
    return -3;
}
