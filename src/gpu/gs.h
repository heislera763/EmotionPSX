/*
 * EmotionPSX — Internal PS2 Graphics Synthesizer (GS) Renderer State & Helpers
 */
#ifndef EMOTION_GS_H
#define EMOTION_GS_H

#include "gpu.h"
#include "emotion.h"
#include "ps2-hw.h"
#include "hires-layout.h"
#include <stdint.h>
#include <string.h>

#define PSX_VRAM_PSM     GS_PSM_16S
#define GIF_BUFFER_SIZE  16384
#define GIF_BUFFER_GUARD 1088
#define GS_IMAGE_BATCH   1000

typedef struct __attribute__((aligned(16))) {
    uint64_t d0;
    uint64_t d1;
} gif_qword_t;

/* Compile-time guard: PS2 GIF ignores PRE/PRIM when FLG != PACKED (0). */
#define GIF_TAG_LO(nloop, eop, pre, prim, flg, nreg)                       \
    ((void)sizeof(char[1 - 2 * (((pre) != 0) && ((flg) != 0))]),           \
     (((uint64_t)(nloop) & 0x7FFFULL) |                                    \
      (((uint64_t)(eop) & 1ULL) << 15) |                                   \
      (((uint64_t)(pre) & 1ULL) << 46) |                                   \
      (((uint64_t)(prim) & 0x7FFULL) << 47) |                              \
      (((uint64_t)(flg) & 3ULL) << 58) |                                   \
      (((uint64_t)(nreg) & 15ULL) << 60)))

/* REGLIST register-sequence builders (up to 16 4-bit register descriptors). */
#define GS_REGS2(r0,r1) \
    ((uint64_t)(r0) | ((uint64_t)(r1) << 4))
#define GS_REGS3(r0,r1,r2) \
    (GS_REGS2(r0,r1) | ((uint64_t)(r2) << 8))
#define GS_REGS4(r0,r1,r2,r3) \
    (GS_REGS3(r0,r1,r2) | ((uint64_t)(r3) << 12))
#define GS_REGS5(r0,r1,r2,r3,r4) \
    (GS_REGS4(r0,r1,r2,r3) | ((uint64_t)(r4) << 16))
#define GS_REGS6(r0,r1,r2,r3,r4,r5) \
    (GS_REGS5(r0,r1,r2,r3,r4) | ((uint64_t)(r5) << 20))
#define GS_REGS7(r0,r1,r2,r3,r4,r5,r6) \
    (GS_REGS6(r0,r1,r2,r3,r4,r5) | ((uint64_t)(r6) << 24))
#define GS_REGS8(r0,r1,r2,r3,r4,r5,r6,r7) \
    (GS_REGS7(r0,r1,r2,r3,r4,r5,r6) | ((uint64_t)(r7) << 28))
#define GS_REGS9(r0,r1,r2,r3,r4,r5,r6,r7,r8) \
    (GS_REGS8(r0,r1,r2,r3,r4,r5,r6,r7) | ((uint64_t)(r8) << 32))
#define GS_REGS12(r0,r1,r2,r3,r4,r5,r6,r7,r8,r9,r10,r11) \
    (GS_REGS9(r0,r1,r2,r3,r4,r5,r6,r7,r8) |              \
     ((uint64_t)(r9) << 36) | ((uint64_t)(r10) << 40) | ((uint64_t)(r11) << 44))

/* Both direct-color TPAGE encodings (2 and 3) select 15-bit direct texels. */
static inline unsigned gpu_texture_format(unsigned tpage)
{
    unsigned depth = (tpage >> 7) & 3u;
    return depth >= 2u ? 2u : depth;
}

static inline unsigned gpu_copy_width(uint32_t dims)
{
    return ((dims - 1u) & (PSX_VRAM_WIDTH - 1u)) + 1u;
}

static inline unsigned gpu_copy_height(uint32_t dims)
{
    return (((dims >> 16) - 1u) & (PSX_VRAM_HEIGHT - 1u)) + 1u;
}

static inline unsigned gpu_upload_words(uint32_t dims)
{
    return (gpu_copy_width(dims) * gpu_copy_height(dims) + 1u) / 2u;
}

/* ── Tracked GS Hardware Register State ──────────────────────────── */
typedef struct {
    uint64_t tex0;
    uint64_t test;
    uint64_t alpha;
    uint64_t clamp;
    uint64_t texclut;
    int dthe;
    int valid;
    int last_cmd_key;
    int last_tex_slot;
} gs_state_t;

/* ── Shared Renderer State ───────────────────────────────────────── */
extern unsigned __int128 gif_packet_buf[2][GIF_BUFFER_SIZE];
extern gif_qword_t *fast_gif_ptr;
extern gif_qword_t *gif_buffer_end_safe;
extern int current_buffer;

/* Write-only Uncached Accelerated (UCAB 0x30000000) view of the double-buffered
 * GIF packet ring: eliminates D-cache read-for-ownership pollution and SyncDCache. */
static inline gif_qword_t *gif_buf_base(int buf)
{
#ifdef _EE
    return (gif_qword_t *)(((uintptr_t)&gif_packet_buf[buf][0] & 0x0FFFFFFFu) | 0x30000000u);
#else
    return (gif_qword_t *)&gif_packet_buf[buf][0];
#endif
}

extern gs_state_t gs_state;
extern uint16_t *psx_vram_shadow;
extern uint32_t vram_gen_counter;

/* Drawing environment & display state (also read by scanout.c) */
extern int draw_offset_x, draw_offset_y;
extern int draw_clip_x1, draw_clip_y1, draw_clip_x2, draw_clip_y2;
extern int disp_range_y1, disp_range_y2;
extern int display_start_x, display_start_y;

extern int tex_page_x, tex_page_y, tex_page_format;
extern int semi_trans_mode, dither_enabled;
extern int tex_flip_x, tex_flip_y;
extern uint32_t tex_win_mask_x, tex_win_mask_y, tex_win_off_x, tex_win_off_y;

extern int mask_set_bit, mask_check_bit;
extern uint64_t cached_base_test;
extern int gp1_allow_2mb;

/* Command FIFO & VRAM transfer state */
extern int gpu_cmd_remaining;
extern int gpu_transfer_words;
extern int polyline_active;
extern const uint8_t gpu_cmd_size[256];

/* ── Inline GS Helpers ───────────────────────────────────────────── */
static inline uint64_t gs_alpha_reg(int mode)
{
    switch (mode & 3) {
    case 0:  return GS_SET_ALPHA(0, 1, 2, 1, 0x58); /* 0.5*B + 0.5*F */
    case 1:  return GS_SET_ALPHA(0, 2, 2, 1, 0x80); /* 1.0*B + 1.0*F */
    case 2:  return GS_SET_ALPHA(1, 0, 2, 2, 0x80); /* 1.0*B - 1.0*F */
    default: return GS_SET_ALPHA(0, 2, 2, 1, 0x20); /* 1.0*B + 0.25*F */
    }
}

static inline uint64_t gs_base_test(void)
{
    return GS_SET_TEST(0, 0, 0, 0, mask_check_bit, 0, 0, 0);
}

static inline uint64_t gs_pack_prim(uint64_t v)
{
    return GS_SET_PRIM((v) & 7u, ((v) >> 3) & 1u, ((v) >> 4) & 1u,
                       ((v) >> 5) & 1u, ((v) >> 6) & 1u, ((v) >> 7) & 1u,
                       ((v) >> 8) & 1u, ((v) >> 9) & 1u, ((v) >> 10) & 1u);
}

static inline uint32_t gs_apply_tex_win_u(uint32_t u)
{
    if (!tex_win_mask_x) return u;
    return (u & ~(tex_win_mask_x * 8u)) | ((tex_win_off_x & tex_win_mask_x) * 8u);
}

static inline uint32_t gs_apply_tex_win_v(uint32_t v)
{
    if (!tex_win_mask_y) return v;
    return (v & ~(tex_win_mask_y * 8u)) | ((tex_win_off_y & tex_win_mask_y) * 8u);
}

static inline uint64_t gs_tex_win_clamp(void)
{
    if (!tex_win_mask_x && !tex_win_mask_y)
        return GS_SET_CLAMP(0, 0, 0, 0, 0, 0);
    uint32_t minu = ~(tex_win_mask_x * 8u) & 0xFFu;
    uint32_t maxu = (tex_win_off_x & tex_win_mask_x) * 8u;
    uint32_t minv = ~(tex_win_mask_y * 8u) & 0xFFu;
    uint32_t maxv = (tex_win_off_y & tex_win_mask_y) * 8u;
    return GS_SET_CLAMP(3, 3, minu, maxu, minv, maxv);
}

/* ── gs-gif.c ────────────────────────────────────────────────────── */
void Flush_GIF(void);
void Flush_GIF_Sync(void);
void gs_update_display(void);
void gs_set_scissor(int x1, int y1, int x2, int y2);
void gs_set_mask_bit(int set, int check);
void gs_clear_vram(int clip_x1, int clip_y1, int clip_x2, int clip_y2);

static inline void Push_GIF_Tag(uint64_t tag_lo, uint64_t tag_hi)
{
    if (__builtin_expect(fast_gif_ptr >= gif_buffer_end_safe, 0))
        Flush_GIF();
    *(unsigned __int128 *)fast_gif_ptr =
        ((unsigned __int128)tag_hi << 64) | (unsigned __int128)tag_lo;
    fast_gif_ptr++;
}

static inline void Push_GIF_Data(uint64_t d0, uint64_t d1)
{
    *(unsigned __int128 *)fast_gif_ptr =
        ((unsigned __int128)d1 << 64) | (unsigned __int128)d0;
    fast_gif_ptr++;
}

/* ── gs-vram.c ───────────────────────────────────────────────────── */
void gs_vram_start_transfer(int x, int y, int w, int h);
void gs_vram_write_word(uint32_t word);
void gs_vram_write_block(const uint32_t *data, unsigned words);
void gs_vram_flush_writes(void);
void gs_vram_discard_writes(void);
void gs_vram_upload_shadow(int x, int y, int w, int h);
void gs_vram_upload_fast(uint32_t coords, uint32_t dims,
                         const uint32_t *data_ptr, uint32_t word_count);
void gs_vram_copy(int sx, int sy, int dx, int dy, int w, int h);
int  gs_vram_readback(int x, int y, int w, int h);
void gs_vram_start_read(int x, int y, int w, int h);
void gs_vram_set_idle_read(uint32_t value);
void gs_vram_query_info(uint32_t preserve_mask, uint32_t value);
void gs_vram_reset_read_if_idle(void);
int  gs_vram_read_active(void);

/* ── gs-texcache.c ───────────────────────────────────────────────── */
typedef struct {
    int slot;       /* 0..95 direct-mapped key (format*32 + y*16 + x) */
    int is_csm2;    /* 1 = PSMT4/PSMT8 with CSM2 CLUT; 0 = 15BPP direct VRAM */
    int tbp0;       /* GS texture base block (valid when is_csm2 == 1) */
    int was_miss;   /* 1 if GS texture page was just uploaded (needs TEXFLUSH) */
} gs_tex_binding_t;

typedef struct {
    uint8_t  valid;
    uint8_t  is_csm2;
    uint16_t tbp0;
    uint32_t page_gen;
    uint32_t global_gen;
} gs_prim_tex_slot_t;

extern gs_prim_tex_slot_t gs_prim_tex[96];

void gs_tex_init(void);
void gs_tex_clear_all(void);
void gs_tex_resolve(int tex_format, int page_x, int page_y, gs_tex_binding_t *out);

static inline int gs_tex_lookup_inline(int tex_format, int page_x, int page_y,
                                       gs_tex_binding_t *out)
{
    const int idx = (tex_format << 5) | ((page_y >> 8) << 4) | (page_x >> 6);
    const gs_prim_tex_slot_t *e = &gs_prim_tex[idx];
    if (__builtin_expect(e->valid && e->global_gen == vram_gen_counter, 1)) {
        out->slot = idx;
        out->is_csm2 = e->is_csm2;
        out->tbp0 = e->tbp0;
        out->was_miss = 0;
        return 1;
    }
    return 0;
}
void Tex_Cache_DirtyRegion(int x, int y, int w, int h);
void Tex_Cache_ReserveScanout(unsigned bytes);

/* ── gs-draw.c ───────────────────────────────────────────────────── */
void gs_draw_packet(const uint32_t *packet, int allow_batch);
void gs_clear_clut_cache(void);
void gs_invalidate_state(void);
void gs_invalidate_cmd_key(void);
int  gs_batch_is_active(void);
void Prim_FlushBatch(void);

/* ── gs-cmd.c ────────────────────────────────────────────────────── */
void gs_process_dma_block(uint32_t *data_ptr, uint32_t word_count);

/* ── gs-hires.c ──────────────────────────────────────────────────── */
extern struct hires_tracker gs_hires;
extern int gs_hires_active;
extern int gs_hires_dirty_route;
extern int gs_hires_ox_sub, gs_hires_oy_sub;
extern int gs_hires_sx_fp4, gs_hires_sy_fp4;

void gs_hires_init(void);
void gs_hires_bind_1x(void);
void gs_hires_on_draw_area(void);
void gs_hires_on_display_start(int x, int y);
void gs_hires_route_draw(void);
void gs_hires_on_vram_write(int x, int y, int w, int h);
void gs_hires_on_fill_vram(int x, int y, int w, int h, uint32_t r, uint32_t g, uint32_t b);
void gs_hires_sync_before_vram_read(int x, int y, int w, int h);
int  gs_hires_find_scanout_slot(int disp_x, int disp_y, int disp_w, int disp_h);
int  gs_hires_promote_scanout_slot(int disp_x, int disp_y, int disp_w, int disp_h);
void gs_hires_sync_all_to_vram(void);
void gs_hires_invalidate_bank(unsigned base);
void gs_hires_blit_slot_to_bank(const struct hires_slot *s, unsigned dst_base, unsigned dst_stride);

#endif /* EMOTION_GS_H */
