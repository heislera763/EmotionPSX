/*
 * EmotionPSX — Unified PS2 GS Indexed Texture Cache (PSMT4/PSMT8 + CSM2)
 *
 * GS Local Memory Map (16,384 × 256-byte blocks = 4 MiB):
 *   [0 .. 4095]     PS1 1024×512 CT16S VRAM (display + 15BPP + CSM2 CLUTs)
 *   [4096 .. 12287] 32 × 256-block PSMT8 (8BPP) texture page slots
 *   [12288 .. 16383] 32 × 128-block PSMT4 (4BPP) texture page slots
 *
 * When buffered/packed scanout reserves GS memory at the top of local RAM,
 * Tex_Cache_ReserveScanout() dynamically shifts 4BPP/8BPP slots around the
 * scanout hole and evicts LRU 8BPP pages cleanly.
 */
#include "gs.h"
#include "scanout.h"
#include "fast_copy.h"

uint32_t vram_gen_counter = 0;

/* Fine-grained 64×16 VRAM dirty tile grid (16 cols × 32 rows = 512 tiles).
 * 16-line vertical granularity separates framebuffers (y=0..239) from
 * CLUT tables (y>=240) so framebuffer writes don't invalidate textures. */
enum {
    DIRTY_COLS      = 16,
    DIRTY_ROWS      = 32,
    DIRTY_ROW_SHIFT = 4,

    PAGE_LOCS        = 32,    /* 16 X pages × 2 Y pages */
    PAGE_SLOTS       = 64,    /* 32 4BPP + 32 8BPP */
    PAGE8_TBP_BASE   = 4096,
    PAGE8_TBP_STRIDE = 256,   /* PSMT8 256×256 = 64 KiB = 256 blocks */
    PAGE4_TBP_BASE   = 12288,
    PAGE4_TBP_STRIDE = 128,   /* PSMT4 256×256 = 32 KiB = 128 blocks */

    PRIM_TEX_SLOTS   = 96,    /* 3 formats × 32 pages */
};

static uint32_t vram_tile_gen[DIRTY_COLS * DIRTY_ROWS];
static uint32_t page_gen[PAGE_SLOTS];
static uint8_t  page_owner[PAGE_SLOTS]; /* logical page_id + 1, or 0 if empty */

/* Dynamic scanout reservation hole */
static unsigned reserved_scanout = 0;
static unsigned packed_base_4 = 0;
static unsigned packed_slots_8 = 0;
static unsigned scanout_first = 0;

gs_prim_tex_slot_t gs_prim_tex[PRIM_TEX_SLOTS];

static inline int tex_slot_index(int tex_format, int page_x, int page_y)
{
    return (tex_format << 5) | ((page_y >> 8) << 4) | (page_x >> 6);
}

static inline int page_id_of(int page_x, int page_y)
{
    return (page_x >> 6) | ((page_y >> 8) << 4);
}

static inline int page_slot_of(int phys_page, int tex_format)
{
    return (tex_format << 5) | phys_page;
}

static inline int page_tbp0_default(int phys_page, int tex_format)
{
    return (tex_format == 0)
        ? PAGE4_TBP_BASE + phys_page * PAGE4_TBP_STRIDE
        : PAGE8_TBP_BASE + phys_page * PAGE8_TBP_STRIDE;
}

static inline uint32_t block_row_gen(unsigned row, unsigned first_col, unsigned cols)
{
    const uint32_t *r = vram_tile_gen + row * DIRTY_COLS;
    uint32_t hi = 0;
    for (unsigned i = 0; i < cols; ++i) {
        uint32_t g = r[(first_col + i) & (DIRTY_COLS - 1u)];
        if (g > hi)
            hi = g;
    }
    return hi;
}

static uint32_t region_gen(int page_x, int page_y, int hw_w)
{
    unsigned first_col = (unsigned)page_x >> 6;
    unsigned cols = (unsigned)(hw_w >> 6);
    unsigned row_base = (unsigned)page_y >> DIRTY_ROW_SHIFT;
    uint32_t hi = 0;
    for (unsigned r = 0; r < 16; ++r) {
        uint32_t g = block_row_gen((row_base + r) & (DIRTY_ROWS - 1u), first_col, cols);
        if (g > hi)
            hi = g;
    }
    return hi;
}

void Tex_Cache_DirtyRegion(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0)
        return;
    unsigned c0 = (unsigned)x >> 6;
    unsigned c1 = (unsigned)(x + w - 1) >> 6;
    unsigned r0 = (unsigned)y >> DIRTY_ROW_SHIFT;
    unsigned r1 = (unsigned)(y + h - 1) >> DIRTY_ROW_SHIFT;
    for (unsigned r = r0; r <= r1; ++r) {
        uint32_t *row = vram_tile_gen + (r & (DIRTY_ROWS - 1u)) * DIRTY_COLS;
        for (unsigned c = c0; c <= c1; ++c)
            row[c & (DIRTY_COLS - 1u)] = vram_gen_counter;
    }
}

void gs_tex_init(void)
{
    memset(vram_tile_gen, 0, sizeof(vram_tile_gen));
    memset(page_gen, 0, sizeof(page_gen));
    memset(page_owner, 0, sizeof(page_owner));
    memset(gs_prim_tex, 0, sizeof(gs_prim_tex));
}

void gs_tex_clear_all(void)
{
    memset(page_owner, 0, sizeof(page_owner));
    memset(gs_prim_tex, 0, sizeof(gs_prim_tex));
}

static void invalidate_page_prim(int page_id)
{
    gs_prim_tex[page_id].valid = 0;
    gs_prim_tex[32 + page_id].valid = 0;
    gs_prim_tex[64 + page_id].valid = 0;
}

void Tex_Cache_ReserveScanout(unsigned bytes)
{
    if (reserved_scanout == bytes)
        return;
    reserved_scanout = bytes;
    packed_base_4 = (GS_LOCAL_BYTES - bytes) / 256u - PAGE_LOCS * PAGE4_TBP_STRIDE;
    packed_slots_8 = (packed_base_4 - PAGE8_TBP_BASE) / PAGE8_TBP_STRIDE;
    scanout_first = (GS_BANK_SPLIT - bytes / 2u) / 256u;
    gs_tex_clear_all();
}

static int alloc_packed_8bpp_slot(int page_id)
{
    static uint8_t last_slot[PAGE_LOCS];
    static unsigned next_slot = 0;
    unsigned slot = last_slot[page_id];
    if (page_owner[page_slot_of((int)slot, 1)] != (uint8_t)(page_id + 1)) {
        if (next_slot >= packed_slots_8)
            next_slot = 0;
        slot = next_slot++;
        last_slot[page_id] = (uint8_t)slot;
    }
    return (int)slot;
}

static inline void copy_row_8bpp(void *dst, unsigned x, unsigned y)
{
    const uint16_t *row = psx_vram_shadow + (y & 511u) * PSX_VRAM_WIDTH;
    const uint16_t *nxt = psx_vram_shadow + ((y + 1u) & 511u) * PSX_VRAM_WIDTH;
    if (x + 128u <= PSX_VRAM_WIDTH) {
        fast_copy_256(dst, row + x, nxt + x);
    } else {
        fast_copy_128(dst, row + x, nxt + x);
        fast_copy_128((uint8_t *)dst + 128, row, nxt);
    }
}

/* Unified 4BPP / 8BPP row uploader (handles both full 256-row and partial uploads). */
static void upload_indexed_rows(int tex_format, int tbp0, int page_x, int page_y,
                                int start_row, int num_rows)
{
    const int is_8bpp = (tex_format == 1);
    const int psm = is_8bpp ? GS_PSM_8 : GS_PSM_4;
    const int qws_per_row = is_8bpp ? 16 : 8;
    const int max_chunk_rows = is_8bpp ? 60 : 120; /* <= 960 QWs, safely < GIF_BUFFER_GUARD */

    Push_GIF_Tag(GIF_TAG_LO(4, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_BITBLTBUF(0, 0, 0, tbp0, 4, psm), GS_REG_BITBLTBUF);
    Push_GIF_Data(GS_SET_TRXPOS(0, 0, 0, start_row, 0), GS_REG_TRXPOS);
    Push_GIF_Data(GS_SET_TRXREG(256, num_rows), GS_REG_TRXREG);
    Push_GIF_Data(GS_SET_TRXDIR(0), GS_REG_TRXDIR);

    int row = start_row;
    int left = num_rows;
    while (left > 0) {
        int chunk = (left > max_chunk_rows) ? max_chunk_rows : left;
        int eop = (chunk == left);
        Push_GIF_Tag(GIF_TAG_LO(chunk * qws_per_row, eop, 0, 0, GIF_FLG_IMAGE, 0), 0);
        if (is_8bpp) {
            for (int r = 0; r < chunk; ++r, ++row) {
                copy_row_8bpp(fast_gif_ptr, (unsigned)page_x, (unsigned)(page_y + row));
                fast_gif_ptr += 16;
            }
        } else {
            for (int r = 0; r < chunk; ++r, ++row) {
                const uint16_t *src = psx_vram_shadow + ((page_y + row) & 511) * PSX_VRAM_WIDTH + page_x;
                const uint16_t *nxt = psx_vram_shadow + ((page_y + row + 1) & 511) * PSX_VRAM_WIDTH + page_x;
                fast_copy_128(fast_gif_ptr, src, nxt);
                fast_gif_ptr += 8;
            }
        }
        left -= chunk;
    }
}

static int gs_tex_resolve_fast(int tex_format, int page_x, int page_y, gs_tex_binding_t *out)
{
    const int idx = tex_slot_index(tex_format, page_x, page_y);
    gs_prim_tex_slot_t *e = &gs_prim_tex[idx];
    if (__builtin_expect(!e->valid, 0))
        return 0;

    if (__builtin_expect(e->global_gen != vram_gen_counter, 0)) {
        const int hw_w = (tex_format == 0) ? 64 : (tex_format == 1) ? 128 : 256;
        if (e->page_gen != region_gen(page_x, page_y, hw_w))
            return 0;
        e->global_gen = vram_gen_counter;
    }

    out->slot = idx;
    out->is_csm2 = e->is_csm2;
    out->tbp0 = e->tbp0;
    out->was_miss = 0;
    return 1;
}

void gs_tex_resolve(int tex_format, int page_x, int page_y, gs_tex_binding_t *out)
{
    if (gs_tex_resolve_fast(tex_format, page_x, page_y, out))
        return;

    const int idx = tex_slot_index(tex_format, page_x, page_y);
    gs_prim_tex_slot_t *e = &gs_prim_tex[idx];

    /* 15BPP direct color samples CT16S VRAM directly at block 0. */
    if (tex_format >= 2) {
        gs_hires_sync_before_vram_read(page_x, page_y, 256, 256);
        e->valid = 1;
        e->is_csm2 = 0;
        e->tbp0 = 0;
        e->page_gen = region_gen(page_x, page_y, 256);
        e->global_gen = vram_gen_counter;

        out->slot = idx;
        out->is_csm2 = 0;
        out->tbp0 = 0;
        out->was_miss = 1;
        return;
    }

    const int page_id = page_id_of(page_x, page_y);
    const int phys = (reserved_scanout && tex_format == 1)
                         ? alloc_packed_8bpp_slot(page_id)
                         : page_id;
    const int slot = page_slot_of(phys, tex_format);
    int tbp0 = (reserved_scanout && tex_format == 0)
                   ? (int)(packed_base_4 + (unsigned)page_id * PAGE4_TBP_STRIDE)
                   : page_tbp0_default(phys, tex_format);
    if (reserved_scanout && (unsigned)tbp0 >= scanout_first)
        tbp0 += (int)(reserved_scanout / 256u);

    const int prev_owner = (int)page_owner[slot] - 1;
    if (prev_owner >= 0 && prev_owner != page_id)
        invalidate_page_prim(prev_owner);

    const int hw_w = (tex_format == 0) ? 64 : 128;
    const uint32_t cur_gen = region_gen(page_x, page_y, hw_w);
    const int page_dirty = (prev_owner != page_id || page_gen[slot] != cur_gen);
    int cacheable = 1;

    if (page_dirty) {
        Prim_FlushBatch();

        const uint32_t old_gen = (prev_owner == page_id) ? page_gen[slot] : 0;
        int use_partial = (old_gen != 0);
        uint16_t dirty_mask = 0;

        if (use_partial) {
            unsigned col0 = (unsigned)page_x >> 6;
            unsigned cols = (unsigned)(hw_w >> 6);
            unsigned row0 = (unsigned)page_y >> DIRTY_ROW_SHIFT;
            for (int br = 0; br < 16; ++br) {
                unsigned gr = row0 + (unsigned)br;
                if (gr >= DIRTY_ROWS)
                    break;
                if (block_row_gen(gr, col0, cols) > old_gen)
                    dirty_mask |= (uint16_t)(1u << br);
            }
            if (dirty_mask == 0xFFFFu)
                use_partial = 0;
        }

        if (!use_partial) {
            cacheable = gs_vram_readback(page_x, page_y, hw_w, 256);
            upload_indexed_rows(tex_format, tbp0, page_x, page_y, 0, 256);
        } else {
            int br = 0;
            while (br < 16) {
                if (!(dirty_mask & (1u << br))) { ++br; continue; }
                int start = br;
                while (br < 16 && (dirty_mask & (1u << br))) ++br;
                int start_row = start * 16;
                int num_rows = (br - start) * 16;
                if (!gs_vram_readback(page_x, page_y + start_row, hw_w, num_rows))
                    cacheable = 0;
                upload_indexed_rows(tex_format, tbp0, page_x, page_y, start_row, num_rows);
            }
        }

        page_gen[slot] = cur_gen;
        page_owner[slot] = cacheable ? (uint8_t)(page_id + 1) : 0;
        invalidate_page_prim(page_id);
    }

    e->valid = (uint8_t)cacheable;
    e->is_csm2 = 1;
    e->tbp0 = (uint16_t)tbp0;
    e->page_gen = cur_gen;
    e->global_gen = vram_gen_counter;

    out->slot = idx;
    out->is_csm2 = 1;
    out->tbp0 = tbp0;
    out->was_miss = page_dirty;
}
