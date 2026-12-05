/*
 * EmotionPSX — Unified Zero-Copy PS1 GP0 -> PS2 GS Primitive Renderer
 *
 * Writes REGLIST register streams directly into the active GIF DMA buffer
 * with zero intermediate vertex-buffer copies:
 *   - Triangles (PRIM=3): NREG = 4 / 6 / 7 / 9
 *   - Quads     (PRIM=4, TRIANGLE_STRIP + XYZ3 strip-reset): NREG = 5 / 8 / 9 / 12
 *   - Sprites   (PRIM=6): NREG = 3 / 5
 */
#include "gs.h"
#include "scanout.h"
#include "fast_copy.h"

enum { FLAT_ALPHA = 0x40 };

gs_state_t gs_state = {0, 0, 0, 0, ~0ULL, 0, 0, -1, -1};

static int gs_per_pixel_blend = -1;
static int draw_band_y = 0;

/* Resident GS hardware CLUT tracking (CSM2) */
static uint64_t loaded_clut = 0;
static unsigned loaded_entries = 0;

/* ── Zero-Copy In-Place REGLIST Batch State ──────────────────────── */
enum {
    BK_NONE = 0,
    BK_TRI_FLAT,
    BK_TRI_GOURAUD,
    BK_TRI_TEX_FLAT,
    BK_TRI_TEX_GOURAUD,
    BK_QUAD_FLAT,
    BK_QUAD_GOURAUD,
    BK_QUAD_TEX_FLAT,
    BK_QUAD_TEX_GOURAUD,
    BK_SPRITE_FLAT,
    BK_SPRITE_TEX,
};

typedef struct {
    uint8_t  nreg;
    uint16_t prim_base;
    uint64_t regs;
} batch_desc_t;

static const batch_desc_t batch_descs[] = {
    [BK_TRI_FLAT] = {
        4, GIF_PRIM_TRIANGLE,
        GS_REGS4(GIF_REG_RGBAQ, GIF_REG_XYZ2, GIF_REG_XYZ2, GIF_REG_XYZ2)
    },
    [BK_TRI_GOURAUD] = {
        6, GIF_PRIM_TRIANGLE | (1u << 3),
        GS_REGS6(GIF_REG_RGBAQ, GIF_REG_XYZ2,
                 GIF_REG_RGBAQ, GIF_REG_XYZ2,
                 GIF_REG_RGBAQ, GIF_REG_XYZ2)
    },
    [BK_TRI_TEX_FLAT] = {
        7, GIF_PRIM_TRIANGLE | (1u << 4) | (1u << 8),
        GS_REGS7(GIF_REG_RGBAQ,
                 GIF_REG_UV, GIF_REG_XYZ2,
                 GIF_REG_UV, GIF_REG_XYZ2,
                 GIF_REG_UV, GIF_REG_XYZ2)
    },
    [BK_TRI_TEX_GOURAUD] = {
        9, GIF_PRIM_TRIANGLE | (1u << 3) | (1u << 4) | (1u << 8),
        GS_REGS9(GIF_REG_UV, GIF_REG_RGBAQ, GIF_REG_XYZ2,
                 GIF_REG_UV, GIF_REG_RGBAQ, GIF_REG_XYZ2,
                 GIF_REG_UV, GIF_REG_RGBAQ, GIF_REG_XYZ2)
    },
    [BK_QUAD_FLAT] = {
        5, GIF_PRIM_TRIANGLE_STRIP,
        GS_REGS5(GIF_REG_RGBAQ, GIF_REG_XYZ3, GIF_REG_XYZ3, GIF_REG_XYZ2, GIF_REG_XYZ2)
    },
    [BK_QUAD_GOURAUD] = {
        8, GIF_PRIM_TRIANGLE_STRIP | (1u << 3),
        GS_REGS8(GIF_REG_RGBAQ, GIF_REG_XYZ3,
                 GIF_REG_RGBAQ, GIF_REG_XYZ3,
                 GIF_REG_RGBAQ, GIF_REG_XYZ2,
                 GIF_REG_RGBAQ, GIF_REG_XYZ2)
    },
    [BK_QUAD_TEX_FLAT] = {
        9, GIF_PRIM_TRIANGLE_STRIP | (1u << 4) | (1u << 8),
        GS_REGS9(GIF_REG_RGBAQ,
                 GIF_REG_UV, GIF_REG_XYZ3,
                 GIF_REG_UV, GIF_REG_XYZ3,
                 GIF_REG_UV, GIF_REG_XYZ2,
                 GIF_REG_UV, GIF_REG_XYZ2)
    },
    [BK_QUAD_TEX_GOURAUD] = {
        12, GIF_PRIM_TRIANGLE_STRIP | (1u << 3) | (1u << 4) | (1u << 8),
        GS_REGS12(GIF_REG_UV, GIF_REG_RGBAQ, GIF_REG_XYZ3,
                  GIF_REG_UV, GIF_REG_RGBAQ, GIF_REG_XYZ3,
                  GIF_REG_UV, GIF_REG_RGBAQ, GIF_REG_XYZ2,
                  GIF_REG_UV, GIF_REG_RGBAQ, GIF_REG_XYZ2)
    },
    [BK_SPRITE_FLAT] = {
        3, GIF_PRIM_SPRITE,
        GS_REGS3(GIF_REG_RGBAQ, GIF_REG_XYZ2, GIF_REG_XYZ2)
    },
    [BK_SPRITE_TEX] = {
        5, GIF_PRIM_SPRITE | (1u << 4) | (1u << 8),
        GS_REGS5(GIF_REG_RGBAQ, GIF_REG_UV, GIF_REG_XYZ2, GIF_REG_UV, GIF_REG_XYZ2)
    },
};

/* 2 KiB L1-resident staging buffer for active REGLIST batch: avoids backward
 * tag_ptr patches in UCAB and streams 100% monotonically sequential 128-bit sq
 * bursts into the write-combining GIF ring. */
enum { BATCH_STAGE_QWORDS = 32 };
#ifdef _EE
/* Place 512-byte staging buffer in zero-wait EE Scratchpad (0x70001000..0x700011FF):
 * zero L1 D-cache pollution, zero backward tag_ptr writes in UCAB, and small 32-qword
 * bursts overlap UCAB RDRAM draining with polygon unpacking instead of stalling! */
_Static_assert(sizeof(R3000CPU) <= 0x1000u, "R3000CPU overlaps EE SPR batch_stage");
#define batch_stage ((gif_qword_t *)(uintptr_t)0x70001000u)
#else
static gif_qword_t batch_stage[BATCH_STAGE_QWORDS] __attribute__((aligned(64)));
#endif

/* key == 0 whenever batch is inactive (valid kind is 1..10). */
static struct {
    uint32_t     key;
    uint32_t     loops;
    uint64_t     texclut;
    uint64_t    *reg_ptr;
    uint64_t    *reg_limit;
    uint64_t     regs_field;
    uint8_t      nreg;
} gs_batch;

static inline uint32_t make_batch_key(uint8_t kind, int cmd_key, int tex_slot)
{
    return (uint32_t)kind | ((uint32_t)cmd_key << 4) | ((uint32_t)(tex_slot + 1) << 12);
}

static __attribute__((noinline)) void batch_flush_slow(void)
{
    gs_batch.key = 0;
    if (!gs_batch.loops)
        return;
    if (gs_batch.loops & gs_batch.nreg & 1u)
        *gs_batch.reg_ptr++ = 0;
    batch_stage[0].d0 =
        GIF_TAG_LO(gs_batch.loops, 1, 0, 0, GIF_FLG_REGLIST, gs_batch.nreg);
    batch_stage[0].d1 = gs_batch.regs_field;
    unsigned qwc = (unsigned)((gif_qword_t *)gs_batch.reg_ptr - batch_stage);
    uint8_t *dst = (uint8_t *)fast_gif_ptr;
    const uint8_t *src = (const uint8_t *)batch_stage;
    unsigned rem = qwc;
#ifdef _EE
    while (rem >= 4u) {
        ee_copy_64(dst, src);
        dst += 64;
        src += 64;
        rem -= 4u;
    }
    while (rem--) {
        __asm__ volatile(
            "lq $12, 0(%[s])\n"
            "sq $12, 0(%[d])\n"
            : : [d] "r"(dst), [s] "r"(src) : "$12", "memory"
        );
        dst += 16;
        src += 16;
    }
#else
    memcpy(dst, src, (size_t)rem * 16u);
#endif
    fast_gif_ptr += qwc;
}

static inline void batch_flush_inline(void)
{
    if (gs_batch.key)
        batch_flush_slow();
}

int gs_batch_is_active(void)
{
    return gs_batch.key != 0;
}

void Prim_FlushBatch(void)
{
    batch_flush_inline();
}

void gs_invalidate_state(void)
{
    batch_flush_inline();
    gs_per_pixel_blend = -1;
    gs_state.valid = 0;
    gs_state.last_cmd_key = -1;
    gs_state.last_tex_slot = -1;
}

void gs_invalidate_cmd_key(void)
{
    gs_state.last_cmd_key = -1;
    gs_state.last_tex_slot = -1;
}

void gs_clear_clut_cache(void)
{
    batch_flush_inline();
    Push_GIF_Tag(GIF_TAG_LO(1, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(0, GS_REG_TEXFLUSH);
    loaded_entries = 0;
    gs_tex_clear_all();
    gs_invalidate_state();
}

/* ── Packing Helpers ─────────────────────────────────────────────── */
static inline void gif_qpush(gif_qword_t **qp, uint64_t d0, uint64_t d1)
{
    gif_qword_t *q = *qp;
    *(unsigned __int128 *)q = ((unsigned __int128)d1 << 64) | (unsigned __int128)d0;
    *qp = q + 1;
}

static inline uint64_t pack_psx_uv(uint32_t uv)
{
    return ((uint64_t)(uv & 0xFFu) << 4) | ((uint64_t)(uv & 0xFF00u) << 12);
}

static inline uint64_t pack_direct_uv(uint32_t uv)
{
    uint32_t u = gs_apply_tex_win_u(uv & 0xFFu) + (uint32_t)tex_page_x;
    uint32_t v = gs_apply_tex_win_v((uv >> 8) & 0xFFu) + (uint32_t)tex_page_y;
    return GS_SET_UV(u << 4, v << 4);
}

static inline uint64_t pack_psx_xyz(uint32_t xy, int32_t ox, int32_t oy)
{
    uint32_t gx = (uint32_t)(((int32_t)(xy << 21) >> 21) + ox) << 4;
    uint32_t gy = (uint32_t)(((int32_t)(xy << 5) >> 21) + oy) << 4;
    return (uint64_t)(gx & 0xFFFFu) | ((uint64_t)(gy & 0xFFFFu) << 16);
}

static inline uint64_t pack_hires_xyz(uint32_t xy, int32_t ox_rel, int32_t oy_rel,
                                      int32_t sx_fp4, int32_t sy_fp4)
{
    int32_t px = ((int32_t)(xy << 21) >> 21) + ox_rel;
    int32_t py = ((int32_t)(xy << 5) >> 21) + oy_rel;
    return (uint64_t)hires_coord_fp4(px, sx_fp4) |
           ((uint64_t)hires_coord_fp4(py, sy_fp4) << 16);
}

static inline uint64_t pack_psx_rgbaq_tex(uint32_t c)
{
    return (uint64_t)(c & 0xFFFFFFu) | 0x3F80000080000000ULL;
}

static inline uint64_t pack_psx_rgbaq_flat(uint32_t c)
{
    return (uint64_t)(c & 0xFFFFFFu) | ((uint64_t)FLAT_ALPHA << 24) | 0x3F80000000000000ULL;
}

static inline uint64_t texture_palette_load(uint64_t tex0, uint64_t clut, int format)
{
    const uint64_t load = 1ULL << 61;
    if (!(tex0 & load))
        return tex0;
    unsigned entries = (format == 0) ? 16u : 256u;
    if (loaded_clut == clut && entries <= loaded_entries)
        return tex0 & ~load;
    loaded_clut = clut;
    loaded_entries = entries;
    return tex0;
}

/* ── Compact 4-Arg Cold GS State Diff ────────────────────────────── */
static __attribute__((noinline, cold)) void gs_emit_state_cold(
    int cmd_key, const gs_tex_binding_t *tex, uint64_t want_texclut, uint64_t prim_reg)
{
    const int is_raw_tex    = (cmd_key & 1) != 0;
    const int use_dither    = (cmd_key & 2) != 0;
    const int is_semi_trans = (cmd_key & 4) != 0;
    const int is_textured   = (cmd_key & 32) != 0;
    const uint64_t want_alpha = is_semi_trans ? gs_alpha_reg(semi_trans_mode) : 0;
    const uint64_t want_test =
        is_textured ? (1ULL | (6ULL << 1) | cached_base_test) : 0;
    const uint64_t want_clamp =
        is_textured ? (tex->is_csm2 ? gs_tex_win_clamp() : GS_SET_CLAMP(0, 0, 0, 0, 0, 0)) : 0;
    uint64_t want_tex0 = 0;
    int need_texflush = 0;

    if (is_textured) {
        if (tex->is_csm2) {
            int psm = (tex_page_format == 0) ? GS_PSM_4 : GS_PSM_8;
            want_tex0 = GS_SET_TEX0(tex->tbp0, 4, psm, 8, 8,
                                    1, is_raw_tex ? 1 : 0,
                                    0, PSX_VRAM_PSM, 1, 0, 1);
            need_texflush = tex->was_miss;
        } else {
            want_tex0 = GS_SET_TEX0(0, PSX_VRAM_FBW, PSX_VRAM_PSM, 10, 9,
                                    1, is_raw_tex ? 1 : 0,
                                    0, 0, 0, 0, 0);
        }
    }

    const int emit_dthe    = !gs_state.valid || gs_state.dthe != use_dither;
    const int emit_alpha   = is_semi_trans && (!gs_state.valid || gs_state.alpha != want_alpha);
    const int emit_test    = is_textured && (!gs_state.valid || gs_state.test != want_test);
    const int emit_clamp   = is_textured && (!gs_state.valid || gs_state.clamp != want_clamp);
    const int emit_texclut = is_textured && tex->is_csm2 &&
                             (!gs_state.valid || gs_state.texclut != want_texclut);
    int emit_tex0 = is_textured &&
                    (!gs_state.valid || gs_state.tex0 != want_tex0 || need_texflush || emit_texclut);

    uint64_t palette_tex0 = want_tex0;
    if (emit_tex0 && tex->is_csm2) {
        palette_tex0 = texture_palette_load(want_tex0, want_texclut, tex_page_format);
        if (palette_tex0 & (1ULL << 61))
            need_texflush = 1;
    }

    const int state_qws = emit_dthe + emit_alpha + emit_clamp + emit_texclut +
                          emit_tex0 + (emit_tex0 && need_texflush) + emit_test;

    gif_qword_t *q = fast_gif_ptr;
    gif_qpush(&q, GIF_TAG_LO(state_qws + 1, 0, 0, 0, 0, 1), GIF_REG_AD);
    if (emit_dthe)
        gif_qpush(&q, (uint64_t)use_dither, GS_REG_DTHE);
    if (emit_alpha)
        gif_qpush(&q, want_alpha, GS_REG_ALPHA_1);
    if (emit_clamp)
        gif_qpush(&q, want_clamp, GS_REG_CLAMP_1);
    if (emit_texclut)
        gif_qpush(&q, want_texclut, GS_REG_TEXCLUT);
    if (emit_tex0) {
        if (need_texflush)
            gif_qpush(&q, 0, GS_REG_TEXFLUSH);
        gif_qpush(&q, palette_tex0, GS_REG_TEX0);
    }
    if (emit_test)
        gif_qpush(&q, want_test, GS_REG_TEST_1);
    gif_qpush(&q, gs_pack_prim(prim_reg), GS_REG_PRIM);
    fast_gif_ptr = q;

    if (!gs_state.valid) {
        if (!is_semi_trans) gs_state.alpha = ~0ULL;
        if (!is_textured) {
            gs_state.tex0 = ~0ULL;
            gs_state.test = ~0ULL;
            gs_state.clamp = ~0ULL;
            gs_state.texclut = ~0ULL;
        }
    }
    gs_state.dthe = use_dither;
    if (is_semi_trans)
        gs_state.alpha = want_alpha;
    if (is_textured) {
        gs_state.tex0 = want_tex0;
        gs_state.test = want_test;
        gs_state.clamp = want_clamp;
        if (tex->is_csm2)
            gs_state.texclut = want_texclut;
        gs_state.last_tex_slot = tex->slot;
    }
    gs_state.valid = 1;
    gs_state.last_cmd_key = cmd_key;
}

static inline void gs_emit_state_fast(int cmd_key, const gs_tex_binding_t *tex,
                                      uint64_t want_texclut, uint64_t prim_reg)
{
    if (__builtin_expect(gs_state.valid && cmd_key == gs_state.last_cmd_key, 1)) {
        gif_qword_t *q = fast_gif_ptr;
        if (!(cmd_key & 32)) {
            gif_qpush(&q, GIF_TAG_LO(1, 0, 0, 0, 0, 1), GIF_REG_AD);
            gif_qpush(&q, gs_pack_prim(prim_reg), GS_REG_PRIM);
            fast_gif_ptr = q;
            return;
        }
        uint64_t want_clamp = tex->is_csm2 ? gs_tex_win_clamp() : GS_SET_CLAMP(0, 0, 0, 0, 0, 0);
        if (__builtin_expect(!tex->was_miss &&
                             tex->slot == gs_state.last_tex_slot &&
                             gs_state.clamp == want_clamp, 1)) {
            if (!tex->is_csm2 || gs_state.texclut == want_texclut) {
                gif_qpush(&q, GIF_TAG_LO(1, 0, 0, 0, 0, 1), GIF_REG_AD);
                gif_qpush(&q, gs_pack_prim(prim_reg), GS_REG_PRIM);
                fast_gif_ptr = q;
                return;
            }
            const uint64_t palette_tex0 =
                texture_palette_load(gs_state.tex0, want_texclut, tex_page_format);
            const int need_flush = (palette_tex0 & (1ULL << 61)) != 0;
            gif_qpush(&q, GIF_TAG_LO(3 + need_flush, 0, 0, 0, 0, 1), GIF_REG_AD);
            gif_qpush(&q, want_texclut, GS_REG_TEXCLUT);
            if (need_flush)
                gif_qpush(&q, 0, GS_REG_TEXFLUSH);
            gif_qpush(&q, palette_tex0, GS_REG_TEX0);
            gif_qpush(&q, gs_pack_prim(prim_reg), GS_REG_PRIM);
            gs_state.texclut = want_texclut;
            fast_gif_ptr = q;
            return;
        }
    }
    gs_emit_state_cold(cmd_key, tex, want_texclut, prim_reg);
}

static __attribute__((noinline)) void gs_batch_open_inline(
    uint32_t key, uint8_t kind, int cmd_key,
    const gs_tex_binding_t *tex, uint64_t want_texclut)
{
    batch_flush_inline();
    if (__builtin_expect(fast_gif_ptr + (BATCH_STAGE_QWORDS + 16) >= gif_buffer_end_safe, 0))
        Flush_GIF();

    const batch_desc_t *d = &batch_descs[kind];
    uint64_t prim_reg = (uint64_t)d->prim_base | ((cmd_key & 4) ? (1ULL << 6) : 0ULL);

    gs_emit_state_fast(cmd_key, tex, want_texclut, prim_reg);

    gs_batch.key        = key;
    gs_batch.loops      = 0;
    gs_batch.texclut    = want_texclut;
    gs_batch.reg_ptr    = (uint64_t *)&batch_stage[1];
    gs_batch.reg_limit  = (uint64_t *)&batch_stage[BATCH_STAGE_QWORDS] - 16;
    gs_batch.regs_field = d->regs;
    gs_batch.nreg       = d->nreg;
}

/* ── Polygons (GP0 0x20..0x3F: Triangles & Quads) ────────────────── */
static inline int edge_over_limit(int x0, int y0, int x1, int y1)
{
    return (unsigned)(x1 - x0 + 1023) > 2046u ||
           (unsigned)(y1 - y0 + 511) > 1022u;
}

static __attribute__((noinline, cold)) int polygon_over_limit_slow(
    const uint32_t *xy, int stride, int count)
{
    int x[4], y[4];
    for (int i = 0; i < count; ++i) {
        uint32_t w = xy[i * stride];
        x[i] = (int32_t)(w << 21) >> 21;
        y[i] = (int32_t)(w << 5) >> 21;
    }
    return edge_over_limit(x[0], y[0], x[1], y[1]) ||
           edge_over_limit(x[1], y[1], x[2], y[2]) ||
           edge_over_limit(x[2], y[2], x[0], y[0]) ||
           (count == 4 && (edge_over_limit(x[1], y[1], x[3], y[3]) ||
                           edge_over_limit(x[2], y[2], x[3], y[3])));
}

static inline int polygon_over_limit(const uint32_t *packet, unsigned cmd)
{
    const int stride = 1 + !!(cmd & 0x10u) + !!(cmd & 0x04u);
    const int count = (cmd & 0x08u) ? 4 : 3;
    const uint32_t *xy = packet + 1;
    uint32_t combined = xy[0] | xy[stride] | xy[2 * stride];
    if (count == 4)
        combined |= xy[3 * stride];
    if (__builtin_expect(!(combined & 0x06000400u), 1))
        return 0;
    return polygon_over_limit_slow(xy, stride, count);
}

static __attribute__((noinline, cold)) void emit_polygon_direct15(
    const uint32_t *psx_cmd, int is_quad, int is_shaded, int32_t ox, int32_t oy)
{
    uint64_t *dst = gs_batch.reg_ptr;
    if (!is_quad) {
        if (!is_shaded) {
            dst[0] = pack_psx_rgbaq_tex(psx_cmd[0]);
            dst[1] = pack_direct_uv(psx_cmd[2]);
            dst[2] = pack_psx_xyz(psx_cmd[1], ox, oy);
            dst[3] = pack_direct_uv(psx_cmd[4]);
            dst[4] = pack_psx_xyz(psx_cmd[3], ox, oy);
            dst[5] = pack_direct_uv(psx_cmd[6]);
            dst[6] = pack_psx_xyz(psx_cmd[5], ox, oy);
            dst += 7;
        } else {
            dst[0] = pack_direct_uv(psx_cmd[2]);
            dst[1] = pack_psx_rgbaq_tex(psx_cmd[0]);
            dst[2] = pack_psx_xyz(psx_cmd[1], ox, oy);
            dst[3] = pack_direct_uv(psx_cmd[5]);
            dst[4] = pack_psx_rgbaq_tex(psx_cmd[3]);
            dst[5] = pack_psx_xyz(psx_cmd[4], ox, oy);
            dst[6] = pack_direct_uv(psx_cmd[8]);
            dst[7] = pack_psx_rgbaq_tex(psx_cmd[6]);
            dst[8] = pack_psx_xyz(psx_cmd[7], ox, oy);
            dst += 9;
        }
    } else {
        if (!is_shaded) {
            dst[0] = pack_psx_rgbaq_tex(psx_cmd[0]);
            dst[1] = pack_direct_uv(psx_cmd[2]);
            dst[2] = pack_psx_xyz(psx_cmd[1], ox, oy);
            dst[3] = pack_direct_uv(psx_cmd[4]);
            dst[4] = pack_psx_xyz(psx_cmd[3], ox, oy);
            dst[5] = pack_direct_uv(psx_cmd[6]);
            dst[6] = pack_psx_xyz(psx_cmd[5], ox, oy);
            dst[7] = pack_direct_uv(psx_cmd[8]);
            dst[8] = pack_psx_xyz(psx_cmd[7], ox, oy);
            dst += 9;
        } else {
            dst[0]  = pack_direct_uv(psx_cmd[2]);
            dst[1]  = pack_psx_rgbaq_tex(psx_cmd[0]);
            dst[2]  = pack_psx_xyz(psx_cmd[1], ox, oy);
            dst[3]  = pack_direct_uv(psx_cmd[5]);
            dst[4]  = pack_psx_rgbaq_tex(psx_cmd[3]);
            dst[5]  = pack_psx_xyz(psx_cmd[4], ox, oy);
            dst[6]  = pack_direct_uv(psx_cmd[8]);
            dst[7]  = pack_psx_rgbaq_tex(psx_cmd[6]);
            dst[8]  = pack_psx_xyz(psx_cmd[7], ox, oy);
            dst[9]  = pack_direct_uv(psx_cmd[11]);
            dst[10] = pack_psx_rgbaq_tex(psx_cmd[9]);
            dst[11] = pack_psx_xyz(psx_cmd[10], ox, oy);
            dst += 12;
        }
    }
    gs_batch.reg_ptr = dst;
}

static __attribute__((noinline, cold)) void emit_polygon_hires(
    const uint32_t *psx_cmd, int is_textured, int is_csm2, int is_quad, int is_shaded)
{
    const int32_t ox_rel = draw_offset_x - gs_hires_ox_sub;
    const int32_t oy_rel = draw_offset_y - gs_hires_oy_sub;
    const int32_t sxf = gs_hires_sx_fp4;
    const int32_t syf = gs_hires_sy_fp4;
    uint64_t *dst = gs_batch.reg_ptr;

    if (!is_textured) {
        if (!is_quad) {
            if (!is_shaded) {
                dst[0] = pack_psx_rgbaq_flat(psx_cmd[0]);
                dst[1] = pack_hires_xyz(psx_cmd[1], ox_rel, oy_rel, sxf, syf);
                dst[2] = pack_hires_xyz(psx_cmd[2], ox_rel, oy_rel, sxf, syf);
                dst[3] = pack_hires_xyz(psx_cmd[3], ox_rel, oy_rel, sxf, syf);
                dst += 4;
            } else {
                dst[0] = pack_psx_rgbaq_flat(psx_cmd[0]);
                dst[1] = pack_hires_xyz(psx_cmd[1], ox_rel, oy_rel, sxf, syf);
                dst[2] = pack_psx_rgbaq_flat(psx_cmd[2]);
                dst[3] = pack_hires_xyz(psx_cmd[3], ox_rel, oy_rel, sxf, syf);
                dst[4] = pack_psx_rgbaq_flat(psx_cmd[4]);
                dst[5] = pack_hires_xyz(psx_cmd[5], ox_rel, oy_rel, sxf, syf);
                dst += 6;
            }
        } else {
            if (!is_shaded) {
                dst[0] = pack_psx_rgbaq_flat(psx_cmd[0]);
                dst[1] = pack_hires_xyz(psx_cmd[1], ox_rel, oy_rel, sxf, syf);
                dst[2] = pack_hires_xyz(psx_cmd[2], ox_rel, oy_rel, sxf, syf);
                dst[3] = pack_hires_xyz(psx_cmd[3], ox_rel, oy_rel, sxf, syf);
                dst[4] = pack_hires_xyz(psx_cmd[4], ox_rel, oy_rel, sxf, syf);
                dst += 5;
            } else {
                dst[0] = pack_psx_rgbaq_flat(psx_cmd[0]);
                dst[1] = pack_hires_xyz(psx_cmd[1], ox_rel, oy_rel, sxf, syf);
                dst[2] = pack_psx_rgbaq_flat(psx_cmd[2]);
                dst[3] = pack_hires_xyz(psx_cmd[3], ox_rel, oy_rel, sxf, syf);
                dst[4] = pack_psx_rgbaq_flat(psx_cmd[4]);
                dst[5] = pack_hires_xyz(psx_cmd[5], ox_rel, oy_rel, sxf, syf);
                dst[6] = pack_psx_rgbaq_flat(psx_cmd[6]);
                dst[7] = pack_hires_xyz(psx_cmd[7], ox_rel, oy_rel, sxf, syf);
                dst += 8;
            }
        }
    } else if (is_csm2) {
        if (!is_quad) {
            if (!is_shaded) {
                dst[0] = pack_psx_rgbaq_tex(psx_cmd[0]);
                dst[1] = pack_psx_uv(psx_cmd[2]);
                dst[2] = pack_hires_xyz(psx_cmd[1], ox_rel, oy_rel, sxf, syf);
                dst[3] = pack_psx_uv(psx_cmd[4]);
                dst[4] = pack_hires_xyz(psx_cmd[3], ox_rel, oy_rel, sxf, syf);
                dst[5] = pack_psx_uv(psx_cmd[6]);
                dst[6] = pack_hires_xyz(psx_cmd[5], ox_rel, oy_rel, sxf, syf);
                dst += 7;
            } else {
                dst[0] = pack_psx_uv(psx_cmd[2]);
                dst[1] = pack_psx_rgbaq_tex(psx_cmd[0]);
                dst[2] = pack_hires_xyz(psx_cmd[1], ox_rel, oy_rel, sxf, syf);
                dst[3] = pack_psx_uv(psx_cmd[5]);
                dst[4] = pack_psx_rgbaq_tex(psx_cmd[3]);
                dst[5] = pack_hires_xyz(psx_cmd[4], ox_rel, oy_rel, sxf, syf);
                dst[6] = pack_psx_uv(psx_cmd[8]);
                dst[7] = pack_psx_rgbaq_tex(psx_cmd[6]);
                dst[8] = pack_hires_xyz(psx_cmd[7], ox_rel, oy_rel, sxf, syf);
                dst += 9;
            }
        } else {
            if (!is_shaded) {
                dst[0] = pack_psx_rgbaq_tex(psx_cmd[0]);
                dst[1] = pack_psx_uv(psx_cmd[2]);
                dst[2] = pack_hires_xyz(psx_cmd[1], ox_rel, oy_rel, sxf, syf);
                dst[3] = pack_psx_uv(psx_cmd[4]);
                dst[4] = pack_hires_xyz(psx_cmd[3], ox_rel, oy_rel, sxf, syf);
                dst[5] = pack_psx_uv(psx_cmd[6]);
                dst[6] = pack_hires_xyz(psx_cmd[5], ox_rel, oy_rel, sxf, syf);
                dst[7] = pack_psx_uv(psx_cmd[8]);
                dst[8] = pack_hires_xyz(psx_cmd[7], ox_rel, oy_rel, sxf, syf);
                dst += 9;
            } else {
                dst[0]  = pack_psx_uv(psx_cmd[2]);
                dst[1]  = pack_psx_rgbaq_tex(psx_cmd[0]);
                dst[2]  = pack_hires_xyz(psx_cmd[1], ox_rel, oy_rel, sxf, syf);
                dst[3]  = pack_psx_uv(psx_cmd[5]);
                dst[4]  = pack_psx_rgbaq_tex(psx_cmd[3]);
                dst[5]  = pack_hires_xyz(psx_cmd[4], ox_rel, oy_rel, sxf, syf);
                dst[6]  = pack_psx_uv(psx_cmd[8]);
                dst[7]  = pack_psx_rgbaq_tex(psx_cmd[6]);
                dst[8]  = pack_hires_xyz(psx_cmd[7], ox_rel, oy_rel, sxf, syf);
                dst[9]  = pack_psx_uv(psx_cmd[11]);
                dst[10] = pack_psx_rgbaq_tex(psx_cmd[9]);
                dst[11] = pack_hires_xyz(psx_cmd[10], ox_rel, oy_rel, sxf, syf);
                dst += 12;
            }
        }
    } else {
        if (!is_quad) {
            if (!is_shaded) {
                dst[0] = pack_psx_rgbaq_tex(psx_cmd[0]);
                dst[1] = pack_direct_uv(psx_cmd[2]);
                dst[2] = pack_hires_xyz(psx_cmd[1], ox_rel, oy_rel, sxf, syf);
                dst[3] = pack_direct_uv(psx_cmd[4]);
                dst[4] = pack_hires_xyz(psx_cmd[3], ox_rel, oy_rel, sxf, syf);
                dst[5] = pack_direct_uv(psx_cmd[6]);
                dst[6] = pack_hires_xyz(psx_cmd[5], ox_rel, oy_rel, sxf, syf);
                dst += 7;
            } else {
                dst[0] = pack_direct_uv(psx_cmd[2]);
                dst[1] = pack_psx_rgbaq_tex(psx_cmd[0]);
                dst[2] = pack_hires_xyz(psx_cmd[1], ox_rel, oy_rel, sxf, syf);
                dst[3] = pack_direct_uv(psx_cmd[5]);
                dst[4] = pack_psx_rgbaq_tex(psx_cmd[3]);
                dst[5] = pack_hires_xyz(psx_cmd[4], ox_rel, oy_rel, sxf, syf);
                dst[6] = pack_direct_uv(psx_cmd[8]);
                dst[7] = pack_psx_rgbaq_tex(psx_cmd[6]);
                dst[8] = pack_hires_xyz(psx_cmd[7], ox_rel, oy_rel, sxf, syf);
                dst += 9;
            }
        } else {
            if (!is_shaded) {
                dst[0] = pack_psx_rgbaq_tex(psx_cmd[0]);
                dst[1] = pack_direct_uv(psx_cmd[2]);
                dst[2] = pack_hires_xyz(psx_cmd[1], ox_rel, oy_rel, sxf, syf);
                dst[3] = pack_direct_uv(psx_cmd[4]);
                dst[4] = pack_hires_xyz(psx_cmd[3], ox_rel, oy_rel, sxf, syf);
                dst[5] = pack_direct_uv(psx_cmd[6]);
                dst[6] = pack_hires_xyz(psx_cmd[5], ox_rel, oy_rel, sxf, syf);
                dst[7] = pack_direct_uv(psx_cmd[8]);
                dst[8] = pack_hires_xyz(psx_cmd[7], ox_rel, oy_rel, sxf, syf);
                dst += 9;
            } else {
                dst[0]  = pack_direct_uv(psx_cmd[2]);
                dst[1]  = pack_psx_rgbaq_tex(psx_cmd[0]);
                dst[2]  = pack_hires_xyz(psx_cmd[1], ox_rel, oy_rel, sxf, syf);
                dst[3]  = pack_direct_uv(psx_cmd[5]);
                dst[4]  = pack_psx_rgbaq_tex(psx_cmd[3]);
                dst[5]  = pack_hires_xyz(psx_cmd[4], ox_rel, oy_rel, sxf, syf);
                dst[6]  = pack_direct_uv(psx_cmd[8]);
                dst[7]  = pack_psx_rgbaq_tex(psx_cmd[6]);
                dst[8]  = pack_hires_xyz(psx_cmd[7], ox_rel, oy_rel, sxf, syf);
                dst[9]  = pack_direct_uv(psx_cmd[11]);
                dst[10] = pack_psx_rgbaq_tex(psx_cmd[9]);
                dst[11] = pack_hires_xyz(psx_cmd[10], ox_rel, oy_rel, sxf, syf);
                dst += 12;
            }
        }
    }
    gs_batch.reg_ptr = dst;
    gs_hires.slots[gs_hires.active_slot].dirty_1x = 1;
}

static inline void emit_polygon_inline(const uint32_t *psx_cmd, uint32_t cmd, int allow_batch)
{
    const int is_quad       = (cmd & 0x08u) != 0;
    const int is_shaded     = (cmd & 0x10u) != 0;
    const int is_textured   = (cmd & 0x04u) != 0;
    const int is_semi_trans = (cmd & 0x02u) != 0;
    const int is_raw_tex    = is_textured && ((cmd & 0x01u) != 0);
    const int use_dither    = (!gs_dither_override) && dither_enabled &&
                              (is_shaded || (is_textured && !is_raw_tex));
    const int cmd_key       = is_raw_tex | (use_dither << 1) | (is_semi_trans << 2) |
                              (semi_trans_mode << 3) | (is_textured << 5);

    static const uint8_t poly_kind[8] = {
        BK_TRI_FLAT, BK_TRI_GOURAUD, BK_TRI_TEX_FLAT, BK_TRI_TEX_GOURAUD,
        BK_QUAD_FLAT, BK_QUAD_GOURAUD, BK_QUAD_TEX_FLAT, BK_QUAD_TEX_GOURAUD,
    };
    const uint8_t kind = poly_kind[(is_quad << 2) | (is_textured << 1) | is_shaded];

    gs_tex_binding_t tex;
    uint64_t want_texclut = 0;
    int tex_slot = -1;
    int was_miss = 0;

    if (is_textured) {
        if (__builtin_expect(!gs_tex_lookup_inline(tex_page_format, tex_page_x, tex_page_y, &tex), 0))
            gs_tex_resolve(tex_page_format, tex_page_x, tex_page_y, &tex);
        if (__builtin_expect(gs_hires_enabled && !tex.is_csm2, 0))
            gs_hires_sync_before_vram_read(tex_page_x, tex_page_y, 256, 256);
        tex_slot = tex.slot;
        was_miss = tex.was_miss;
        if (tex.is_csm2) {
            uint32_t uv0 = psx_cmd[2];
            want_texclut = GS_SET_TEXCLUT(PSX_VRAM_FBW,
                                          (uv0 >> 16) & 0x3Fu,
                                          (uv0 >> 22) & 0x1FFu);
        }
    }

    const uint32_t key = make_batch_key(kind, cmd_key, tex_slot);
    if (__builtin_expect(key != gs_batch.key ||
                         want_texclut != gs_batch.texclut ||
                         was_miss ||
                         gs_batch.reg_ptr >= gs_batch.reg_limit, 0)) {
        gs_batch_open_inline(key, kind, cmd_key, is_textured ? &tex : NULL, want_texclut);
    }

    if (__builtin_expect(gs_hires_active, 0)) {
        emit_polygon_hires(psx_cmd, is_textured, is_textured ? tex.is_csm2 : 0, is_quad, is_shaded);
        gs_batch.loops++;
        if (__builtin_expect(!allow_batch, 0))
            batch_flush_inline();
        return;
    }

    const int32_t ox = draw_offset_x + 2048;
    const int32_t oy = draw_offset_y + 2048;
    uint64_t *dst = gs_batch.reg_ptr;

    if (!is_textured) {
        if (!is_quad) {
            if (!is_shaded) {
                dst[0] = pack_psx_rgbaq_flat(psx_cmd[0]);
                dst[1] = pack_psx_xyz(psx_cmd[1], ox, oy);
                dst[2] = pack_psx_xyz(psx_cmd[2], ox, oy);
                dst[3] = pack_psx_xyz(psx_cmd[3], ox, oy);
                gs_batch.reg_ptr = dst + 4;
            } else {
                dst[0] = pack_psx_rgbaq_flat(psx_cmd[0]);
                dst[1] = pack_psx_xyz(psx_cmd[1], ox, oy);
                dst[2] = pack_psx_rgbaq_flat(psx_cmd[2]);
                dst[3] = pack_psx_xyz(psx_cmd[3], ox, oy);
                dst[4] = pack_psx_rgbaq_flat(psx_cmd[4]);
                dst[5] = pack_psx_xyz(psx_cmd[5], ox, oy);
                gs_batch.reg_ptr = dst + 6;
            }
        } else {
            if (!is_shaded) {
                dst[0] = pack_psx_rgbaq_flat(psx_cmd[0]);
                dst[1] = pack_psx_xyz(psx_cmd[1], ox, oy);
                dst[2] = pack_psx_xyz(psx_cmd[2], ox, oy);
                dst[3] = pack_psx_xyz(psx_cmd[3], ox, oy);
                dst[4] = pack_psx_xyz(psx_cmd[4], ox, oy);
                gs_batch.reg_ptr = dst + 5;
            } else {
                dst[0] = pack_psx_rgbaq_flat(psx_cmd[0]);
                dst[1] = pack_psx_xyz(psx_cmd[1], ox, oy);
                dst[2] = pack_psx_rgbaq_flat(psx_cmd[2]);
                dst[3] = pack_psx_xyz(psx_cmd[3], ox, oy);
                dst[4] = pack_psx_rgbaq_flat(psx_cmd[4]);
                dst[5] = pack_psx_xyz(psx_cmd[5], ox, oy);
                dst[6] = pack_psx_rgbaq_flat(psx_cmd[6]);
                dst[7] = pack_psx_xyz(psx_cmd[7], ox, oy);
                gs_batch.reg_ptr = dst + 8;
            }
        }
    } else if (__builtin_expect(tex.is_csm2, 1)) {
        if (!is_quad) {
            if (!is_shaded) {
                dst[0] = pack_psx_rgbaq_tex(psx_cmd[0]);
                dst[1] = pack_psx_uv(psx_cmd[2]);
                dst[2] = pack_psx_xyz(psx_cmd[1], ox, oy);
                dst[3] = pack_psx_uv(psx_cmd[4]);
                dst[4] = pack_psx_xyz(psx_cmd[3], ox, oy);
                dst[5] = pack_psx_uv(psx_cmd[6]);
                dst[6] = pack_psx_xyz(psx_cmd[5], ox, oy);
                gs_batch.reg_ptr = dst + 7;
            } else {
                dst[0] = pack_psx_uv(psx_cmd[2]);
                dst[1] = pack_psx_rgbaq_tex(psx_cmd[0]);
                dst[2] = pack_psx_xyz(psx_cmd[1], ox, oy);
                dst[3] = pack_psx_uv(psx_cmd[5]);
                dst[4] = pack_psx_rgbaq_tex(psx_cmd[3]);
                dst[5] = pack_psx_xyz(psx_cmd[4], ox, oy);
                dst[6] = pack_psx_uv(psx_cmd[8]);
                dst[7] = pack_psx_rgbaq_tex(psx_cmd[6]);
                dst[8] = pack_psx_xyz(psx_cmd[7], ox, oy);
                gs_batch.reg_ptr = dst + 9;
            }
        } else {
            if (!is_shaded) {
                dst[0] = pack_psx_rgbaq_tex(psx_cmd[0]);
                dst[1] = pack_psx_uv(psx_cmd[2]);
                dst[2] = pack_psx_xyz(psx_cmd[1], ox, oy);
                dst[3] = pack_psx_uv(psx_cmd[4]);
                dst[4] = pack_psx_xyz(psx_cmd[3], ox, oy);
                dst[5] = pack_psx_uv(psx_cmd[6]);
                dst[6] = pack_psx_xyz(psx_cmd[5], ox, oy);
                dst[7] = pack_psx_uv(psx_cmd[8]);
                dst[8] = pack_psx_xyz(psx_cmd[7], ox, oy);
                gs_batch.reg_ptr = dst + 9;
            } else {
                dst[0]  = pack_psx_uv(psx_cmd[2]);
                dst[1]  = pack_psx_rgbaq_tex(psx_cmd[0]);
                dst[2]  = pack_psx_xyz(psx_cmd[1], ox, oy);
                dst[3]  = pack_psx_uv(psx_cmd[5]);
                dst[4]  = pack_psx_rgbaq_tex(psx_cmd[3]);
                dst[5]  = pack_psx_xyz(psx_cmd[4], ox, oy);
                dst[6]  = pack_psx_uv(psx_cmd[8]);
                dst[7]  = pack_psx_rgbaq_tex(psx_cmd[6]);
                dst[8]  = pack_psx_xyz(psx_cmd[7], ox, oy);
                dst[9]  = pack_psx_uv(psx_cmd[11]);
                dst[10] = pack_psx_rgbaq_tex(psx_cmd[9]);
                dst[11] = pack_psx_xyz(psx_cmd[10], ox, oy);
                gs_batch.reg_ptr = dst + 12;
            }
        }
    } else {
        emit_polygon_direct15(psx_cmd, is_quad, is_shaded, ox, oy);
    }

    gs_batch.loops++;
    if (__builtin_expect(!allow_batch, 0))
        batch_flush_inline();
}

/* ── Rectangles / Sprites (GP0 0x60..0x7F) ───────────────────────── */
static inline uint64_t sprite_st(int u, int v, float scale_u, float scale_v)
{
    float s = (u + 0.5f) * scale_u;
    float t = (v + 0.5f) * scale_v;
    uint32_t sbits, tbits;
    memcpy(&sbits, &s, sizeof(sbits));
    memcpy(&tbits, &t, sizeof(tbits));
    return GS_SET_ST(sbits, tbits);
}

static __attribute__((noinline, cold)) void emit_sprite_st_quad(
    int x0, int y0, int x1, int y1,
    int u0, int v0, int u1, int v1,
    float scale_u, float scale_v, uint64_t rgbaq)
{
    const uint64_t regs = GS_REGS3(GIF_REG_ST, GIF_REG_RGBAQ, GIF_REG_XYZ2);
    Push_GIF_Tag(GIF_TAG_LO(4, 1, 0, 0, GIF_FLG_REGLIST, 3), regs);
    Push_GIF_Data(sprite_st(u0, v0, scale_u, scale_v), rgbaq);
    Push_GIF_Data(GS_SET_XYZ(x0, y0, 0), sprite_st(u1, v0, scale_u, scale_v));
    Push_GIF_Data(rgbaq, GS_SET_XYZ(x1, y0, 0));
    Push_GIF_Data(sprite_st(u0, v1, scale_u, scale_v), rgbaq);
    Push_GIF_Data(GS_SET_XYZ(x0, y1, 0), sprite_st(u1, v1, scale_u, scale_v));
    Push_GIF_Data(rgbaq, GS_SET_XYZ(x1, y1, 0));
}

static __attribute__((noinline, cold)) void emit_direct_sprite_strips(
    int gx, int gy, int w, int h, int u, int v, uint64_t rgbaq, uint64_t prim,
    int sx_fp4, int sy_fp4)
{
    const int du = tex_flip_x ? -1 : 1;
    const int dv = tex_flip_y ? -1 : 1;
    const int low_bits = (tex_page_x & 64) ? 63 : ((tex_page_x & 128) ? 127 : 255);
    const int mask_u = low_bits & ~(int)(tex_win_mask_x * 8u);
    const int fixed_u = (int)((tex_win_off_x & tex_win_mask_x) * 8u);
    const int mask_v = 255 & ~(int)(tex_win_mask_y * 8u);
    const int fixed_v = tex_page_y | (int)((tex_win_off_y & tex_win_mask_y) * 8u);
    const int y1 = gy + h * sy_fp4;

    for (int x = 0; x < w;) {
        int local = (u + x * du) & 255;
        int cols = w - x;
        if (low_bits != 255) {
            int offset = local & low_bits;
            int avail = (du > 0) ? (low_bits + 1 - offset) : (offset + 1);
            if (cols > avail)
                cols = avail;
        }
        int base = (tex_page_x + ((int)gs_apply_tex_win_u((uint32_t)local) & ~low_bits)) & 1023;
        uint64_t clamp = GS_SET_CLAMP(3, 3, mask_u, base | (fixed_u & low_bits), mask_v, fixed_v);
        if (!gs_state.valid || gs_state.clamp != clamp) {
            Push_GIF_Tag(GIF_TAG_LO(1, 0, 0, 0, 0, 1), GIF_REG_AD);
            Push_GIF_Data(clamp, GS_REG_CLAMP_1);
            gs_state.clamp = clamp;
        }
        if (x) {
            Push_GIF_Tag(GIF_TAG_LO(1, 0, 0, 0, 0, 1), GIF_REG_AD);
            Push_GIF_Data(prim, GS_REG_PRIM);
        }
        int x0 = gx + x * sx_fp4;
        int x1 = x0 + cols * sx_fp4;
        int right = local + cols * du;
        int bottom = v + h * dv;
        emit_sprite_st_quad(x0, gy, x1, y1, local, v, right, bottom,
                            1.0f / 1024.0f, 1.0f / 512.0f, rgbaq);
        x += cols;
    }
}

static __attribute__((noinline, cold)) void emit_sprite_special(
    uint32_t color, int x, int y, int w, int h,
    uint32_t uv_clut, int cmd_key, const gs_tex_binding_t *tex, uint64_t want_texclut)
{
    batch_flush_inline();
    if (__builtin_expect(fast_gif_ptr + 48 >= gif_buffer_end_safe, 0))
        Flush_GIF();

    const int is_raw_tex = (cmd_key & 1) != 0;
    const int is_semi_trans = (cmd_key & 4) != 0;
    const uint32_t u0_cmd = ((uv_clut & 0xFFu) + (uint32_t)tex_flip_x) & 0xFFu;
    const uint32_t v0_cmd = (uv_clut >> 8) & 0xFFu;
    int32_t gx0, gy0, gx1, gy1;
    int sx_fp4 = 16, sy_fp4 = 16;
    if (gs_hires_active) {
        int32_t ox_rel = draw_offset_x - gs_hires_ox_sub;
        int32_t oy_rel = draw_offset_y - gs_hires_oy_sub;
        sx_fp4 = gs_hires_sx_fp4;
        sy_fp4 = gs_hires_sy_fp4;
        gx0 = (int32_t)hires_coord_fp4(x + ox_rel, sx_fp4);
        gy0 = (int32_t)hires_coord_fp4(y + oy_rel, sy_fp4);
        gx1 = (int32_t)hires_coord_fp4(x + w + ox_rel, sx_fp4);
        gy1 = (int32_t)hires_coord_fp4(y + h + oy_rel, sy_fp4);
        gs_hires.slots[gs_hires.active_slot].dirty_1x = 1;
    } else {
        const int32_t ox = draw_offset_x + 2048;
        const int32_t oy = draw_offset_y + 2048;
        gx0 = (x + ox) << 4;
        gy0 = (y + oy) << 4;
        gx1 = (x + w + ox) << 4;
        gy1 = (y + h + oy) << 4;
    }
    const uint64_t rgbaq = pack_psx_rgbaq_tex(color);

    if (tex->is_csm2) {
        uint64_t prim_reg = GIF_PRIM_TRIANGLE_STRIP | (1u << 4) |
                            (is_semi_trans ? (1u << 6) : 0u);
        gs_emit_state_fast(cmd_key, tex, want_texclut, prim_reg);
        int u1 = (int)u0_cmd + (tex_flip_x ? -w : w);
        int v1 = (int)v0_cmd + (tex_flip_y ? -h : h);
        emit_sprite_st_quad(gx0, gy0, gx1, gy1, (int)u0_cmd, (int)v0_cmd, u1, v1,
                            1.0f / 256.0f, 1.0f / 256.0f, rgbaq);
        gs_state.last_cmd_key = -1;
        return;
    }

    const uint32_t u0_raw = gs_apply_tex_win_u(u0_cmd);
    const uint32_t v0_raw = gs_apply_tex_win_v(v0_cmd);
    const int tex_win_active = (tex_win_mask_x != 0 || tex_win_mask_y != 0);
    const int use_stq = tex_win_active || tex_flip_x || tex_flip_y ||
                        u0_raw + (uint32_t)w > 256u || v0_raw + (uint32_t)h > 256u ||
                        (uint32_t)tex_page_x + u0_raw + (uint32_t)w >= 1024u;

    if (use_stq) {
        uint64_t tri_prim = GIF_PRIM_TRIANGLE_STRIP | (1u << 4) |
                            (is_semi_trans ? (1u << 6) : 0u);
        uint64_t flip_tex0 = GS_SET_TEX0(0, PSX_VRAM_FBW, PSX_VRAM_PSM, 10, 9,
                                         1, is_raw_tex ? 1 : 0, 0, 0, 0, 0, 0);
        uint64_t test_at = 1ULL | (6ULL << 1) | cached_base_test;
        int nq = 4 + is_semi_trans + is_raw_tex;

        Push_GIF_Tag(GIF_TAG_LO(nq, 0, 0, 0, 0, 1), GIF_REG_AD);
        Push_GIF_Data(GS_SET_DTHE(0), GS_REG_DTHE);
        if (is_semi_trans)
            Push_GIF_Data(gs_alpha_reg(semi_trans_mode), GS_REG_ALPHA_1);
        Push_GIF_Data(flip_tex0, GS_REG_TEX0);
        if (is_raw_tex)
            Push_GIF_Data(0, GS_REG_TEXFLUSH);
        Push_GIF_Data(test_at, GS_REG_TEST_1);
        Push_GIF_Data(gs_pack_prim(tri_prim), GS_REG_PRIM);

        emit_direct_sprite_strips(gx0, gy0, w, h, (int)u0_cmd, (int)v0_cmd,
                                  rgbaq, gs_pack_prim(tri_prim), sx_fp4, sy_fp4);

        gs_state.dthe = 0;
        if (is_semi_trans)
            gs_state.alpha = gs_alpha_reg(semi_trans_mode);
        else if (!gs_state.valid)
            gs_state.alpha = ~0ULL;
        gs_state.test = test_at;
        gs_state.tex0 = flip_tex0;
        gs_state.valid = 1;
        gs_state.last_cmd_key = -1;
        return;
    }

    uint64_t prim_reg = GIF_PRIM_SPRITE | (1u << 4) | (1u << 8) |
                        (is_semi_trans ? (1u << 6) : 0u);
    gs_emit_state_fast(cmd_key, tex, 0, prim_reg);
    uint32_t u0_gs = u0_raw + (uint32_t)tex_page_x;
    uint32_t v0_gs = v0_raw + (uint32_t)tex_page_y;
    uint32_t u1_gs = u0_gs + (uint32_t)w;
    uint32_t v1_gs = v0_gs + (uint32_t)h;

    const uint64_t regs = GS_REGS3(GIF_REG_UV, GIF_REG_RGBAQ, GIF_REG_XYZ2);
    Push_GIF_Tag(GIF_TAG_LO(2, 1, 0, 0, GIF_FLG_REGLIST, 3), regs);
    Push_GIF_Data(GS_SET_UV((u0_gs << 4) + 8u, (v0_gs << 4) + 8u), rgbaq);
    Push_GIF_Data(GS_SET_XYZ(gx0, gy0, 0), GS_SET_UV((u1_gs << 4) + 8u, (v1_gs << 4) + 8u));
    Push_GIF_Data(rgbaq, GS_SET_XYZ(gx1, gy1, 0));
    gs_state.last_cmd_key = -1;
}

static __attribute__((noinline)) void emit_sprite(
    const uint32_t *psx_cmd, uint32_t cmd, int allow_batch)
{
    const int is_textured   = (cmd & 0x04u) != 0;
    const int is_semi_trans = (cmd & 0x02u) != 0;
    const int is_raw_tex    = is_textured && ((cmd & 0x01u) != 0);
    const unsigned size_mode = (cmd >> 3) & 3u;

    int idx = 1;
    uint32_t xy = psx_cmd[idx++];
    int x = (int32_t)(xy << 21) >> 21;
    int y = (int32_t)(xy << 5) >> 21;

    uint32_t uv_clut = is_textured ? psx_cmd[idx++] : 0;

    int w, h;
    if (size_mode == 0) {
        uint32_t wh = psx_cmd[idx++];
        w = (int)(wh & 0x3FFu);
        h = (int)((wh >> 16) & 0x1FFu);
    } else if (size_mode == 1) {
        w = h = 1;
    } else if (size_mode == 2) {
        w = h = 8;
    } else {
        w = h = 16;
    }
    if (!w || !h)
        return;

    const uint32_t color = psx_cmd[0] & 0xFFFFFFu;
    const int cmd_key = is_raw_tex | (is_semi_trans << 2) |
                        (semi_trans_mode << 3) | (is_textured << 5);

    if (!is_textured) {
        if (__builtin_expect(!is_semi_trans && (gpu_stat & PSX_DISPLAY_RGB24), 0))
            mirror_packed_vram_rect(x, y, w, h, color, draw_band_y);

        const uint32_t key = make_batch_key(BK_SPRITE_FLAT, cmd_key, -1);
        if (__builtin_expect(key != gs_batch.key ||
                             gs_batch.reg_ptr >= gs_batch.reg_limit, 0)) {
            gs_batch_open_inline(key, BK_SPRITE_FLAT, cmd_key, NULL, 0ULL);
        }

        uint64_t *dst = gs_batch.reg_ptr;
        dst[0] = pack_psx_rgbaq_flat(color);
        if (__builtin_expect(gs_hires_active, 0)) {
            int32_t ox_rel = draw_offset_x - gs_hires_ox_sub;
            int32_t oy_rel = draw_offset_y - gs_hires_oy_sub;
            dst[1] = GS_SET_XYZ(hires_coord_fp4(x + ox_rel, gs_hires_sx_fp4),
                                hires_coord_fp4(y + oy_rel, gs_hires_sy_fp4), 0);
            dst[2] = GS_SET_XYZ(hires_coord_fp4(x + w + ox_rel, gs_hires_sx_fp4),
                                hires_coord_fp4(y + h + oy_rel, gs_hires_sy_fp4), 0);
            gs_hires.slots[gs_hires.active_slot].dirty_1x = 1;
        } else {
            const int32_t ox = draw_offset_x + 2048;
            const int32_t oy = draw_offset_y + 2048;
            dst[1] = GS_SET_XYZ((uint32_t)(x + ox) << 4, (uint32_t)(y + oy) << 4, 0);
            dst[2] = GS_SET_XYZ((uint32_t)(x + w + ox) << 4, (uint32_t)(y + h + oy) << 4, 0);
        }
        gs_batch.reg_ptr = dst + 3;
        gs_batch.loops++;
        if (__builtin_expect(!allow_batch, 0))
            batch_flush_inline();
        return;
    }

    gs_tex_binding_t tex;
    if (__builtin_expect(!gs_tex_lookup_inline(tex_page_format, tex_page_x, tex_page_y, &tex), 0))
        gs_tex_resolve(tex_page_format, tex_page_x, tex_page_y, &tex);
    if (__builtin_expect(gs_hires_enabled && !tex.is_csm2, 0)) {
        uint32_t su0 = uv_clut & 0xFFu;
        uint32_t sv0 = (uv_clut >> 8) & 0xFFu;
        if (!tex_flip_x && !tex_flip_y && !tex_win_mask_x && !tex_win_mask_y &&
            su0 + (uint32_t)w <= 256u && sv0 + (uint32_t)h <= 256u) {
            gs_hires_sync_before_vram_read(tex_page_x + (int)su0,
                                           tex_page_y + (int)sv0, w, h);
        } else {
            gs_hires_sync_before_vram_read(tex_page_x, tex_page_y, 256, 256);
        }
    }

    uint64_t want_texclut = tex.is_csm2
        ? GS_SET_TEXCLUT(PSX_VRAM_FBW, (uv_clut >> 16) & 0x3Fu, (uv_clut >> 22) & 0x1FFu)
        : 0ULL;
    uint32_t u0 = uv_clut & 0xFFu;
    uint32_t v0 = (uv_clut >> 8) & 0xFFu;

    if (__builtin_expect(!tex.is_csm2 || tex_flip_x || tex_flip_y ||
                         u0 + (uint32_t)w >= 1024u || v0 + (uint32_t)h >= 1024u, 0)) {
        emit_sprite_special(color, x, y, w, h, uv_clut, cmd_key, &tex, want_texclut);
        return;
    }

    const uint32_t key = make_batch_key(BK_SPRITE_TEX, cmd_key, tex.slot);
    if (__builtin_expect(key != gs_batch.key ||
                         want_texclut != gs_batch.texclut ||
                         tex.was_miss ||
                         gs_batch.reg_ptr >= gs_batch.reg_limit, 0)) {
        gs_batch_open_inline(key, BK_SPRITE_TEX, cmd_key, &tex, want_texclut);
    }

    uint64_t *dst = gs_batch.reg_ptr;
    dst[0] = pack_psx_rgbaq_tex(color);
    dst[1] = GS_SET_UV(u0 << 4, v0 << 4);
    dst[3] = GS_SET_UV((u0 + (uint32_t)w) << 4, (v0 + (uint32_t)h) << 4);
    if (__builtin_expect(gs_hires_active, 0)) {
        int32_t ox_rel = draw_offset_x - gs_hires_ox_sub;
        int32_t oy_rel = draw_offset_y - gs_hires_oy_sub;
        dst[2] = GS_SET_XYZ(hires_coord_fp4(x + ox_rel, gs_hires_sx_fp4),
                            hires_coord_fp4(y + oy_rel, gs_hires_sy_fp4), 0);
        dst[4] = GS_SET_XYZ(hires_coord_fp4(x + w + ox_rel, gs_hires_sx_fp4),
                            hires_coord_fp4(y + h + oy_rel, gs_hires_sy_fp4), 0);
        gs_hires.slots[gs_hires.active_slot].dirty_1x = 1;
    } else {
        const int32_t ox = draw_offset_x + 2048;
        const int32_t oy = draw_offset_y + 2048;
        dst[2] = GS_SET_XYZ((uint32_t)(x + ox) << 4, (uint32_t)(y + oy) << 4, 0);
        dst[4] = GS_SET_XYZ((uint32_t)(x + w + ox) << 4, (uint32_t)(y + h + oy) << 4, 0);
    }
    gs_batch.reg_ptr = dst + 5;
    gs_batch.loops++;
    if (__builtin_expect(!allow_batch, 0))
        batch_flush_inline();
}

/* ── Fill VRAM Rectangle (GP0 0x02) ──────────────────────────────── */
static void set_primitive_dither(int enabled)
{
    if (gs_state.valid && gs_state.dthe == enabled)
        return;
    Push_GIF_Tag(GIF_TAG_LO(1, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_DTHE(enabled), GS_REG_DTHE);
    gs_state.dthe = enabled;
    gs_state.last_cmd_key = -1;
}

static inline void fill_span(int x, int y, int w, int h, uint64_t pixels)
{
    Push_GIF_Data(GS_SET_XYZ((x + 2048) << 4, (y + 2048) << 4, 0), GS_REG_XYZ2);
    Push_GIF_Data(GS_SET_XYZ((x + w + 2048) << 4, (y + h + 2048) << 4, 0), GS_REG_XYZ2);
    if (psx_vram_shadow) {
        for (int row = y; row < y + h; ++row) {
            uint64_t *dst = (uint64_t *)(psx_vram_shadow + row * PSX_VRAM_WIDTH + x);
            for (int i = 0; i < w / 4; ++i)
                dst[i] = pixels;
        }
    }
}

static __attribute__((noinline, cold)) void emit_fill_vram(
    uint32_t rgb, uint32_t xy, uint32_t wh)
{
    batch_flush_inline();
    gs_hires_bind_1x();
    int x = (int)(xy & 0x3F0u);
    int y = (int)((xy >> 16) & 0x1FFu);
    int w = (int)(((wh & 0x3FFu) + 15u) & ~15u);
    int h = (int)((wh >> 16) & 0x1FFu);
    if (!w || !h)
        return;

    uint32_t r = rgb & 255u, g = (rgb >> 8) & 255u, b = (rgb >> 16) & 255u;
    uint32_t pix = (r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10);
    uint32_t pair = pix | (pix << 16);
    uint64_t pixels = (uint64_t)pair | ((uint64_t)pair << 32);

    int first_w = (w < PSX_VRAM_WIDTH - x) ? w : (PSX_VRAM_WIDTH - x);
    int first_h = (h < PSX_VRAM_HEIGHT - y) ? h : (PSX_VRAM_HEIGHT - y);
    int rects = (1 + (first_w < w)) * (1 + (first_h < h));
    int expand = x < draw_clip_x1 || x + w - 1 > draw_clip_x2 ||
                 y < draw_clip_y1 || y + h - 1 > draw_clip_y2 ||
                 ((first_w < w) && draw_clip_x1 > 0) ||
                 ((first_h < h) && draw_clip_y1 > 0);

    set_primitive_dither(0);
    if (mask_set_bit || mask_check_bit) {
        Push_GIF_Tag(GIF_TAG_LO(2, 1, 0, 0, 0, 1), GIF_REG_AD);
        Push_GIF_Data(0, GS_REG_FBA_1);
        Push_GIF_Data(0, GS_REG_TEST_1);
    }

    Push_GIF_Tag(GIF_TAG_LO(2 + 2 * rects + expand, 1, 0, 0, 0, 1), GIF_REG_AD);
    if (expand)
        Push_GIF_Data(GS_SET_SCISSOR(0, PSX_VRAM_WIDTH - 1, 0, PSX_VRAM_HEIGHT - 1),
                      GS_REG_SCISSOR_1);
    Push_GIF_Data(gs_pack_prim(GIF_PRIM_SPRITE), GS_REG_PRIM);
    Push_GIF_Data(GS_SET_RGBAQ(r, g, b, FLAT_ALPHA, 0x3F800000), GS_REG_RGBAQ);
    fill_span(x, y, first_w, first_h, pixels);
    if (first_w < w)
        fill_span(0, y, w - first_w, first_h, pixels);
    if (first_h < h) {
        fill_span(x, 0, first_w, h - first_h, pixels);
        if (first_w < w)
            fill_span(0, 0, w - first_w, h - first_h, pixels);
    }

    ++vram_gen_counter;
    Tex_Cache_DirtyRegion(x, y, w, h);

    if (expand)
        gs_set_scissor(draw_clip_x1, draw_clip_y1, draw_clip_x2, draw_clip_y2);
    if (mask_set_bit || mask_check_bit) {
        gs_set_mask_bit(mask_set_bit, mask_check_bit);
        gs_invalidate_state();
    }
    if (gs_hires_enabled) {
        gs_hires_on_fill_vram(x, y, w, h, r, g, b);
        gs_hires_dirty_route = 1;
    }
}

/* ── Lines (GP0 0x40..0x5F) ──────────────────────────────────────── */
static inline int16_t line_coord(int16_t raw)
{
    return (int16_t)((int32_t)(uint32_t)(uint16_t)raw << 21 >> 21);
}

static __attribute__((noinline, cold)) void emit_line(
    const uint32_t *psx_cmd, uint32_t cmd)
{
    batch_flush_inline();
    const int is_shaded = (cmd & 0x10u) != 0;
    const int is_semi_trans = (cmd & 0x02u) != 0;

    uint32_t c0 = psx_cmd[0] & 0xFFFFFFu;
    uint32_t xy0 = psx_cmd[1];
    int16_t x0 = line_coord((int16_t)(xy0 & 0xFFFFu));
    int16_t y0 = line_coord((int16_t)(xy0 >> 16));

    uint32_t c1 = is_shaded ? (psx_cmd[2] & 0xFFFFFFu) : c0;
    uint32_t xy1 = psx_cmd[2 + is_shaded];
    int16_t x1 = line_coord((int16_t)(xy1 & 0xFFFFu));
    int16_t y1 = line_coord((int16_t)(xy1 >> 16));

    if (y0 > y1 || (y0 == y1 && x0 > x1)) {
        int16_t tx = x0; x0 = x1; x1 = tx;
        int16_t ty = y0; y0 = y1; y1 = ty;
        uint32_t tc = c0; c0 = c1; c1 = tc;
    }

    set_primitive_dither((!gs_dither_override) && dither_enabled);
    uint64_t prim_reg = GIF_PRIM_LINE |
                        (is_shaded ? (1u << 3) : 0u) |
                        (is_semi_trans ? (1u << 6) : 0u);

    Push_GIF_Tag(GIF_TAG_LO(5 + is_semi_trans, 1, 0, 0, 0, 1), GIF_REG_AD);
    if (is_semi_trans) {
        uint64_t alpha = gs_alpha_reg(semi_trans_mode);
        Push_GIF_Data(alpha, GS_REG_ALPHA_1);
        gs_state.alpha = alpha;
    }
    Push_GIF_Data(gs_pack_prim(prim_reg), GS_REG_PRIM);

    if (gs_hires_active) {
        int32_t ox_rel = draw_offset_x - gs_hires_ox_sub;
        int32_t oy_rel = draw_offset_y - gs_hires_oy_sub;
        Push_GIF_Data(pack_psx_rgbaq_flat(c0), GS_REG_RGBAQ);
        Push_GIF_Data(GS_SET_XYZ(hires_coord_fp4((int32_t)x0 + ox_rel, gs_hires_sx_fp4),
                                 hires_coord_fp4((int32_t)y0 + oy_rel, gs_hires_sy_fp4), 0),
                      GS_REG_XYZ2);
        Push_GIF_Data(pack_psx_rgbaq_flat(c1), GS_REG_RGBAQ);
        Push_GIF_Data(GS_SET_XYZ(hires_coord_fp4((int32_t)x1 + ox_rel, gs_hires_sx_fp4),
                                 hires_coord_fp4((int32_t)y1 + oy_rel, gs_hires_sy_fp4), 0),
                      GS_REG_XYZ2);
        gs_hires.slots[gs_hires.active_slot].dirty_1x = 1;
    } else {
        const int32_t ox = draw_offset_x + 2048;
        const int32_t oy = draw_offset_y + 2048;
        Push_GIF_Data(pack_psx_rgbaq_flat(c0), GS_REG_RGBAQ);
        Push_GIF_Data(GS_SET_XYZ((uint32_t)((int32_t)x0 + ox) << 4,
                                 (uint32_t)((int32_t)y0 + oy) << 4, 0),
                      GS_REG_XYZ2);
        Push_GIF_Data(pack_psx_rgbaq_flat(c1), GS_REG_RGBAQ);
        Push_GIF_Data(GS_SET_XYZ((uint32_t)((int32_t)x1 + ox) << 4,
                                 (uint32_t)((int32_t)y1 + oy) << 4, 0),
                      GS_REG_XYZ2);
    }
}

/* ── Top-Level Draw Dispatcher (1-Frame Hot Polygon Path) ────────── */
static __attribute__((noinline, cold)) void emit_pabe_change(int per_pixel)
{
    batch_flush_inline();
    Push_GIF_Tag(GIF_TAG_LO(1, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_PABE(per_pixel), GS_REG_PABE);
    gs_per_pixel_blend = per_pixel;
}

static __attribute__((noinline, cold)) void emit_draw_dual_band(
    const uint32_t *packet, uint32_t cmd)
{
    batch_flush_inline();
    if (draw_clip_y1 > draw_clip_y2)
        return;
    if (draw_clip_y1 < PSX_VRAM_HEIGHT) {
        if ((cmd & 0xE0u) == 0x20u) emit_polygon_inline(packet, cmd, 0);
        else if ((cmd & 0xE0u) == 0x60u) emit_sprite(packet, cmd, 0);
        else if ((cmd & 0xE0u) == 0x40u) emit_line(packet, cmd);
    }

    draw_band_y = PSX_VRAM_HEIGHT;
    int upper_top = (draw_clip_y1 < draw_band_y) ? 0 : (draw_clip_y1 - draw_band_y);
    gs_set_scissor(draw_clip_x1, upper_top, draw_clip_x2, draw_clip_y2 - draw_band_y);
    Push_GIF_Tag(GIF_TAG_LO(1, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_XYOFFSET(2048 << 4, (2048 + draw_band_y) << 4), GS_REG_XYOFFSET_1);
    if ((cmd & 0xE0u) == 0x20u) emit_polygon_inline(packet, cmd, 0);
    else if ((cmd & 0xE0u) == 0x60u) emit_sprite(packet, cmd, 0);
    else if ((cmd & 0xE0u) == 0x40u) emit_line(packet, cmd);

    draw_band_y = 0;
    Push_GIF_Tag(GIF_TAG_LO(1, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_XYOFFSET(2048 << 4, 2048 << 4), GS_REG_XYOFFSET_1);
    gs_set_scissor(draw_clip_x1, draw_clip_y1, draw_clip_x2, draw_clip_y2);
}

void gs_draw_packet(const uint32_t *packet, int allow_batch)
{
    const uint32_t cmd = packet[0] >> 24;

    if (cmd == 0x02u) {
        emit_fill_vram(packet[0], packet[1], packet[2]);
        return;
    }

    if (__builtin_expect(gs_hires_dirty_route, 0))
        gs_hires_route_draw();

    if (__builtin_expect((cmd >= 0x20u) && (cmd & 2u), 0)) {
        int per_pixel = ((cmd & 0xE0u) != 0x40u) && ((cmd & 4u) != 0);
        if (__builtin_expect(gs_per_pixel_blend != per_pixel, 0))
            emit_pabe_change(per_pixel);
    }

    if (__builtin_expect((cmd & 0xE0u) == 0x20u, 1)) {
        if (cmd & 4u) {
            unsigned tpage = packet[4 + !!(cmd & 0x10u)] >> 16;
            tex_page_x = (int)((tpage & 15u) * 64u);
            tex_page_y = (int)(((tpage >> 4) & 1u) * 256u);
            semi_trans_mode = (int)((tpage >> 5) & 3u);
            tex_page_format = (int)gpu_texture_format(tpage);
            gpu_stat = (gpu_stat & ~0x81FFu) | (tpage & 0x1FFu);
            if (__builtin_expect(gp1_allow_2mb, 0))
                gpu_stat |= (tpage & 0x800u) << 4;
        }
        if (__builtin_expect(polygon_over_limit(packet, cmd), 0))
            return;
        if (__builtin_expect(draw_clip_y2 < PSX_VRAM_HEIGHT, 1)) {
            emit_polygon_inline(packet, cmd, allow_batch);
            return;
        }
        emit_draw_dual_band(packet, cmd);
        return;
    }

    if (__builtin_expect(draw_clip_y2 >= PSX_VRAM_HEIGHT, 0)) {
        emit_draw_dual_band(packet, cmd);
        return;
    }

    if ((cmd & 0xE0u) == 0x60u)
        emit_sprite(packet, cmd, allow_batch);
    else if ((cmd & 0xE0u) == 0x40u)
        emit_line(packet, cmd);
}
