/*
 * EmotionPSX — PS2 GIF Double-Buffered Packet Engine & GS Initialization
 */
#include "gs.h"
#include "scanout.h"
#include "ee-profile.h"
#include "runner-hooks.h"
#include <malloc.h>
#include <stdio.h>

/* Double-buffered 128-bit aligned GIF DMA packet ring */
unsigned __int128 gif_packet_buf[2][GIF_BUFFER_SIZE] __attribute__((aligned(128)));
gif_qword_t *fast_gif_ptr = (gif_qword_t *)&gif_packet_buf[0][0];
gif_qword_t *gif_buffer_end_safe =
    (gif_qword_t *)&gif_packet_buf[0][0] + (GIF_BUFFER_SIZE - GIF_BUFFER_GUARD);
int current_buffer = 0;

/* Core GPU state visible across renderer & scanout */
uint32_t gpu_stat = 0x14802000u;
volatile int gpu_pending_vblank_flush = 0;
uint16_t *psx_vram_shadow = NULL;

int draw_offset_x = 0, draw_offset_y = 0;
int draw_clip_x1 = 0, draw_clip_y1 = 0, draw_clip_x2 = 1023, draw_clip_y2 = 511;
int disp_range_y1 = 16, disp_range_y2 = 256;
int display_start_x = 0, display_start_y = 0;

int tex_page_x = 0, tex_page_y = 0, tex_page_format = 0;
int semi_trans_mode = 0, dither_enabled = 0;
#ifdef GAME_DITHER_OFF
int gs_dither_override = GAME_DITHER_OFF;
#else
int gs_dither_override = 0;
#endif
int tex_flip_x = 0, tex_flip_y = 0;
uint32_t tex_win_mask_x = 0, tex_win_mask_y = 0;
uint32_t tex_win_off_x = 0, tex_win_off_y = 0;

int mask_set_bit = 0, mask_check_bit = 0;
uint64_t cached_base_test = 0;
int gp1_allow_2mb = 0;

void Flush_GIF(void)
{
    if (__builtin_expect(gs_batch_is_active(), 0))
        Prim_FlushBatch();

    gif_qword_t *base = gif_buf_base(current_buffer);
    int qwc = (int)(fast_gif_ptr - base);
    if (qwc <= 0)
        return;

    ps2_dma_wait_fast();
    ps2_dma_send_normal_uncached(PS2_DMA_GIF, base, (unsigned)qwc);

    current_buffer ^= 1;
    fast_gif_ptr = gif_buf_base(current_buffer);
    gif_buffer_end_safe = fast_gif_ptr + (GIF_BUFFER_SIZE - GIF_BUFFER_GUARD);
}

void Flush_GIF_Sync(void)
{
    Flush_GIF();
    ps2_dma_wait_fast();
}

void GPU_FlushSync(void)
{
    Flush_GIF_Sync();
}

void gpu_set_dither_override(int force_off)
{
    int want = force_off ? 1 : 0;
    if (gs_dither_override == want)
        return;
    gs_dither_override = want;
    gs_invalidate_state();
}

void GPU_VBlank(void)
{
    enum cost scope = profile_switch(COST_VBLANK);
    gpu_pending_vblank_flush = 1;
    gpu_stat ^= 0x80000000u;
    profile_switch(scope);
    runner_on_vblank();
}

void gs_set_scissor(int x1, int y1, int x2, int y2)
{
    Prim_FlushBatch();
    if (y1 >= PSX_VRAM_HEIGHT) {
        y1 = 1;
        y2 = 0;
    }
    if (y2 >= PSX_VRAM_HEIGHT)
        y2 = PSX_VRAM_HEIGHT - 1;
    Push_GIF_Tag(GIF_TAG_LO(1, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_SCISSOR(x1, x2, y1, y2), GS_REG_SCISSOR_1);
}

void gs_set_mask_bit(int set, int check)
{
    Prim_FlushBatch();
    Push_GIF_Tag(GIF_TAG_LO(2, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_FBA(set), GS_REG_FBA_1);
    Push_GIF_Data(gs_base_test(), GS_REG_TEST_1);
    (void)check;
}

void gs_clear_vram(int clip_x1, int clip_y1, int clip_x2, int clip_y2)
{
    gs_hires_bind_1x();
    hires_tracker_invalidate_all(&gs_hires);
    if (gs_hires_enabled)
        gs_hires_dirty_route = 1;
    Prim_FlushBatch();
    Push_GIF_Tag(GIF_TAG_LO(5, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_SCISSOR(0, PSX_VRAM_WIDTH - 1, 0, PSX_VRAM_HEIGHT - 1),
                  GS_REG_SCISSOR_1);
    Push_GIF_Data(gs_pack_prim(GIF_PRIM_SPRITE), GS_REG_PRIM);
    Push_GIF_Data(GS_SET_RGBAQ(0, 0, 0, 0, 0x3F800000), GS_REG_RGBAQ);
    Push_GIF_Data(GS_SET_XYZ(2048 << 4, 2048 << 4, 0), GS_REG_XYZ2);
    Push_GIF_Data(GS_SET_XYZ((PSX_VRAM_WIDTH + 2048) << 4,
                             (PSX_VRAM_HEIGHT + 2048) << 4, 0),
                  GS_REG_XYZ2);
    Flush_GIF();

    gs_set_scissor(clip_x1, clip_y1, clip_x2, clip_y2);
    Flush_GIF();
}

void gs_update_display(void)
{
    static const int widths[4] = {256, 320, 512, 640};
    int width = disp_hres368 ? 368 : widths[disp_hres & 3u];
    const int repeat_y = disp_vres ? 1 : 2;
    const int lines = (disp_range_y2 - disp_range_y1) * ((int)disp_vres + 1) * repeat_y;
    if (lines <= 0)
        return;

#if (defined(GAME_OUTPUT_480P) && GAME_OUTPUT_480P) || (defined(GAME_OSD) && GAME_OSD)
    int repeat_x, dx, height, dy;
    if (SCANOUT_IS_480P()) {
        width = (int)progressive_scanout_width((unsigned)width, lines / repeat_y);
        repeat_x = 1440 / width;
        dx = 232 + (1440 - width * repeat_x) / 2;
        height = lines > 480 ? 480 : lines;
        dy = 35 + (480 - height) / 2;
    } else {
        repeat_x = (2560 + width / 2) / width;
        dx = 650 + (2560 - width * repeat_x) / 2;
        height = lines;
        dy = disp_range_y1 * 2 + 18;
    }
#else
    const int repeat_x = (2560 + width / 2) / width;
    const int dx = 650 + (2560 - width * repeat_x) / 2;
    const int height = lines;
    const int dy = disp_range_y1 * 2 + 18;
#endif
    const uint64_t display = GS_SET_DISPLAY(dx, dy, repeat_x - 1, repeat_y - 1,
                                            width * repeat_x - 1, height - 1);
    scanout_set_geometry(display);
}

static void gs_setup_environment(void)
{
    gs_invalidate_state();
#ifdef _EE
    /* Ensure zero stale cached lines of gif_packet_buf remain before UCAB writes. */
    FlushCache(0);
#endif
    fast_gif_ptr = gif_buf_base(current_buffer);
    gif_buffer_end_safe = fast_gif_ptr + (GIF_BUFFER_SIZE - GIF_BUFFER_GUARD);

    Push_GIF_Tag(GIF_TAG_LO(16, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_FRAME(0, PSX_VRAM_FBW, PSX_VRAM_PSM, 0), GS_REG_FRAME_1);
    Push_GIF_Data(GS_SET_ZBUF(0, 0, 1), GS_REG_ZBUF_1);
    Push_GIF_Data(GS_SET_PRMODECONT(1), GS_REG_PRMODECONT);
    Push_GIF_Data(GS_SET_XYOFFSET(2048 << 4, 2048 << 4), GS_REG_XYOFFSET_1);
    Push_GIF_Data(GS_SET_SCISSOR(0, PSX_VRAM_WIDTH - 1, 0, PSX_VRAM_HEIGHT - 1),
                  GS_REG_SCISSOR_1);
    Push_GIF_Data(GS_SET_TEST(1, 1, 0, 0, 0, 0, 1, 1), GS_REG_TEST_1);
    Push_GIF_Data(GS_SET_FOGCOL(0, 0, 0), GS_REG_FOGCOL);
    Push_GIF_Data(GS_SET_PABE(1), GS_REG_PABE);
    Push_GIF_Data(GS_SET_ALPHA(0, 1, 2, 1, 0x58), GS_REG_ALPHA_1);
    Push_GIF_Data(GS_SET_DTHE(0), GS_REG_DTHE);
    /* Exact PS1 4x4 signed Bayer dither matrix (SDK GS_SET_DIMX drops sign bit). */
    Push_GIF_Data(UINT64_C(0x6273041573621504), GS_REG_DIMX);
    Push_GIF_Data(GS_SET_COLCLAMP(1), GS_REG_COLCLAMP);
    Push_GIF_Data(GS_SET_FBA(0), GS_REG_FBA_1);
    Push_GIF_Data(GS_SET_TEX1(1, 0, 0, 0, 0, 0, 0), GS_REG_TEX1_1);
    Push_GIF_Data(GS_SET_CLAMP(0, 0, 0, 0, 0, 0), GS_REG_CLAMP_1);
    /* CT16S alpha expansion: STP=0 non-zero -> 0x40 (opaque), 0x0000 -> 0 (skip), STP=1 -> 0x80 (blend). */
    Push_GIF_Data(GS_SET_TEXA(0x40, 1, 0x80), GS_REG_TEXA);
    Flush_GIF();
}

void GPU_Init(void)
{
    ps2_dma_init_gif();

    /* Prime COP0 condition bit used by ps2_dma_wait_fast. */
    static unsigned __int128 nop_gif __attribute__((aligned(16)));
    nop_gif = 0;
    ps2_dma_send_normal(PS2_DMA_GIF, &nop_gif, 1);
    ps2_dma_wait(PS2_DMA_GIF);

    if (!psx_vram_shadow) {
        psx_vram_shadow = (uint16_t *)memalign(64, PSX_VRAM_WIDTH * PSX_VRAM_HEIGHT * sizeof(uint16_t));
        if (!psx_vram_shadow)
            printf("GPU: failed to allocate shadow VRAM\n");
    }
    if (psx_vram_shadow)
        memset(psx_vram_shadow, 0, PSX_VRAM_WIDTH * PSX_VRAM_HEIGHT * sizeof(uint16_t));

#if (defined(GAME_OUTPUT_480P) && GAME_OUTPUT_480P) || (defined(GAME_OSD) && GAME_OSD)
    if (SCANOUT_IS_480P())
        ps2_gs_init(1, 640, 480, PSX_VRAM_PSM);
    else
        ps2_gs_init(0, 640, 448, PSX_VRAM_PSM);
#else
    ps2_gs_init(0, 640, 448, PSX_VRAM_PSM);
#endif

    const uint64_t dispfb = GS_SET_DISPFB(0, PSX_VRAM_FBW, PSX_VRAM_PSM, 0, 0);
    *GS_REG_DISPFB1 = dispfb;
    *GS_REG_DISPFB2 = dispfb;

    gs_tex_init();
    gs_hires_init();
    gs_setup_environment();
    gs_clear_vram(draw_clip_x1, draw_clip_y1, draw_clip_x2, draw_clip_y2);
}
