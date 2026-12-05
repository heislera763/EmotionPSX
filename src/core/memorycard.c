/*
 * EmotionPSX — PS1 Serial Memory Card Controller
 *
 * Implements the 128 KiB PS1 memory card SIO protocol (Read 0x52, Write 0x57,
 * GetID 0x53) backed either by an in-memory/file image or a physical/virtual
 * page backend (struct MCDBackend).
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#ifdef EE_GAME_RUNNER
#include "launch-config.h"
#endif
#include "memorycard.h"
#include "config.h"
#include "scheduler.h"

enum {
    MCD_FLAG_WRITE_ERR = 0x04u,
    MCD_FLAG_FRESH     = 0x08u,
    MCD_STATUS_GOOD    = 0x47u,
    MCD_STATUS_BAD_CHK = 0x4Eu,
    MCD_STATUS_BAD_SEC = 0xFFu,
};

typedef enum {
    ST_IDLE = 0,
    ST_CMD,
    ST_ID1,
    ST_ID2,
    ST_ADDR_HI,
    ST_ADDR_LO,
    ST_RD_ACK1,
    ST_RD_ACK2,
    ST_RD_CONFIRM_HI,
    ST_RD_CONFIRM_LO,
    ST_RD_PAYLOAD,
    ST_RD_CHECKSUM,
    ST_RD_END,
    ST_WR_PAYLOAD,
    ST_WR_CHECKSUM,
    ST_WR_ACK1,
    ST_WR_ACK2,
    ST_WR_END,
    ST_GETID_ACK1,
    ST_GETID_ACK2,
    ST_GETID_BYTES,
} mcd_state_t;

typedef struct {
    uint8_t                  image[MCD_SIZE];
    uint8_t                  io_buf[MCD_SECTOR_SIZE];
    const struct MCDBackend *backend;
    uint64_t                 next_probe_cycle;
    mcd_state_t              state;
    uint16_t                 frame;
    uint8_t                  command;
    uint8_t                  flag;
    uint8_t                  xor_acc;
    uint8_t                  write_rc;
    uint16_t                 pos;
    int                      present;
#if GAME_USB_TRACE
    unsigned                 file_writes;
    unsigned                 last_written_frame;
#endif
} mcd_slot_t;

static mcd_slot_t mcd_slots[2];

static uint8_t frame_xor(const uint8_t *buf)
{
    uint8_t acc = 0;
    for (int i = 0; i < MCD_SECTOR_SIZE; ++i)
        acc ^= buf[i];
    return acc;
}

static void mark_detached(mcd_slot_t *c)
{
    c->present = 0;
    c->next_probe_cycle = global_cycles + (PSX_CPU_FREQ / 2u);
}

static void format_blank_image(uint8_t *img)
{
    memset(img, 0, MCD_SIZE);

    /* Frame 0: card header ("MC" + XOR checksum in byte 0x7F) */
    img[0] = 'M';
    img[1] = 'C';
    img[0x7F] = (uint8_t)('M' ^ 'C');

    /* Frames 1..15: 15 free directory slots */
    for (int f = 1; f <= 15; ++f) {
        uint8_t *p = img + f * MCD_SECTOR_SIZE;
        p[0] = 0xA0u;
        p[0x7F] = frame_xor(p);
    }

    /* Frames 16..35: empty broken-sector table */
    for (int f = 16; f <= 35; ++f) {
        uint8_t *p = img + f * MCD_SECTOR_SIZE;
        p[0] = p[1] = p[2] = p[3] = 0xFFu;
        p[0x7F] = frame_xor(p);
    }

    /* Frames 36..62: reserved 0xFF fill; frame 63 stays zeroed */
    memset(img + 36 * MCD_SECTOR_SIZE, 0xFF, 27 * MCD_SECTOR_SIZE);
}

static int persist_file_frame(int slot, uint16_t frame, const uint8_t *buf)
{
    const char *path = (slot == 0) ? psx_config.mcd1_path : psx_config.mcd2_path;
    const unsigned off = (unsigned)frame * MCD_SECTOR_SIZE;
    FILE *fp = fopen(path, "r+b");
    int ok = 0;

    if (fp) {
        ok = (fseek(fp, (long)off, SEEK_SET) == 0) &&
             (fwrite(buf, 1u, MCD_SECTOR_SIZE, fp) == MCD_SECTOR_SIZE);
    } else if (errno == ENOENT) {
        fp = fopen(path, "wb");
        if (!fp)
            return -1;
        unsigned tail = off + MCD_SECTOR_SIZE;
        ok = (fwrite(mcd_slots[slot].image, 1u, off, fp) == off) &&
             (fwrite(buf, 1u, MCD_SECTOR_SIZE, fp) == MCD_SECTOR_SIZE) &&
             (fwrite(mcd_slots[slot].image + tail, 1u, MCD_SIZE - tail, fp) == MCD_SIZE - tail);
    } else {
        return -1;
    }

    if (fclose(fp) != 0 || !ok)
        return -1;

#if GAME_USB_TRACE
    mcd_slots[slot].file_writes++;
    mcd_slots[slot].last_written_frame = frame;
#endif
    memcpy(mcd_slots[slot].image + off, buf, MCD_SECTOR_SIZE);
    return 0;
}

#if GAME_USB_TRACE
void MCD_GetFileWrites(unsigned slot, unsigned *count, unsigned *last_sector)
{
    *count = mcd_slots[slot].file_writes;
    *last_sector = mcd_slots[slot].last_written_frame;
}
#endif

void MCD_SetBackend(unsigned slot, const struct MCDBackend *backend)
{
    if (slot >= 2u)
        return;
    mcd_slot_t *c = &mcd_slots[slot];
    c->backend = (backend && backend->read) ? backend : NULL;
    c->present = 0;
    c->next_probe_cycle = 0;
    c->flag = MCD_FLAG_FRESH;
    c->state = ST_IDLE;
}

void MCD_Init(void)
{
    for (int s = 0; s < 2; ++s) {
        mcd_slot_t *c = &mcd_slots[s];
        c->state = ST_IDLE;
        c->flag = MCD_FLAG_FRESH;
        c->present = 0;
        c->next_probe_cycle = 0;
#if GAME_USB_TRACE
        c->file_writes = 0;
        c->last_written_frame = 0;
#endif
        if (c->backend)
            continue;

        const char *path = (s == 0) ? psx_config.mcd1_path : psx_config.mcd2_path;
        if (!path || !path[0])
            continue;

        FILE *fp = fopen(path, "rb");
        if (!fp) {
            if (errno != ENOENT)
                continue;
            format_blank_image(c->image);
            fp = fopen(path, "wb");
            if (!fp)
                continue;
            size_t n = fwrite(c->image, 1u, MCD_SIZE, fp);
            if (fclose(fp) == 0 && n == MCD_SIZE) {
                c->present = 1;
                printf("[MCD] Created raw card %d: %s\n", s + 1, path);
            }
            continue;
        }

        size_t got = fread(c->image, 1u, MCD_SIZE, fp);
        int exact = (got == MCD_SIZE && fgetc(fp) == EOF && !ferror(fp));
        fclose(fp);
        if (exact) {
            c->present = 1;
            printf("[MCD] Mounted raw card %d: %s\n", s + 1, path);
        } else {
            printf("[MCD] Invalid 128 KiB card %d: %s\n", s + 1, path);
        }
    }
}

void MCD_Reset(int slot)
{
    if (slot >= 0 && slot < 2)
        mcd_slots[slot].state = ST_IDLE;
}

int MCD_IsIdle(int slot)
{
    return (slot < 0 || slot >= 2) ? 1 : (mcd_slots[slot].state == ST_IDLE);
}

int MCD_IsLoaded(int slot)
{
    return (slot >= 0 && slot < 2) ? mcd_slots[slot].present : 0;
}

int MCD_GetPhase(int slot)
{
    return (slot >= 0 && slot < 2) ? (int)mcd_slots[slot].state : -1;
}

int MCD_InReadDataPhase(int slot)
{
    if (slot < 0 || slot >= 2)
        return 0;
    mcd_state_t st = mcd_slots[slot].state;
    return st == ST_RD_PAYLOAD || st == ST_RD_CHECKSUM || st == ST_RD_END;
}

uint8_t MCD_Tick(int slot, uint8_t tx)
{
    if (slot < 0 || slot >= 2)
        return 0xFFu;

    mcd_slot_t *c = &mcd_slots[slot];
    const struct MCDBackend *be = c->backend;

    if (be && !c->present && c->state == ST_IDLE && tx == 0x81u &&
        global_cycles >= c->next_probe_cycle) {
        c->present = (be->read((unsigned)slot, 0u, c->io_buf) == 0);
        if (!c->present)
            mark_detached(c);
    }
    if (!c->present)
        return 0xFFu;

    uint8_t rx = 0xFFu;
    switch (c->state) {
    case ST_IDLE:
        if (tx == 0x81u)
            c->state = ST_CMD;
        break;

    case ST_CMD:
        rx = c->flag;
        c->command = tx;
        c->state = (tx == 0x52u || tx == 0x57u || tx == 0x53u) ? ST_ID1 : ST_IDLE;
        break;

    case ST_ID1:
        rx = 0x5Au;
        c->state = ST_ID2;
        break;

    case ST_ID2:
        rx = 0x5Du;
        c->state = (c->command == 0x53u) ? ST_GETID_ACK1 : ST_ADDR_HI;
        break;

    case ST_ADDR_HI:
        rx = 0x00u;
        c->frame = (uint16_t)((uint16_t)tx << 8);
        c->state = ST_ADDR_LO;
        break;

    case ST_ADDR_LO:
        c->frame |= tx;
        rx = (uint8_t)(c->frame >> 8);
        c->xor_acc = (uint8_t)((c->frame >> 8) ^ (c->frame & 0xFFu));
        c->pos = 0;
        c->state = (c->command == 0x52u) ? ST_RD_ACK1 : ST_WR_PAYLOAD;
        break;

    /* Read transaction */
    case ST_RD_ACK1:
        rx = 0x5Cu;
        c->state = ST_RD_ACK2;
        break;

    case ST_RD_ACK2:
        rx = 0x5Du;
        if (c->frame >= MCD_NUM_SECTORS) {
            c->frame = 0xFFFFu;
            c->state = ST_RD_CONFIRM_HI;
        } else if (be && be->read((unsigned)slot, c->frame, c->io_buf) != 0) {
            mark_detached(c);
            c->flag |= MCD_FLAG_FRESH;
            c->state = ST_IDLE;
            rx = 0xFFu;
        } else {
            c->state = ST_RD_CONFIRM_HI;
        }
        break;

    case ST_RD_CONFIRM_HI:
        rx = (uint8_t)(c->frame >> 8);
        c->state = ST_RD_CONFIRM_LO;
        break;

    case ST_RD_CONFIRM_LO:
        rx = (uint8_t)(c->frame & 0xFFu);
        c->state = (c->frame >= MCD_NUM_SECTORS) ? ST_IDLE : ST_RD_PAYLOAD;
        break;

    case ST_RD_PAYLOAD: {
        uint32_t off = (uint32_t)c->frame * MCD_SECTOR_SIZE + c->pos;
        rx = be ? c->io_buf[c->pos] : c->image[off];
        c->xor_acc ^= rx;
        if (++c->pos >= MCD_SECTOR_SIZE)
            c->state = ST_RD_CHECKSUM;
        break;
    }

    case ST_RD_CHECKSUM:
        rx = c->xor_acc;
        c->state = ST_RD_END;
        break;

    case ST_RD_END:
        rx = MCD_STATUS_GOOD;
        c->state = ST_IDLE;
        break;

    /* Write transaction */
    case ST_WR_PAYLOAD:
        rx = c->pos ? c->io_buf[c->pos - 1u] : (uint8_t)(c->frame & 0xFFu);
        c->io_buf[c->pos] = tx;
        c->xor_acc ^= tx;
        if (++c->pos >= MCD_SECTOR_SIZE)
            c->state = ST_WR_CHECKSUM;
        break;

    case ST_WR_CHECKSUM: {
        c->write_rc = MCD_STATUS_BAD_SEC;
        if (c->frame < MCD_NUM_SECTORS) {
            if (tx != c->xor_acc) {
                c->write_rc = MCD_STATUS_BAD_CHK;
            } else {
                int rc = be ? (be->write ? be->write((unsigned)slot, c->frame, c->io_buf) : -1)
                            : persist_file_frame(slot, c->frame, c->io_buf);
                if (rc == 0)
                    c->write_rc = MCD_STATUS_GOOD;
            }
        }
        if (c->write_rc == MCD_STATUS_GOOD)
            c->flag &= (uint8_t)~(MCD_FLAG_FRESH | MCD_FLAG_WRITE_ERR);
        else
            c->flag |= MCD_FLAG_WRITE_ERR;
        rx = c->io_buf[MCD_SECTOR_SIZE - 1];
        c->state = ST_WR_ACK1;
        break;
    }

    case ST_WR_ACK1:
        rx = 0x5Cu;
        c->state = ST_WR_ACK2;
        break;

    case ST_WR_ACK2:
        rx = 0x5Du;
        c->state = ST_WR_END;
        break;

    case ST_WR_END:
        rx = c->write_rc;
        c->state = ST_IDLE;
        break;

    /* GetID transaction */
    case ST_GETID_ACK1:
        rx = 0x5Cu;
        c->state = ST_GETID_ACK2;
        break;

    case ST_GETID_ACK2:
        rx = 0x5Du;
        c->pos = 0;
        c->state = ST_GETID_BYTES;
        break;

    case ST_GETID_BYTES: {
        static const uint8_t card_id[4] = { 0x04u, 0x00u, 0x00u, 0x80u };
        rx = card_id[c->pos];
        if (++c->pos >= 4u)
            c->state = ST_IDLE;
        break;
    }
    }

    return rx;
}
