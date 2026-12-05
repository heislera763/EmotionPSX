/*
 * EmotionPSX — PS1 GP0 / GP1 Command Processor & GPUSTAT
 */
#include "gs.h"
#include "psx_timers.h"
#include "runner-hooks.h"

/* O(1) GP0 command word counts (0 = variable-length / special). */
const uint8_t gpu_cmd_size[256] = {
    /* 0x00-0x1F: NOP / FillRect / IRQ */
    1,1,3,1, 1,1,1,1, 1,1,1,1, 1,1,1,1,
    1,1,1,1, 1,1,1,1, 1,1,1,1, 1,1,1,1,
    /* 0x20-0x2F: Flat polygons */
    4,4,4,4, 7,7,7,7, 5,5,5,5, 9,9,9,9,
    /* 0x30-0x3F: Gouraud polygons */
    6,6,6,6, 9,9,9,9, 8,8,8,8, 12,12,12,12,
    /* 0x40-0x4F: Flat lines (40-47) / polylines (48-4F) */
    3,3,3,3, 3,3,3,3, 0,0,0,0, 0,0,0,0,
    /* 0x50-0x5F: Shaded lines (50-57) / polylines (58-5F) */
    4,4,4,4, 4,4,4,4, 0,0,0,0, 0,0,0,0,
    /* 0x60-0x6F: Variable & 1x1 rectangles */
    3,3,3,3, 4,4,4,4, 2,2,2,2, 3,3,3,3,
    /* 0x70-0x7F: 8x8 & 16x16 rectangles */
    2,2,2,2, 3,3,3,3, 2,2,2,2, 3,3,3,3,
    /* 0x80-0x9F: VRAM-to-VRAM copy */
    4,4,4,4, 4,4,4,4, 4,4,4,4, 4,4,4,4,
    4,4,4,4, 4,4,4,4, 4,4,4,4, 4,4,4,4,
    /* 0xA0-0xAF: LoadImage (variable) */
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    /* 0xB0-0xBF: Reserved */
    1,1,1,1, 1,1,1,1, 1,1,1,1, 1,1,1,1,
    /* 0xC0-0xCF: StoreImage (special) */
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    /* 0xD0-0xFF: Reserved / Environment (E1-E6) */
    1,1,1,1, 1,1,1,1, 1,1,1,1, 1,1,1,1,
    1,1,1,1, 1,1,1,1, 1,1,1,1, 1,1,1,1,
    1,1,1,1, 1,1,1,1, 1,1,1,1, 1,1,1,1,
};

/* Command accumulation & streaming state */
int gpu_cmd_remaining = 0;
int gpu_transfer_words = 0;
int polyline_active = 0;

static uint32_t gpu_cmd_buf[16];
static int gpu_cmd_ptr = 0;

/* LoadImage streaming coordinates */
static int vram_tx_x = 0, vram_tx_y = 0, vram_tx_w = 0, vram_tx_h = 0;
static int vram_tx_pixel = 0;
static unsigned vram_upload_x = 0, vram_upload_y = 0;
static int wrapped_upload = 0;

/* Polyline continuation state */
static int polyline_shaded = 0;
static int polyline_semi_trans = 0;
static int polyline_expect_color = 0;
static uint32_t polyline_prev_color = 0, polyline_next_color = 0;
static int16_t polyline_prev_x = 0, polyline_prev_y = 0;

/* Raw E-register values for GP1(10h) info queries */
static uint32_t raw_tex_window = 0;
static uint32_t raw_draw_area_tl = 0;
static uint32_t raw_draw_area_br = 0;
static uint32_t raw_draw_offset = 0;

/* Cached register words to suppress redundant state updates & batch flushes */
static uint32_t cache_e1 = 0xFFFFFFFFu;
static uint32_t cache_e3 = 0xFFFFFFFFu;
static uint32_t cache_e4 = 0xFFFFFFFFu;
static uint32_t cache_e5 = 0xFFFFFFFFu;
static uint32_t cache_gp1_05 = 0xFFFFFFFFu;
static uint32_t cache_gp1_06 = 0xFFFFFFFFu;
static uint32_t cache_gp1_07 = 0xFFFFFFFFu;
static uint32_t cache_gp1_08 = 0xFFFFFFFFu;

static void clear_param_cache(void)
{
    cache_e1 = cache_e3 = cache_e4 = cache_e5 = 0xFFFFFFFFu;
    cache_gp1_05 = cache_gp1_06 = cache_gp1_07 = cache_gp1_08 = 0xFFFFFFFFu;
}

static inline uint16_t write_shadow_pixel(unsigned x, unsigned y, uint16_t pixel)
{
    uint16_t *dst = psx_vram_shadow + (y & 511u) * PSX_VRAM_WIDTH + (x & 1023u);
    if (mask_check_bit && (*dst & 0x8000u))
        return *dst;
    *dst = pixel;
    return pixel;
}

static void flush_wrapped_upload(void)
{
    unsigned pixels = (unsigned)vram_tx_pixel;
    unsigned total = (unsigned)vram_tx_w * (unsigned)vram_tx_h;
    if (pixels > total)
        pixels = total;
    unsigned rows = pixels / (unsigned)vram_tx_w;
    unsigned tail = pixels % (unsigned)vram_tx_w;
    if (rows)
        gs_vram_upload_shadow(vram_tx_x, vram_tx_y, vram_tx_w, (int)rows);
    if (tail)
        gs_vram_upload_shadow(vram_tx_x, vram_tx_y + (int)rows, (int)tail, 1);
    wrapped_upload = 0;
}

static void discard_pending_upload(void)
{
    if (!gpu_transfer_words)
        return;
    if (!wrapped_upload)
        gs_vram_discard_writes();
    unsigned rows = (unsigned)vram_tx_pixel / (unsigned)vram_tx_w;
    unsigned tail = (unsigned)vram_tx_pixel % (unsigned)vram_tx_w;
    if (rows)
        gs_vram_readback(vram_tx_x, vram_tx_y, vram_tx_w, (int)rows);
    if (tail)
        gs_vram_readback(vram_tx_x, vram_tx_y + (int)rows, (int)tail, 1);
}

static void finish_vram_upload(void)
{
    if (wrapped_upload) {
        flush_wrapped_upload();
        gs_hires_on_vram_write(vram_tx_x, vram_tx_y, vram_tx_w, vram_tx_h);
        return;
    }
    gs_vram_flush_writes();
    gs_hires_on_vram_write(vram_tx_x, vram_tx_y, vram_tx_w, vram_tx_h);
}

static unsigned write_vram_block(const uint32_t *data, unsigned available)
{
    if (gpu_transfer_words < 8 || available < 8 || gpu_pending_vblank_flush ||
        !psx_vram_shadow || mask_set_bit || mask_check_bit ||
        vram_tx_w <= 0 || (vram_tx_w & 1) ||
        vram_tx_x + vram_tx_w > PSX_VRAM_WIDTH ||
        vram_tx_y + vram_tx_h > PSX_VRAM_HEIGHT)
        return 0;

    unsigned words = (unsigned)gpu_transfer_words;
    if (words > available)
        words = available;

    unsigned rem = words;
    const uint32_t *src = data;
    unsigned row_end = (unsigned)(vram_tx_x + vram_tx_w);
    while (rem) {
        unsigned room = (row_end - vram_upload_x) / 2u;
        unsigned chunk = (rem < room) ? rem : room;
        uint16_t *dst = psx_vram_shadow + vram_upload_y * PSX_VRAM_WIDTH + vram_upload_x;
        memcpy(dst, src, chunk * sizeof(*src));
        src += chunk;
        rem -= chunk;
        vram_upload_x += chunk * 2u;
        if (vram_upload_x == row_end) {
            vram_upload_x = (unsigned)vram_tx_x;
            ++vram_upload_y;
        }
    }
    vram_tx_pixel += (int)(words * 2u);
    gs_vram_write_block(data, words);
    gpu_transfer_words -= (int)words;
    if (gpu_transfer_words == 0)
        finish_vram_upload();
    return words;
}

void GPU_WriteGP0(uint32_t data)
{
    gpu_pending_vblank_flush = 0;

    /* Streaming CPU->VRAM image payload */
    if (gpu_transfer_words > 0) {
        if (psx_vram_shadow && vram_tx_w > 0) {
            uint32_t pixels = data | (mask_set_bit ? 0x80008000u : 0u);
            unsigned total = (unsigned)vram_tx_w * (unsigned)vram_tx_h;
            for (unsigned shift = 0; shift < 32 && (unsigned)vram_tx_pixel < total; shift += 16) {
                unsigned x = vram_upload_x, y = vram_upload_y;
                if (++vram_upload_x == (unsigned)(vram_tx_x + vram_tx_w)) {
                    vram_upload_x = (unsigned)vram_tx_x;
                    ++vram_upload_y;
                }
                uint32_t px = write_shadow_pixel(x, y, (uint16_t)(pixels >> shift));
                data = (data & ~(0xFFFFu << shift)) | (px << shift);
                ++vram_tx_pixel;
            }
        }
        if (!wrapped_upload)
            gs_vram_write_word(data);
        if (--gpu_transfer_words == 0)
            finish_vram_upload();
        return;
    }

    /* Polyline vertex/color continuation */
    if (polyline_active) {
        if ((data & 0xF000F000u) == 0x50005000u) {
            polyline_active = 0;
            return;
        }
        if (polyline_shaded && polyline_expect_color) {
            polyline_next_color = data & 0xFFFFFFu;
            polyline_expect_color = 0;
        } else {
            uint32_t new_color = polyline_shaded ? polyline_next_color : polyline_prev_color;
            uint32_t seg[4];
            unsigned op = 0x40u | ((unsigned)polyline_shaded << 4) | ((unsigned)polyline_semi_trans << 1);
            seg[0] = (op << 24) | (polyline_prev_color & 0xFFFFFFu);
            seg[1] = (uint32_t)(uint16_t)polyline_prev_x |
                     ((uint32_t)(uint16_t)polyline_prev_y << 16);
            if (polyline_shaded)
                seg[2] = new_color;
            seg[2 + polyline_shaded] = data;
            gs_draw_packet(seg, 0);

            polyline_prev_x = (int16_t)(data & 0xFFFFu);
            polyline_prev_y = (int16_t)(data >> 16);
            polyline_prev_color = new_color;
            if (polyline_shaded)
                polyline_expect_color = 1;
        }
        return;
    }

    /* Multi-word command parameter accumulation */
    if (gpu_cmd_remaining > 0) {
        gpu_cmd_buf[gpu_cmd_ptr++] = data;
        if (--gpu_cmd_remaining > 0)
            return;

        uint32_t cmd = gpu_cmd_buf[0] >> 24;
        if (cmd == 0xA0u) {
            uint32_t xy = gpu_cmd_buf[1];
            uint32_t wh = gpu_cmd_buf[2];
            uint32_t w = gpu_copy_width(wh);
            uint32_t h = gpu_copy_height(wh);
            gpu_transfer_words = (int)gpu_upload_words(wh);

            vram_tx_x = (int)(xy & (PSX_VRAM_WIDTH - 1u));
            vram_tx_y = (int)((xy >> 16) & (PSX_VRAM_HEIGHT - 1u));
            vram_tx_w = (int)w;
            vram_tx_h = (int)h;
            vram_tx_pixel = 0;
            vram_upload_x = (unsigned)vram_tx_x;
            vram_upload_y = (unsigned)vram_tx_y;

            ++vram_gen_counter;
            Tex_Cache_DirtyRegion(vram_tx_x, vram_tx_y, (int)w, (int)h);
            wrapped_upload = psx_vram_shadow &&
                             (vram_tx_x + (int)w > PSX_VRAM_WIDTH ||
                              vram_tx_y + (int)h > PSX_VRAM_HEIGHT);
            if (mask_check_bit)
                gs_vram_readback(vram_tx_x, vram_tx_y, (int)w, (int)h);
            if (!wrapped_upload)
                gs_vram_start_transfer(vram_tx_x, vram_tx_y, (int)w, (int)h);
        } else if (cmd == 0xC0u) {
            uint32_t xy = gpu_cmd_buf[1];
            uint32_t wh = gpu_cmd_buf[2];
            gs_vram_start_read((int)(xy & (PSX_VRAM_WIDTH - 1u)),
                               (int)((xy >> 16) & (PSX_VRAM_HEIGHT - 1u)),
                               (int)gpu_copy_width(wh),
                               (int)gpu_copy_height(wh));
        } else if ((cmd & 0xE0u) == 0x80u) {
            uint32_t src_xy = gpu_cmd_buf[1];
            uint32_t dst_xy = gpu_cmd_buf[2];
            uint32_t wh = gpu_cmd_buf[3];
            gs_vram_copy((int)(src_xy & 0x3FFu), (int)((src_xy >> 16) & 0x1FFu),
                         (int)(dst_xy & 0x3FFu), (int)((dst_xy >> 16) & 0x1FFu),
                         (int)gpu_copy_width(wh), (int)gpu_copy_height(wh));
        } else {
            gs_draw_packet(gpu_cmd_buf, 0);
            if ((cmd & 0xE0u) == 0x40u && (cmd & 0x08u)) {
                polyline_active = 1;
                polyline_shaded = (cmd & 0x10u) != 0;
                polyline_semi_trans = (cmd & 0x02u) != 0;
                uint32_t xy1 = gpu_cmd_buf[polyline_shaded ? 3 : 2];
                polyline_prev_x = (int16_t)(xy1 & 0xFFFFu);
                polyline_prev_y = (int16_t)(xy1 >> 16);
                polyline_prev_color = gpu_cmd_buf[polyline_shaded ? 2 : 0] & 0xFFFFFFu;
                polyline_expect_color = polyline_shaded;
            }
        }
        return;
    }

    uint32_t cmd = data >> 24;
    if (cmd == 0xA0u || cmd == 0xC0u || (cmd & 0xE0u) == 0x80u) {
        gpu_cmd_buf[0] = data;
        gpu_cmd_ptr = 1;
        gpu_cmd_remaining = ((cmd & 0xE0u) == 0x80u) ? 3 : 2;
        return;
    }

    switch (cmd) {
    case 0x00:
        break;
    case 0x01:
        gs_clear_clut_cache();
        break;
    case 0x1F:
        /* Edge-triggered IRQ1: assert only on rising edge of GPUSTAT.24. */
        if (!(gpu_stat & 0x01000000u)) {
            gpu_stat |= 0x01000000u;
            SignalInterrupt(1);
        }
        break;
    case 0xE1: {
        uint32_t high_page_y = gp1_allow_2mb ? (((data >> 11) & 1u) << 15) : 0u;
        uint32_t draw_mode = (data & 0x7FFu) | high_page_y;
        if (data != cache_e1 || (gpu_stat & 0x87FFu) != draw_mode) {
            cache_e1 = data;
            tex_page_x = (int)((data & 0xFu) * 64u);
            tex_page_y = (int)(((data >> 4) & 1u) * 256u);
            tex_page_format = (int)gpu_texture_format(data);
            semi_trans_mode = (int)((data >> 5) & 3u);
            dither_enabled = (int)((data >> 9) & 1u);
            tex_flip_x = (int)((data >> 12) & 1u);
            tex_flip_y = (int)((data >> 13) & 1u);
            gpu_stat = (gpu_stat & ~0x87FFu) | draw_mode;
        }
        break;
    }
    case 0xE2: {
        uint32_t win = data & 0xFFFFFu;
        if (win != raw_tex_window) {
            Prim_FlushBatch();
            raw_tex_window = win;
            tex_win_mask_x = data & 0x1Fu;
            tex_win_mask_y = (data >> 5) & 0x1Fu;
            tex_win_off_x  = (data >> 10) & 0x1Fu;
            tex_win_off_y  = (data >> 15) & 0x1Fu;
        }
        break;
    }
    case 0xE3:
        raw_draw_area_tl = data & 0xFFFFFu;
        if (data != cache_e3) {
            cache_e3 = data;
            draw_clip_x1 = (int)(data & 0x3FFu);
            draw_clip_y1 = (int)((data >> 10) & 0x3FFu);
            if (gs_hires_enabled)
                gs_hires_on_draw_area();
            else
                gs_set_scissor(draw_clip_x1, draw_clip_y1, draw_clip_x2, draw_clip_y2);
        }
        break;
    case 0xE4:
        raw_draw_area_br = data & 0xFFFFFu;
        if (data != cache_e4) {
            cache_e4 = data;
            draw_clip_x2 = (int)(data & 0x3FFu);
            draw_clip_y2 = (int)((data >> 10) & 0x3FFu);
            if (gs_hires_enabled)
                gs_hires_on_draw_area();
            else
                gs_set_scissor(draw_clip_x1, draw_clip_y1, draw_clip_x2, draw_clip_y2);
        }
        break;
    case 0xE5:
        raw_draw_offset = data & 0x3FFFFFu;
        if (data != cache_e5) {
            cache_e5 = data;
            draw_offset_x = (int32_t)((data & 0x7FFu) << 21) >> 21;
            draw_offset_y = (int32_t)(((data >> 11) & 0x7FFu) << 21) >> 21;
        }
        break;
    case 0xE6: {
        int new_set = (int)(data & 1u);
        int new_chk = (int)((data >> 1) & 1u);
        if (new_set != mask_set_bit || new_chk != mask_check_bit) {
            mask_set_bit = new_set;
            mask_check_bit = new_chk;
            cached_base_test = mask_check_bit ? (1ULL << 14) : 0ULL;
            gpu_stat = (gpu_stat & ~0x1800u) |
                       ((uint32_t)mask_set_bit << 11) |
                       ((uint32_t)mask_check_bit << 12);
            gs_set_mask_bit(mask_set_bit, mask_check_bit);
            gs_invalidate_state();
        }
        break;
    }
    default: {
        uint8_t size = gpu_cmd_size[cmd];
        if (size > 1) {
            gpu_cmd_buf[0] = data;
            gpu_cmd_ptr = 1;
            gpu_cmd_remaining = size - 1;
        } else if ((cmd & 0xE0u) == 0x40u && (cmd & 0x08u)) {
            gpu_cmd_buf[0] = data;
            gpu_cmd_ptr = 1;
            gpu_cmd_remaining = (cmd & 0x10u) ? 3 : 2;
        }
        break;
    }
    }
}

void GPU_WriteGP1(uint32_t data)
{
    uint32_t cmd = (data >> 24) & 0x3Fu;
    switch (cmd) {
    case 0x00: /* Reset GPU */
        clear_param_cache();
        gs_clear_clut_cache();
        gs_hires_bind_1x();
        gs_hires_init();
        gpu_stat = 0x14802000u | (gs_vram_read_active() ? (1u << 27) : 0u);
        Timer_RefreshDividerCache();
        Timer_SetHorizontalRange(0x200, 0xC00);
        disp_range_y1 = 0x10;
        disp_range_y2 = 0x100;
        display_start_x = display_start_y = 0;
        gs_update_display();
        gs_vram_reset_read_if_idle();
        draw_offset_x = draw_offset_y = 0;
        draw_clip_x1 = draw_clip_y1 = draw_clip_x2 = draw_clip_y2 = 0;
        discard_pending_upload();
        wrapped_upload = 0;
        gpu_cmd_remaining = 0;
        gpu_transfer_words = 0;
        polyline_active = 0;
        tex_page_x = tex_page_y = tex_page_format = 0;
        semi_trans_mode = dither_enabled = 0;
        tex_flip_x = tex_flip_y = 0;
        tex_win_mask_x = tex_win_mask_y = tex_win_off_x = tex_win_off_y = 0;
        mask_set_bit = mask_check_bit = 0;
        cached_base_test = 0;
        raw_tex_window = raw_draw_area_tl = raw_draw_area_br = raw_draw_offset = 0;

        gs_set_mask_bit(0, 0);
        gs_set_scissor(0, 0, 0, 0);
        Flush_GIF();
        break;
    case 0x01: /* Reset Command Buffer */
        if (wrapped_upload)
            flush_wrapped_upload();
        else
            discard_pending_upload();
        gpu_cmd_remaining = 0;
        gpu_transfer_words = 0;
        polyline_active = 0;
        break;
    case 0x02: /* Acknowledge GPU IRQ */
        gpu_stat &= ~0x01000000u;
        break;
    case 0x03: /* Display Enable */
        if (data & 1u)
            gpu_stat |= 0x00800000u;
        else
            gpu_stat &= ~0x00800000u;
        break;
    case 0x04: /* DMA Direction */
        gpu_stat = (gpu_stat & ~0x60000000u) | ((data & 3u) << 29);
        break;
    case 0x05: /* Display Start */
        if (data != cache_gp1_05) {
            cache_gp1_05 = data;
            display_start_x = (int)(data & 0x3FFu);
            display_start_y = (int)((data >> 10) & 0x1FFu);
            gs_hires_on_display_start(display_start_x, display_start_y);
        }
        break;
    case 0x06: /* Horizontal Display Range */
        if (data != cache_gp1_06) {
            cache_gp1_06 = data;
            Timer_SetHorizontalRange(data & 0xFFFu, (data >> 12) & 0xFFFu);
            gs_update_display();
        }
        break;
    case 0x07: /* Vertical Display Range */
        if (data != cache_gp1_07) {
            cache_gp1_07 = data;
            disp_range_y1 = (int)(data & 0x3FFu);
            disp_range_y2 = (int)((data >> 10) & 0x3FFu);
            gs_hires_on_draw_area();
            gs_update_display();
        }
        break;
    case 0x08: { /* Display Mode */
        uint32_t mode_bits = data & 0x7Fu;
        gpu_stat = (gpu_stat & ~0x007F4000u) |
                   ((data & 0x3Fu) << 17) | ((data & 0x40u) << 10);
        if (mode_bits != cache_gp1_08) {
            cache_gp1_08 = mode_bits;
            gs_hires_on_draw_area();
            gs_update_display();
            Timer_RefreshDividerCache();
        }
        break;
    }
    case 0x09: /* Allow 2 MiB VRAM */
        gp1_allow_2mb = (int)(data & 1u);
        break;
    case 0x10 ... 0x1F: /* Get GPU Info */
        switch (data & 0x0Fu) {
        case 2: gs_vram_query_info(0xFFF00000u, raw_tex_window); break;
        case 3: gs_vram_query_info(0xFFF00000u, raw_draw_area_tl); break;
        case 4: gs_vram_query_info(0xFFF00000u, raw_draw_area_br); break;
        case 5: gs_vram_query_info(0xFFC00000u, raw_draw_offset); break;
        case 7: gs_vram_set_idle_read(2); break;
        default: gs_vram_set_idle_read(0); break;
        }
        break;
    default:
        break;
    }
}

uint32_t GPU_ReadStatus(void)
{
    const uint64_t before = global_cycles;
    uint32_t st = gpu_stat | 0x14002000u;
    uint32_t dma_dir = (st >> 29) & 3u;
    if (dma_dir == 1u || dma_dir == 2u)
        st |= 0x02000000u;
    else if (dma_dir == 3u && (st & 0x08000000u))
        st |= 0x02000000u;
    runner_on_gpu_status(before);
    return st;
}

static inline unsigned submit_gp0_data(const uint32_t *data, unsigned available)
{
    unsigned n = write_vram_block(data, available);
    if (n)
        return n;
    GPU_WriteGP0(*data);
    return 1;
}

void gs_process_dma_block(uint32_t *data_ptr, uint32_t word_count)
{
    uint32_t i = 0;

    while (i < word_count && (gpu_transfer_words > 0 || gpu_cmd_remaining > 0 || polyline_active))
        i += submit_gp0_data(&data_ptr[i], word_count - i);

    while (i < word_count) {
        uint32_t *cmd_ptr = &data_ptr[i];
        uint32_t cmd_word = cmd_ptr[0];
        uint32_t cmd_byte = cmd_word >> 24;
        uint8_t cmd_size = gpu_cmd_size[cmd_byte];

        if (cmd_size == 0) {
            if (cmd_byte == 0xA0u && word_count - i >= 3u) {
                uint32_t dims = cmd_ptr[2];
                uint32_t img_words = gpu_upload_words(dims);
                if (img_words <= word_count - i - 3u) {
                    gs_vram_upload_fast(cmd_ptr[1], dims, &cmd_ptr[3], img_words);
                    i += 3u + img_words;
                    continue;
                }
            } else if (cmd_byte == 0xC0u) {
                uint32_t end = (i + 3u <= word_count) ? (i + 3u) : word_count;
                while (i < end)
                    GPU_WriteGP0(data_ptr[i++]);
                continue;
            }
            while (i < word_count) {
                i += submit_gp0_data(&data_ptr[i], word_count - i);
                if (!gpu_cmd_remaining && !gpu_transfer_words && !polyline_active)
                    break;
            }
            continue;
        }

        if (cmd_byte == 0x02u || (cmd_byte >= 0x20u && cmd_byte <= 0x7Fu)) {
            if (cmd_size > word_count - i) {
                while (i < word_count)
                    GPU_WriteGP0(data_ptr[i++]);
                return;
            }
            gs_draw_packet(cmd_ptr, 1);
            i += cmd_size;
            continue;
        }

        if ((cmd_byte & 0xE0u) == 0x80u) {
            uint32_t words = (word_count - i < 4u) ? (word_count - i) : 4u;
            for (uint32_t j = 0; j < words; ++j)
                GPU_WriteGP0(cmd_ptr[j]);
            i += words;
            continue;
        }

        GPU_WriteGP0(cmd_word);
        ++i;
    }
    Prim_FlushBatch();
}
