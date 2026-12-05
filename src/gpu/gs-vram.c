/*
 * EmotionPSX — PS2 GS VRAM Transfers, Shadow Sync, Copy & Readback
 */
#include "gs.h"
#include "scanout.h"
#include <vif_codes.h>
#include <vif_registers.h>
#include <limits.h>
#include <malloc.h>
#include <stdlib.h>

#define D1_CHCR ((volatile uint32_t *)0x10009000u)
#define D1_MADR ((volatile uint32_t *)0x10009010u)
#define D1_QWC  ((volatile uint32_t *)0x10009020u)

/* Reusable 64-byte-aligned staging buffers (avoids heap churn on normal transfers) */
static unsigned __int128 image_stage[1024] __attribute__((aligned(64)));
static uint8_t readback_scratch[64 * 1024] __attribute__((aligned(64)));

/* Streaming host->GS VRAM write state */
static int vram_buf_qwc = 0;
static uint32_t vram_pend[4];
static int vram_pend_cnt = 0;

/* VRAM->CPU readback state (GP0 C0h) */
static int vram_read_x = 0, vram_read_y = 0, vram_read_w = 0, vram_read_h = 0;
static int vram_read_remaining = 0, vram_read_pixel = 0;
static uint32_t gpu_read = 0, gpu_idle_read = 0, second_readback_word = 0;

/* Diagnostic counters (exported for telemetry) */
unsigned gs_readback_completed = 0, gs_readback_failed = 0;

static inline void submit_image_qwords(const unsigned __int128 *src, unsigned qwords, int eop)
{
    Push_GIF_Tag(GIF_TAG_LO(qwords, eop, 0, 0, GIF_FLG_IMAGE, 0), 0);
    memcpy(fast_gif_ptr, src, qwords * sizeof(*src));
    fast_gif_ptr += qwords;
}

void gs_vram_start_transfer(int x, int y, int w, int h)
{
    Prim_FlushBatch();
    Push_GIF_Tag(GIF_TAG_LO(4, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_BITBLTBUF(0, 0, 0, 0, PSX_VRAM_FBW, PSX_VRAM_PSM), GS_REG_BITBLTBUF);
    Push_GIF_Data(GS_SET_TRXPOS(0, 0, x, y, 0), GS_REG_TRXPOS);
    Push_GIF_Data(GS_SET_TRXREG(w, h), GS_REG_TRXREG);
    Push_GIF_Data(GS_SET_TRXDIR(0), GS_REG_TRXDIR);
}

static void flush_vram_stage(int eop)
{
    if (vram_buf_qwc <= 0)
        return;
    submit_image_qwords(image_stage, (unsigned)vram_buf_qwc, eop);
    vram_buf_qwc = 0;
}

void gs_vram_write_word(uint32_t word)
{
    vram_pend[vram_pend_cnt++] = word;
    if (vram_pend_cnt >= 4) {
        uint64_t lo = (uint64_t)vram_pend[0] | ((uint64_t)vram_pend[1] << 32);
        uint64_t hi = (uint64_t)vram_pend[2] | ((uint64_t)vram_pend[3] << 32);
        image_stage[vram_buf_qwc++] = (unsigned __int128)lo | ((unsigned __int128)hi << 64);
        vram_pend_cnt = 0;
        if (vram_buf_qwc >= GS_IMAGE_BATCH)
            flush_vram_stage(0);
    }
}

void gs_vram_write_block(const uint32_t *data, unsigned words)
{
    while (words && vram_pend_cnt) {
        gs_vram_write_word(*data++);
        --words;
    }
    while (words >= 4) {
        unsigned count = words / 4;
        unsigned space = (unsigned)(GS_IMAGE_BATCH - vram_buf_qwc);
        if (count > space)
            count = space;
        memcpy(image_stage + vram_buf_qwc, data, count * 16u);
        vram_buf_qwc += (int)count;
        data += count * 4;
        words -= count * 4;
        if (vram_buf_qwc == GS_IMAGE_BATCH)
            flush_vram_stage(0);
    }
    while (words) {
        gs_vram_write_word(*data++);
        --words;
    }
}

void gs_vram_flush_writes(void)
{
    if (vram_pend_cnt > 0) {
        while (vram_pend_cnt < 4)
            vram_pend[vram_pend_cnt++] = 0;
        uint64_t lo = (uint64_t)vram_pend[0] | ((uint64_t)vram_pend[1] << 32);
        uint64_t hi = (uint64_t)vram_pend[2] | ((uint64_t)vram_pend[3] << 32);
        image_stage[vram_buf_qwc++] = (unsigned __int128)lo | ((unsigned __int128)hi << 64);
        vram_pend_cnt = 0;
    }
    if (vram_buf_qwc > 0)
        flush_vram_stage(1);

    Push_GIF_Tag(GIF_TAG_LO(1, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_TEXFLUSH(0), GS_REG_TEXFLUSH);
    Flush_GIF();
}

void gs_vram_discard_writes(void)
{
    Prim_FlushBatch();
    Push_GIF_Tag(GIF_TAG_LO(1, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_TRXDIR(3), GS_REG_TRXDIR);
    vram_buf_qwc = 0;
    vram_pend_cnt = 0;
}

static void upload_shadow_rect(int x, int y, int width, int height)
{
    gs_vram_start_transfer(x, y, width, height);
    unsigned remaining = (unsigned)(width * height);
    unsigned column = 0;
    const uint16_t *row = psx_vram_shadow + y * PSX_VRAM_WIDTH + x;
    while (remaining) {
        unsigned pixels = remaining < GS_IMAGE_BATCH * 8 ? remaining : GS_IMAGE_BATCH * 8;
        unsigned qwords = (pixels + 7u) / 8u;
        Push_GIF_Tag(GIF_TAG_LO(qwords, pixels == remaining, 0, 0, GIF_FLG_IMAGE, 0), 0);
        uint8_t *dst = (uint8_t *)fast_gif_ptr;
        fast_gif_ptr += qwords;

        for (unsigned left = pixels; left;) {
            unsigned span = (unsigned)width - column;
            if (span > left)
                span = left;
            memcpy(dst, row + column, span * sizeof(*row));
            dst += span * sizeof(*row);
            left -= span;
            column += span;
            if (column == (unsigned)width) {
                column = 0;
                if (left || remaining > pixels)
                    row += PSX_VRAM_WIDTH;
            }
        }
        memset(dst, 0, (qwords * 8u - pixels) * sizeof(*row));
        remaining -= pixels;
    }
}

void gs_vram_upload_shadow(int x, int y, int w, int h)
{
    if (!psx_vram_shadow || w <= 0 || h <= 0)
        return;

    /* PS1 VRAM wraps independently along X and Y. */
    for (int dy = 0; dy < h;) {
        int top = (y + dy) & (PSX_VRAM_HEIGHT - 1);
        int rows = PSX_VRAM_HEIGHT - top;
        if (rows > h - dy) rows = h - dy;
        for (int dx = 0; dx < w;) {
            int left = (x + dx) & (PSX_VRAM_WIDTH - 1);
            int cols = PSX_VRAM_WIDTH - left;
            if (cols > w - dx) cols = w - dx;
            upload_shadow_rect(left, top, cols, rows);
            dx += cols;
        }
        dy += rows;
    }
    Flush_GIF();
}

void gs_vram_upload_fast(uint32_t coords, uint32_t dims,
                         const uint32_t *data_ptr, uint32_t word_count)
{
    int x = (int)(coords & (PSX_VRAM_WIDTH - 1u));
    int y = (int)((coords >> 16) & (PSX_VRAM_HEIGHT - 1u));
    int w = (int)gpu_copy_width(dims);
    int h = (int)gpu_copy_height(dims);

    /* Masking or boundary wrapping falls back to the general GP0(A0) path. */
    if (mask_check_bit || mask_set_bit ||
        x + w > PSX_VRAM_WIDTH || y + h > PSX_VRAM_HEIGHT) {
        GPU_WriteGP0(0xA0000000u);
        GPU_WriteGP0(coords);
        GPU_WriteGP0(dims);
        for (uint32_t i = 0; i < word_count; ++i)
            GPU_WriteGP0(data_ptr[i]);
        return;
    }

    ++vram_gen_counter;
    Tex_Cache_DirtyRegion(x, y, w, h);
    gs_vram_start_transfer(x, y, w, h);

    if ((w & 1) == 0 && word_count == (uint32_t)(w * h) / 2u) {
        if (psx_vram_shadow) {
            for (int row = 0; row < h; ++row) {
                uint16_t *dst = psx_vram_shadow + (y + row) * PSX_VRAM_WIDTH + x;
                memcpy(dst, data_ptr + row * (w / 2), (size_t)w * sizeof(*dst));
            }
        }
        const uint32_t *src = data_ptr;
        unsigned rem = word_count;
        while (rem >= GS_IMAGE_BATCH * 4u) {
            Push_GIF_Tag(GIF_TAG_LO(GS_IMAGE_BATCH, 0, 0, 0, GIF_FLG_IMAGE, 0), 0);
            memcpy(fast_gif_ptr, src, GS_IMAGE_BATCH * 16u);
            fast_gif_ptr += GS_IMAGE_BATCH;
            src += GS_IMAGE_BATCH * 4u;
            rem -= GS_IMAGE_BATCH * 4u;
        }
        unsigned qwords = rem / 4u;
        unsigned tail_words = rem & 3u;
        unsigned total_qw = qwords + (tail_words != 0);
        if (total_qw) {
            Push_GIF_Tag(GIF_TAG_LO(total_qw, 1, 0, 0, GIF_FLG_IMAGE, 0), 0);
            if (qwords) {
                memcpy(fast_gif_ptr, src, qwords * 16u);
                fast_gif_ptr += qwords;
            }
            if (tail_words) {
                uint32_t tail[4] = {0, 0, 0, 0};
                memcpy(tail, src + qwords * 4u, tail_words * sizeof(uint32_t));
                memcpy(fast_gif_ptr, tail, 16u);
                fast_gif_ptr += 1;
            }
        }
        Push_GIF_Tag(GIF_TAG_LO(1, 1, 0, 0, 0, 1), GIF_REG_AD);
        Push_GIF_Data(GS_SET_TEXFLUSH(0), GS_REG_TEXFLUSH);
        gs_hires_on_vram_write(x, y, w, h);
        Flush_GIF();
        return;
    }

    /* Odd-width in-bounds unmasked upload: mirror shadow pixel-by-pixel + stream IMAGE. */
    if (psx_vram_shadow) {
        int px = x, py = y;
        for (uint32_t i = 0; i < word_count; ++i) {
            uint32_t word = data_ptr[i];
            psx_vram_shadow[py * PSX_VRAM_WIDTH + px] = (uint16_t)word;
            if (++px == x + w) { px = x; ++py; }
            if (py < y + h)
                psx_vram_shadow[py * PSX_VRAM_WIDTH + px] = (uint16_t)(word >> 16);
            if (++px == x + w) { px = x; ++py; }
        }
    }
    gs_vram_write_block(data_ptr, word_count);
    gs_vram_flush_writes();
    gs_hires_on_vram_write(x, y, w, h);
}

/* ── VIF1 PATH2 Local->Host GS VRAM Readback ─────────────────────── */

enum {
    GS_FINISH_FLAG    = 1 << 1,
    GS_FINISH_MASK    = 1 << 9,
    VIF1_FIFO_REVERSE = 1 << 23,
    VIF1_FIFO_COUNT   = 0x1F << 24,
    DMA_BUSY          = 1 << 8,
    READBACK_TIMEOUT  = 294912000 / 4,
};

static int wait_reg_masked(volatile uint32_t *reg, uint32_t mask, uint32_t target)
{
    uint32_t start = get_mips_cop_reg(0, COP0_REG_Count);
    while ((*reg & mask) != target) {
        if ((uint32_t)(get_mips_cop_reg(0, COP0_REG_Count) - start) >= READBACK_TIMEOUT)
            return 0;
    }
    return 1;
}

static int wait_gs_finish(void)
{
    uint32_t start = get_mips_cop_reg(0, COP0_REG_Count);
    while (!(*GS_REG_CSR & GS_FINISH_FLAG)) {
        if ((uint32_t)(get_mips_cop_reg(0, COP0_REG_Count) - start) >= READBACK_TIMEOUT)
            return 0;
    }
    return 1;
}

static uint16_t *gs_readback_aligned(int x, int y, int w_aligned, int h,
                                     void *buf, int buf_qwc)
{
    if (!scanout_finish_copy()) {
        ++gs_readback_failed;
        return NULL;
    }
    Flush_GIF_Sync();

    uint32_t saved_chcr = *D1_CHCR;
    if (saved_chcr & DMA_BUSY) {
        ++gs_readback_failed;
        return NULL;
    }

    struct {
        uint32_t vif[4];
        gif_qword_t gif[6];
    } __attribute__((aligned(16))) packet = {
        .vif = {
            VIF_CODE(0, 0, VIF_CMD_NOP, 0),
            VIF_CODE(MSKPATH3_IMDT(1), 0, VIF_CMD_MSKPATH3, 0),
            VIF_CODE(0, 0, VIF_CMD_FLUSHA, 0),
            VIF_CODE(DIRECT_IMDT(6), 0, VIF_CMD_DIRECT, 0),
        },
        .gif = {
            {GIF_TAG_LO(5, 1, 0, 0, 0, 1), GIF_REG_AD},
            {GS_SET_BITBLTBUF(0, PSX_VRAM_FBW, PSX_VRAM_PSM, 0, 0, PSX_VRAM_PSM), GS_REG_BITBLTBUF},
            {GS_SET_TRXPOS(x, y, 0, 0, 0), GS_REG_TRXPOS},
            {GS_SET_TRXREG(w_aligned, h), GS_REG_TRXREG},
            {0, GS_REG_FINISH},
            {GS_SET_TRXDIR(1), GS_REG_TRXDIR},
        },
    };

    unsigned saved_imr = GsGetIMR();
    GsPutIMR(saved_imr | GS_FINISH_MASK);
    *GS_REG_CSR = GS_FINISH_FLAG;
    ps2_dma_send_normal(PS2_DMA_VIF1, &packet, sizeof(packet) / 16u);
    EE_SYNCL();

    int ok = wait_reg_masked(D1_CHCR, DMA_BUSY, 0) &&
             wait_gs_finish() &&
             wait_reg_masked((volatile uint32_t *)&VIF1_STAT, VIF1_FIFO_COUNT, 0);

    uint8_t *last_byte = (uint8_t *)buf + (uint32_t)buf_qwc * 16u - 1u;
    if (ok) {
        VIF1_STAT = VIF1_FIFO_REVERSE;
        *GS_REG_BUSDIR = 1;
        SyncDCache(buf, last_byte);
        uint32_t addr = (uint32_t)(uintptr_t)buf & 0x1FFFFFFFu;
        unsigned remaining = (unsigned)buf_qwc;
        while (remaining && ok) {
            unsigned qwc = remaining > 0xFFF8u ? 0xFFF8u : remaining;
            *D1_MADR = addr;
            *D1_QWC = qwc;
            *D1_CHCR = DMA_BUSY;
            EE_SYNCL();
            ok = wait_reg_masked(D1_CHCR, DMA_BUSY, 0);
            addr += qwc * 16u;
            remaining -= qwc;
        }
    }

    if (!ok) {
        *D1_CHCR = 0;
        VIF1_FBRST = 1;
    }
    *D1_CHCR = saved_chcr;
    VIF1_STAT = 0;
    *GS_REG_BUSDIR = 0;
    *GS_REG_CSR = GS_FINISH_FLAG;
    GsPutIMR(saved_imr);
    *(volatile u128 *)VIF1_FIFO = VIF_CODE(MSKPATH3_IMDT(0), 0, VIF_CMD_MSKPATH3, 0);

    if (ok) {
        InvalidDCache(buf, last_byte);
        ++gs_readback_completed;
        return (uint16_t *)buf;
    }
    ++gs_readback_failed;
    return NULL;
}

static int readback_rect(int x, int y, int w, int h)
{
    /* VIF1 reverse DMA completes in 8-qword (64 CT16S pixel) bursts. */
    int stride = (w + 7) & ~7;
    int rows = h;
    if ((stride * rows) & 63) {
        int best = INT_MAX;
        for (int cols = 8; cols <= 64; cols *= 2) {
            int row_align = 64 / cols;
            int pw = (w + cols - 1) & -cols;
            int ph = (h + row_align - 1) & -row_align;
            if (pw * ph < best) {
                stride = pw;
                rows = ph;
                best = pw * ph;
            }
        }
    }
    int left = x + stride > PSX_VRAM_WIDTH ? PSX_VRAM_WIDTH - stride : x;
    int top = y + rows > PSX_VRAM_HEIGHT ? PSX_VRAM_HEIGHT - rows : y;
    unsigned buf_bytes = (unsigned)(stride * rows * 2);
    int buf_qwc = (int)(buf_bytes / 16u);
    unsigned alloc_bytes = (buf_bytes + 63u) & ~63u;

    void *rb_buf = readback_scratch;
    int heap_alloc = 0;
    if (alloc_bytes > sizeof(readback_scratch)) {
        rb_buf = memalign(64, alloc_bytes);
        if (!rb_buf)
            return 0;
        heap_alloc = 1;
    }

    uint16_t *pixels = gs_readback_aligned(left, top, stride, rows, rb_buf, buf_qwc);
    if (pixels) {
        for (int row = 0; row < h; ++row) {
            const uint16_t *src = pixels + (y - top + row) * stride + (x - left);
            uint16_t *dst = psx_vram_shadow + (y + row) * PSX_VRAM_WIDTH + x;
            memcpy(dst, src, (size_t)w * sizeof(*dst));
        }
    }
    int ok = (pixels != NULL);
    if (heap_alloc)
        free(rb_buf);
    return ok;
}

int gs_vram_readback(int x, int y, int w, int h)
{
    if (!psx_vram_shadow || w <= 0 || h <= 0)
        return 0;
    Prim_FlushBatch();
    gs_hires_sync_before_vram_read(x, y, w, h);
    if (fast_gif_ptr != gif_buf_base(current_buffer))
        Flush_GIF();

    for (int dy = 0; dy < h;) {
        int top = (y + dy) & (PSX_VRAM_HEIGHT - 1);
        int rows = h - dy;
        if (rows > PSX_VRAM_HEIGHT - top) rows = PSX_VRAM_HEIGHT - top;
        for (int dx = 0; dx < w;) {
            int left = (x + dx) & (PSX_VRAM_WIDTH - 1);
            int cols = w - dx;
            if (cols > PSX_VRAM_WIDTH - left) cols = PSX_VRAM_WIDTH - left;
            if (!readback_rect(left, top, cols, rows))
                return 0;
            dx += cols;
        }
        dy += rows;
    }
    return 1;
}

/* ── VRAM-to-VRAM Copy (GP0 80h..9Fh) ────────────────────────────── */

void gs_vram_copy(int sx, int sy, int dx, int dy, int w, int h)
{
    if (!psx_vram_shadow)
        return;
    ++vram_gen_counter;
    Tex_Cache_DirtyRegion(dx, dy, w, h);

    if (sx == dx && sy == dy && !mask_set_bit)
        return;

    gs_vram_readback(sx, sy, w, h);
    if (mask_check_bit && (sx != dx || sy != dy))
        gs_vram_readback(dx, dy, w, h);

    const int xmask = PSX_VRAM_WIDTH - 1;
    const int ymask = PSX_VRAM_HEIGHT - 1;
    const int straight = (sx + w <= PSX_VRAM_WIDTH) && (dx + w <= PSX_VRAM_WIDTH);
    const int separate = (sy != dy) || (sx + w <= dx) || (dx + w <= sx);
    const uint16_t force = mask_set_bit ? 0x8000u : 0u;

    /* PS1 hardware snapshots 128 halfwords per row chunk before writing back. */
    for (int row = 0; row < h; ++row) {
        const uint16_t *src = psx_vram_shadow + ((sy + row) & ymask) * PSX_VRAM_WIDTH;
        uint16_t *dst = psx_vram_shadow + ((dy + row) & ymask) * PSX_VRAM_WIDTH;
        if (!force && !mask_check_bit && straight && separate) {
            memcpy(dst + dx, src + sx, (size_t)w * sizeof(*dst));
            continue;
        }
        for (int x = 0; x < w; x += 128) {
            uint16_t group[128];
            int count = (w - x < 128) ? (w - x) : 128;
            for (int i = 0; i < count; ++i)
                group[i] = src[(sx + x + i) & xmask];
            for (int i = 0; i < count; ++i) {
                uint16_t *pixel = &dst[(dx + x + i) & xmask];
                if (!mask_check_bit || !(*pixel & 0x8000u))
                    *pixel = group[i] | force;
            }
        }
    }
    gs_vram_upload_shadow(dx, dy, w, h);
    gs_hires_on_vram_write(dx, dy, w, h);
}

/* ── VRAM->CPU Read Port (GP0 C0h + GPUREAD) ─────────────────────── */

static uint32_t readback_word(int pixel)
{
    if (!psx_vram_shadow)
        return 0;
    int x = (vram_read_x + pixel % vram_read_w) & (PSX_VRAM_WIDTH - 1);
    int y = (vram_read_y + pixel / vram_read_w) & (PSX_VRAM_HEIGHT - 1);
    uint16_t low = psx_vram_shadow[y * PSX_VRAM_WIDTH + x];
    ++pixel;
    if (pixel == vram_read_w * vram_read_h) {
        x = (x + 1) & (PSX_VRAM_WIDTH - 1);
    } else {
        x = (vram_read_x + pixel % vram_read_w) & (PSX_VRAM_WIDTH - 1);
        y = (vram_read_y + pixel / vram_read_w) & (PSX_VRAM_HEIGHT - 1);
    }
    return (uint32_t)low | ((uint32_t)psx_vram_shadow[y * PSX_VRAM_WIDTH + x] << 16);
}

void gs_vram_start_read(int x, int y, int w, int h)
{
    vram_read_x = x;
    vram_read_y = y;
    vram_read_w = w;
    vram_read_h = h;
    vram_read_remaining = (w * h + 1) / 2;
    vram_read_pixel = 0;
    gpu_stat |= 0x08000000u;

    /* Odd pixel count pads with the next horizontal halfword. */
    int pad = (w & h & 1);
    gs_vram_readback(x, y, w + pad, h);

    gpu_read = readback_word(0);
    /* SCPH-5501 01GRD/01SGR idle-read retention rules. */
    if (vram_read_remaining > 1) {
        second_readback_word = readback_word(2);
        gpu_idle_read = gpu_read;
    } else {
        gpu_idle_read = second_readback_word;
    }
}

void gs_vram_set_idle_read(uint32_t value)
{
    gpu_read = value;
    gpu_idle_read = value;
}

void gs_vram_query_info(uint32_t preserve_mask, uint32_t value)
{
    gpu_read = (gpu_read & preserve_mask) | (value & ~preserve_mask);
    gpu_idle_read = gpu_read;
}

void gs_vram_reset_read_if_idle(void)
{
    if (!vram_read_remaining)
        gpu_idle_read = gpu_read = 0;
}

int gs_vram_read_active(void)
{
    return vram_read_remaining != 0;
}

uint32_t GPU_Read(void)
{
    if (!vram_read_remaining)
        return gpu_idle_read;

    uint32_t result = gpu_read;
    vram_read_pixel += 2;
    if (--vram_read_remaining) {
        gpu_read = (vram_read_pixel == 2) ? second_readback_word : readback_word(vram_read_pixel);
    } else {
        gpu_stat &= ~(1u << 27);
    }
    return result;
}
