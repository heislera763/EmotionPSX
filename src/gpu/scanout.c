#include "gs.h"
#include "scanout.h"
#if GAME_OUTPUT_480P || GAME_OSD
#include "packed-rgb.h"
#endif
#include <timer.h>

enum {
    PS_GPU24 = 0x12,
    DISPLAY_DISABLED = 1 << 23,
    MAX_PACKED_WORDS = 640 * 3 / 2,
};

#if GAME_OSD
int scanout_progressive = GAME_OUTPUT_480P;
int scanout_hud_enabled = GAME_FPS_HUD;
int scanout_filter = 0;
static struct osd_view osd_state;
static struct osd_draw_list osd_dl;
static uint32_t packed_osd_revision;
#endif

#if GAME_FPS_HUD || GAME_OSD
#include "frametime-hud.h"
static struct frametime_hud hud;
static unsigned packed_hud_revision;
void scanout_sample_frametime(uint32_t interval)
{
    if (SCANOUT_HUD_ON())
        frametime_sample(&hud, interval);
}

struct hud_layout { unsigned x, y, sx, sy; };
static struct hud_layout hud_layout(unsigned width, unsigned height)
{
    return (struct hud_layout){width / 32, height / 20, width >= 480 ? 2 : 1, height >= 360 ? 2 : 1};
}

static void draw_hud_rgb15(unsigned base, unsigned stride, unsigned width, unsigned height)
{
    if (!SCANOUT_HUD_ON() || !hud.span_count) return;
    const unsigned packet_qwords = 10 + hud.span_count;
    if (gif_buffer_end_safe - fast_gif_ptr <= (int)packet_qwords) Flush_GIF();
    const struct hud_layout l = hud_layout(width, height);
    Push_GIF_Tag(GIF_TAG_LO(8, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_FRAME(base / 8192, stride / 64, PSX_VRAM_PSM, 0), GS_REG_FRAME_2);
    Push_GIF_Data(GS_SET_ZBUF(0, 0, 1), GS_REG_ZBUF_2);
    Push_GIF_Data(GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, 1), GS_REG_TEST_2);
    Push_GIF_Data(GS_SET_SCISSOR(0, width - 1, 0, height - 1), GS_REG_SCISSOR_2);
    Push_GIF_Data(0, GS_REG_XYOFFSET_2);
    Push_GIF_Data(0, GS_REG_FBA_2);
    Push_GIF_Data(GS_SET_PRIM(6, 0, 0, 0, 0, 0, 0, 1, 0), GS_REG_PRIM);
    Push_GIF_Data(GS_SET_RGBAQ(255, 255, 0, 128, 0x3f800000), GS_REG_RGBAQ);
    /* Two XYZ2 vertices per sprite, packed together in one REGLIST quadword. */
    Push_GIF_Tag(GIF_TAG_LO(hud.span_count, 1, 0, 0, 1, 2), GS_REG_XYZ2 | (GS_REG_XYZ2 << 4));
    for (unsigned i = 0; i < hud.span_count; ++i) {
        const struct hud_span s = hud.spans[i];
        const unsigned x = l.x + s.x * l.sx, y = l.y + s.y * l.sy;
        Push_GIF_Data(GS_SET_XYZ(x << 4, y << 4, 0), GS_SET_XYZ((x + s.width * l.sx) << 4, (y + l.sy) << 4, 0));
    }
}

static void draw_hud_rgb24(uint8_t *dest, unsigned pitch, unsigned width, unsigned height)
{
    if (!SCANOUT_HUD_ON() || !hud.span_count) return;
    const struct hud_layout l = hud_layout(width, height);
    for (unsigned i = 0; i < hud.span_count; ++i) {
        const struct hud_span s = hud.spans[i];
        const unsigned x = l.x + s.x * l.sx, y = l.y + s.y * l.sy;
        for (unsigned row = y; row < y + l.sy && row < height; ++row) {
            uint8_t *line = dest + row * pitch;
            for (unsigned col = x; col < x + s.width * l.sx && col < width; ++col) {
                line[col * 3] = line[col * 3 + 1] = 255;
                line[col * 3 + 2] = 0;
            }
        }
    }
}
#endif

#if GAME_OSD
static const uint8_t osd_rgb[OSD_COLOR_COUNT][3] = {
    [OSD_COLOR_TITLE]    = {255, 235,  60},
    [OSD_COLOR_ITEM]     = {240, 215,  70},
    [OSD_COLOR_SELECTED] = {255, 255, 210},
    [OSD_COLOR_MUTED]    = {185, 175, 120},
};

static void draw_osd_rgb15(unsigned base, unsigned stride, unsigned width, unsigned height)
{
    if (!osd_state.active)
        return;
    osd_build_draw_list(&osd_state, width, height, &osd_dl);
    if (!osd_dl.panel.w || !osd_dl.panel.h)
        return;

    /* Set Context 2 target & draw 75% translucent black shadow backdrop (PABE=1 requires A=0x80). */
    if (gif_buffer_end_safe - fast_gif_ptr <= 32)
        Flush_GIF();
    Push_GIF_Tag(GIF_TAG_LO(11, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_FRAME(base / 8192, stride / 64, PSX_VRAM_PSM, 0), GS_REG_FRAME_2);
    Push_GIF_Data(GS_SET_ZBUF(0, 0, 1), GS_REG_ZBUF_2);
    Push_GIF_Data(GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, 1), GS_REG_TEST_2);
    Push_GIF_Data(GS_SET_SCISSOR(0, width - 1, 0, height - 1), GS_REG_SCISSOR_2);
    Push_GIF_Data(0, GS_REG_XYOFFSET_2);
    Push_GIF_Data(0, GS_REG_FBA_2);
    Push_GIF_Data(GS_SET_ALPHA(0, 1, 2, 1, 0x58), GS_REG_ALPHA_2);
    Push_GIF_Data(GS_SET_PRIM(6, 0, 0, 0, 1, 0, 0, 1, 0), GS_REG_PRIM); /* SPRITE, ABE=1, CTXT=2 */
    Push_GIF_Data(GS_SET_RGBAQ(0, 0, 0, 0x80, 0x3f800000), GS_REG_RGBAQ);
    Push_GIF_Data(GS_SET_XYZ((unsigned)osd_dl.panel.x << 4, (unsigned)osd_dl.panel.y << 4, 0), GS_REG_XYZ2);
    Push_GIF_Data(GS_SET_XYZ(((unsigned)osd_dl.panel.x + osd_dl.panel.w) << 4,
                             ((unsigned)osd_dl.panel.y + osd_dl.panel.h) << 4, 0), GS_REG_XYZ2);

    /* Selected row highlight bar (warm translucent gold tint). */
    if (osd_dl.has_select_bar) {
        Push_GIF_Tag(GIF_TAG_LO(4, 1, 0, 0, 0, 1), GIF_REG_AD);
        Push_GIF_Data(GS_SET_ALPHA(0, 1, 2, 1, 0x48), GS_REG_ALPHA_2);
        Push_GIF_Data(GS_SET_RGBAQ(150, 125, 22, 0x80, 0x3f800000), GS_REG_RGBAQ);
        Push_GIF_Data(GS_SET_XYZ((unsigned)osd_dl.select_bar.x << 4, (unsigned)osd_dl.select_bar.y << 4, 0), GS_REG_XYZ2);
        Push_GIF_Data(GS_SET_XYZ(((unsigned)osd_dl.select_bar.x + osd_dl.select_bar.w) << 4,
                                 ((unsigned)osd_dl.select_bar.y + osd_dl.select_bar.h) << 4, 0), GS_REG_XYZ2);
    }

    /* Crisp opaque panel border (4 edges). */
    const unsigned b = osd_dl.border ? osd_dl.border : 1u;
    const unsigned px0 = osd_dl.panel.x, py0 = osd_dl.panel.y;
    const unsigned px1 = px0 + osd_dl.panel.w, py1 = py0 + osd_dl.panel.h;
    Push_GIF_Tag(GIF_TAG_LO(2, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_PRIM(6, 0, 0, 0, 0, 0, 0, 1, 0), GS_REG_PRIM); /* SPRITE, ABE=0, CTXT=2 */
    Push_GIF_Data(GS_SET_RGBAQ(230, 200, 40, 0x80, 0x3f800000), GS_REG_RGBAQ);
    Push_GIF_Tag(GIF_TAG_LO(4, 1, 0, 0, 1, 2), GS_REG_XYZ2 | (GS_REG_XYZ2 << 4));
    Push_GIF_Data(GS_SET_XYZ(px0 << 4, py0 << 4, 0), GS_SET_XYZ(px1 << 4, (py0 + b) << 4, 0));
    Push_GIF_Data(GS_SET_XYZ(px0 << 4, (py1 - b) << 4, 0), GS_SET_XYZ(px1 << 4, py1 << 4, 0));
    Push_GIF_Data(GS_SET_XYZ(px0 << 4, py0 << 4, 0), GS_SET_XYZ((px0 + b) << 4, py1 << 4, 0));
    Push_GIF_Data(GS_SET_XYZ((px1 - b) << 4, py0 << 4, 0), GS_SET_XYZ(px1 << 4, py1 << 4, 0));

    /* Emit glyph spans bucketed by color in safe GIF chunks. */
    for (unsigned color = 0; color < OSD_COLOR_COUNT; ++color) {
        unsigned count = 0;
        for (unsigned i = 0; i < osd_dl.span_count; ++i)
            if (osd_dl.spans[i].color == color)
                ++count;
        if (!count)
            continue;
        if (gif_buffer_end_safe - fast_gif_ptr <= 16)
            Flush_GIF();
        Push_GIF_Tag(GIF_TAG_LO(1, 1, 0, 0, 0, 1), GIF_REG_AD);
        Push_GIF_Data(GS_SET_RGBAQ(osd_rgb[color][0], osd_rgb[color][1], osd_rgb[color][2], 0x80, 0x3f800000),
                      GS_REG_RGBAQ);

        unsigned emitted = 0;
        unsigned i = 0;
        while (emitted < count) {
            unsigned chunk = count - emitted;
            if (chunk > 128u) chunk = 128u;
            if (gif_buffer_end_safe - fast_gif_ptr <= (int)(chunk + 4u))
                Flush_GIF();
            Push_GIF_Tag(GIF_TAG_LO(chunk, 1, 0, 0, 1, 2), GS_REG_XYZ2 | (GS_REG_XYZ2 << 4));
            unsigned done = 0;
            while (done < chunk && i < osd_dl.span_count) {
                if (osd_dl.spans[i].color == color) {
                    const struct osd_span *sp = &osd_dl.spans[i];
                    Push_GIF_Data(GS_SET_XYZ((unsigned)sp->x << 4, (unsigned)sp->y << 4, 0),
                                  GS_SET_XYZ(((unsigned)sp->x + sp->w) << 4,
                                             ((unsigned)sp->y + sp->h) << 4, 0));
                    ++done;
                }
                ++i;
            }
            emitted += done;
        }
    }
}

static void draw_osd_rgb24(uint8_t *dest, unsigned pitch, unsigned width, unsigned height)
{
    if (!osd_state.active)
        return;
    osd_build_draw_list(&osd_state, width, height, &osd_dl);
    if (!osd_dl.panel.w || !osd_dl.panel.h)
        return;

    const unsigned px0 = osd_dl.panel.x, py0 = osd_dl.panel.y;
    const unsigned px1 = (px0 + osd_dl.panel.w < width) ? (px0 + osd_dl.panel.w) : width;
    const unsigned py1 = (py0 + osd_dl.panel.h < height) ? (py0 + osd_dl.panel.h) : height;
    const unsigned b = osd_dl.border ? osd_dl.border : 1u;

    for (unsigned y = py0; y < py1; ++y) {
        uint8_t *line = dest + y * pitch;
        int on_y_edge = (y < py0 + b || y + b >= py1);
        for (unsigned x = px0; x < px1; ++x) {
            if (on_y_edge || x < px0 + b || x + b >= px1) {
                line[x * 3 + 0] = 230;
                line[x * 3 + 1] = 200;
                line[x * 3 + 2] = 40;
            } else {
                line[x * 3 + 0] >>= 2;
                line[x * 3 + 1] >>= 2;
                line[x * 3 + 2] >>= 2;
            }
        }
    }

    if (osd_dl.has_select_bar) {
        unsigned sx0 = osd_dl.select_bar.x, sy0 = osd_dl.select_bar.y;
        unsigned sx1 = (sx0 + osd_dl.select_bar.w < width) ? (sx0 + osd_dl.select_bar.w) : width;
        unsigned sy1 = (sy0 + osd_dl.select_bar.h < height) ? (sy0 + osd_dl.select_bar.h) : height;
        for (unsigned y = sy0; y < sy1; ++y) {
            uint8_t *line = dest + y * pitch;
            for (unsigned x = sx0; x < sx1; ++x) {
                line[x * 3 + 0] = (uint8_t)((line[x * 3 + 0] + 110u) >> 1);
                line[x * 3 + 1] = (uint8_t)((line[x * 3 + 1] +  95u) >> 1);
                line[x * 3 + 2] = (uint8_t)((line[x * 3 + 2] +  18u) >> 1);
            }
        }
    }

    for (unsigned i = 0; i < osd_dl.span_count; ++i) {
        const struct osd_span *sp = &osd_dl.spans[i];
        const uint8_t *c = osd_rgb[sp->color < OSD_COLOR_COUNT ? sp->color : 0];
        for (unsigned y = sp->y; y < (unsigned)sp->y + sp->h && y < height; ++y) {
            uint8_t *line = dest + y * pitch;
            for (unsigned x = sp->x; x < (unsigned)sp->x + sp->w && x < width; ++x) {
                line[x * 3 + 0] = c[0];
                line[x * 3 + 1] = c[1];
                line[x * 3 + 2] = c[2];
            }
        }
    }
}
#endif

static uint16_t pixels[MAX_PACKED_WORDS * PSX_VRAM_HEIGHT] __attribute__((aligned(64)));
static qword_t packet[128] __attribute__((aligned(64)));
enum output_format { OUTPUT_OFF, OUTPUT_DIRECT, OUTPUT_PACKED };
static enum output_format output = OUTPUT_DIRECT;
static int packed_active;
static unsigned last_x, last_y, last_words, last_height;
static uint32_t last_generation;
unsigned packed_scanouts;

static int sync_handler = -1;
static volatile uint64_t pending_fb;
static volatile unsigned presented_base;
static volatile unsigned pending_circuits;
/* The VBlank handler can display the queued buffer once GS FINISH is set.
 * Only the main thread submits transfers and acknowledges FINISH. */
static volatile unsigned copy_in_flight, pending_bank_size, presented_bank_size;
enum { COPY_FINISHED = 2 };
static uint64_t geometry;
static volatile uint64_t pending_geometry;

void scanout_set_geometry(uint64_t display)
{
    geometry = display;
}

static int scanout_vblank(int cause)
{
    (void)cause;
    const unsigned circuits = pending_circuits;
    if (circuits) {
        if (copy_in_flight && !(*GS_REG_CSR & COPY_FINISHED)) {
            ExitHandler();
            return 0;
        }
        presented_bank_size = pending_bank_size;
        const uint64_t display = pending_geometry;
        if (display) {
            *(volatile uint64_t *)0x12000080 = display;
            *(volatile uint64_t *)0x120000a0 = display;
        }
        *GS_REG_DISPFB1 = pending_fb;
        if (circuits == 2)
            *(volatile uint64_t *)0x12000090 = pending_fb;
        presented_base = pending_fb & 0x1ff;
        pending_circuits = 0;
    }
    ExitHandler();
    return 0;
}

int scanout_sync_start(void)
{
    sync_handler = ps2_gs_add_vsync_handler(scanout_vblank);
    return sync_handler;
}

void scanout_sync_stop(void)
{
    if (sync_handler >= 0) {
        ps2_gs_remove_vsync_handler(sync_handler);
        sync_handler = -1;
        pending_circuits = 0;
    }
}

static void queue_display_buffer(uint64_t fb, unsigned circuits, unsigned bank_size)
{
    int enabled = DIntr();
    pending_fb = fb;
    /* Publish the dimensions of the completed copy with its framebuffer. */
    pending_geometry = geometry;
    pending_bank_size = bank_size;
    pending_circuits = circuits;
    if (enabled) EIntr();
}

static unsigned reserve_back_buffer(unsigned bank_size)
{
    const int enabled = DIntr();
    pending_circuits = 0;
    const unsigned front = presented_base * 8192;
    const unsigned visible_size = presented_bank_size;
    if (enabled) EIntr();
    /* The currently displayed frame may still be large after a mode change.
     * Retain its texture reservation until VBlank actually presents a small frame. */
    Tex_Cache_ReserveScanout(2 * (bank_size > visible_size ? bank_size : visible_size));
    return front && front < GS_BANK_SPLIT ? GS_BANK_SPLIT : GS_BANK_SPLIT - bank_size;
}

int scanout_front_bank(void)
{
    const int enabled = DIntr();
    const unsigned fbp = pending_circuits ? (unsigned)(pending_fb & 0x1ffu) : presented_base;
    if (enabled) EIntr();
    const unsigned bank0_fbp = (GS_BANK_SPLIT - GS_PACKED_BYTES / 2u) / 8192u;
    const unsigned bank1_fbp = GS_BANK_SPLIT / 8192u;
    if (fbp == bank0_fbp) return 0;
    if (fbp == bank1_fbp) return 1;
    return -1;
}

void scanout_set_hires_geometry(unsigned width, unsigned height)
{
    if (!width || !height)
        return;
#if (defined(GAME_OUTPUT_480P) && GAME_OUTPUT_480P) || (defined(GAME_OSD) && GAME_OSD)
    int repeat_x, dx, out_h, dy;
    if (SCANOUT_IS_480P()) {
        repeat_x = (int)(1440u / width);
        if (repeat_x < 1) repeat_x = 1;
        dx = 232 + (1440 - (int)width * repeat_x) / 2;
        out_h = height > 480u ? 480 : (int)height;
        dy = 35 + (480 - out_h) / 2;
    } else {
        repeat_x = (int)((2560u + width / 2u) / width);
        if (repeat_x < 1) repeat_x = 1;
        dx = 650 + (2560 - (int)width * repeat_x) / 2;
        out_h = height > 480u ? 480 : (int)height;
        dy = disp_range_y1 * 2 + 18;
    }
#else
    int repeat_x = (int)((2560u + width / 2u) / width);
    if (repeat_x < 1) repeat_x = 1;
    int dx = 650 + (2560 - (int)width * repeat_x) / 2;
    int out_h = height > 480u ? 480 : (int)height;
    int dy = disp_range_y1 * 2 + 18;
#endif
    /* repeat_y = 1 (MAGV=0): true 480-line hi-res output without vertical doubling. */
    scanout_set_geometry(GS_SET_DISPLAY(dx, dy, repeat_x - 1, 0,
                                        (int)width * repeat_x - 1, out_h - 1));
}

void mirror_packed_vram_rect(int x, int y, int width, int height, unsigned color, int band_y)
{
    /* Mask-tested or field-dependent draws need the renderer's prior pixels. */
    if (!psx_vram_shadow || mask_check_bit ||
        (disp_interlace && disp_vres && !(gpu_stat & (1 << 10)))) return;

    x += draw_offset_x;
    y += draw_offset_y;
    int right = x + width;
    int bottom = y + height;
    if (x < draw_clip_x1) x = draw_clip_x1;
    if (y < draw_clip_y1) y = draw_clip_y1;
    if (right > draw_clip_x2 + 1) right = draw_clip_x2 + 1;
    if (bottom > draw_clip_y2 + 1) bottom = draw_clip_y2 + 1;
    if (right > PSX_VRAM_WIDTH) right = PSX_VRAM_WIDTH;
    if (y < band_y) y = band_y;
    if (bottom > band_y + PSX_VRAM_HEIGHT) bottom = band_y + PSX_VRAM_HEIGHT;
    y -= band_y;
    bottom -= band_y;
    if (x >= right || y >= bottom) return;

    const uint16_t word = ((color >> 3) & 0x1f) | ((color >> 6) & 0x03e0) |
                          ((color >> 9) & 0x7c00) | (mask_set_bit ? 0x8000 : 0);
    for (int row = y; row < bottom; ++row) {
        uint16_t *dest = psx_vram_shadow + row * PSX_VRAM_WIDTH;
        for (int column = x; column < right; ++column)
            dest[column] = word;
    }
    ++vram_gen_counter;
    Tex_Cache_DirtyRegion(x, y, right - x, bottom - y);
}

static void set_scanout_output(enum output_format format)
{
    if (output == format) return;
    if (format == OUTPUT_DIRECT) ps2_gs_enable_output(SCANOUT_IS_480P());
    else if (format == OUTPUT_PACKED) ps2_gs_set_output(1, 0, 1, 0, 1, 0xff);
    else ps2_gs_disable_output();
    output = format;
}

unsigned buffered_scanouts, large_buffered_scanouts, scanout_fallbacks, scanout_finish_timeouts;

/* Retire the previous copy before reusing its buffer or letting a VRAM
 * readback borrow the same GS FINISH bit. Guest execution between these
 * calls normally gives the GS time to complete the transfer. */
int scanout_finish_copy(void)
{
    if (!copy_in_flight) return 1;
    if (!(*GS_REG_CSR & COPY_FINISHED)) {
        const unsigned started = cpu_ticks();
        while (!(*GS_REG_CSR & COPY_FINISHED)) {
            if (cpu_ticks() - started > 2949120) {
                ++scanout_finish_timeouts;
                return 0;
            }
        }
    }
    copy_in_flight = 0;
    return 1;
}

static void copy_display_rect(unsigned x, unsigned y, unsigned width, unsigned height,
                              unsigned base, unsigned stride)
{
    unsigned source_y = y;
    for (unsigned dest_y = 0; dest_y < height; source_y = 0) {
        unsigned rows = PSX_VRAM_HEIGHT - source_y;
        if (rows > height - dest_y) rows = height - dest_y;
        unsigned source_x = x;
        for (unsigned dest_x = 0; dest_x < width; source_x = 0) {
            unsigned columns = PSX_VRAM_WIDTH - source_x;
            if (columns > width - dest_x) columns = width - dest_x;
            Push_GIF_Tag(GIF_TAG_LO(4, 1, 0, 0, 0, 1), GIF_REG_AD);
            Push_GIF_Data(GS_SET_BITBLTBUF(0, PSX_VRAM_FBW, PSX_VRAM_PSM, base / 256,
                                         stride / 64, PSX_VRAM_PSM), GS_REG_BITBLTBUF);
            Push_GIF_Data(GS_SET_TRXPOS(source_x, source_y, dest_x, dest_y, 0), GS_REG_TRXPOS);
            Push_GIF_Data(GS_SET_TRXREG(columns, rows), GS_REG_TRXREG);
            Push_GIF_Data(GS_SET_TRXDIR(2), GS_REG_TRXDIR);
            dest_x += columns;
        }
        dest_y += rows;
    }
}

#if GAME_OUTPUT_480P || GAME_OSD
static uint64_t vram_st(unsigned x, unsigned y)
{
    const float s = (float)x / PSX_VRAM_WIDTH, t = (float)y / PSX_VRAM_HEIGHT;
    uint32_t sbits, tbits;
    memcpy(&sbits, &s, sizeof sbits);
    memcpy(&tbits, &t, sizeof tbits);
    return GS_SET_ST(sbits, tbits);
}

static void scale_display_rect(unsigned x, unsigned y, unsigned width, unsigned height,
                               unsigned base, unsigned output_width)
{
    /* Context 2 draws only into the reserved back buffer. REPEAT on the
     * 1024x512 texture gives each source coordinate the guest VRAM wrap. */
    Push_GIF_Tag(GIF_TAG_LO(18, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_FRAME(base / 8192, output_width / 64, PSX_VRAM_PSM, 0), GS_REG_FRAME_2);
    Push_GIF_Data(GS_SET_ZBUF(0, 0, 1), GS_REG_ZBUF_2);
    Push_GIF_Data(GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, 1), GS_REG_TEST_2);
    Push_GIF_Data(GS_SET_SCISSOR(0, output_width - 1, 0, height - 1), GS_REG_SCISSOR_2);
    Push_GIF_Data(0, GS_REG_XYOFFSET_2);
    Push_GIF_Data(0, GS_REG_FBA_2);
    Push_GIF_Data(GS_SET_TEX0(0, PSX_VRAM_FBW, PSX_VRAM_PSM, 10, 9, 1, 1, 0, 0, 0, 0, 0), GS_REG_TEX0_2);
    const unsigned smooth = SCANOUT_FILTER_SMOOTH() ? 1u : 0u;
    Push_GIF_Data(GS_SET_TEX1(1, 0, smooth, smooth, 0, 0, 0), GS_REG_TEX1_2);
    if (smooth && x + width <= PSX_VRAM_WIDTH && y + height <= PSX_VRAM_HEIGHT)
        Push_GIF_Data(GS_SET_CLAMP(3, 3, x, x + width - 1, y, y + height - 1), GS_REG_CLAMP_2);
    else
        Push_GIF_Data(0, GS_REG_CLAMP_2);
    Push_GIF_Data(0, GS_REG_TEXFLUSH);
    Push_GIF_Data(0, GS_REG_DTHE);
    Push_GIF_Data(GS_SET_PRIM(6, 0, 1, 0, 0, 0, 0, 1, 0), GS_REG_PRIM);
    Push_GIF_Data(GS_SET_RGBAQ(128, 128, 128, 128, 0x3f800000), GS_REG_RGBAQ);
    Push_GIF_Data(vram_st(x, y), GS_REG_ST);
    Push_GIF_Data(GS_SET_XYZ(0, 0, 0), GS_REG_XYZ2);
    Push_GIF_Data(vram_st(x + width, y + height), GS_REG_ST);
    Push_GIF_Data(GS_SET_XYZ(output_width << 4, height << 4, 0), GS_REG_XYZ2);
    Push_GIF_Data(GS_SET_DTHE(gs_state.dthe), GS_REG_DTHE);
}
#endif

static void fence_display_copy(void)
{
    *GS_REG_CSR = COPY_FINISHED;
    Push_GIF_Tag(GIF_TAG_LO(1, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(0, GS_REG_FINISH);
    copy_in_flight = 1;
    Flush_GIF();
}

static void present_buffered_scanout(void)
{
    if ((gpu_stat & DISPLAY_DISABLED) || gpu_transfer_words) return;
    const int height = (disp_range_y2 - disp_range_y1) * (disp_vres + 1);
    static const unsigned widths[] = {256, 320, 512, 640};
    const unsigned width = disp_hres368 ? 368 : widths[disp_hres];
    const unsigned x = display_start_x & (PSX_VRAM_WIDTH - 1);
    const unsigned y = display_start_y & (PSX_VRAM_HEIGHT - 1);
#if GAME_OUTPUT_480P || GAME_OSD
    const unsigned output_width = SCANOUT_IS_480P() ? progressive_scanout_width(width, height) : width;
#else
    const unsigned output_width = width;
#endif
    const unsigned stride = (output_width + 63) & ~63u;
    if (height <= 0) return;
    const unsigned footprint = stride * (((unsigned)height + 63) & ~63u) * 2;
    if (height > PSX_VRAM_HEIGHT || footprint > GS_PACKED_BYTES / 2) {
        ++scanout_fallbacks;
        queue_display_buffer(GS_SET_DISPFB(0, PSX_VRAM_FBW, PSX_VRAM_PSM, x, y), 2, 0);
        return;
    }

    Prim_FlushBatch();

    /* Direct zero-copy presentation when an active 2x hi-res slot matches this display rect,
     * or promote an uncached eligible display buffer into a hi-res slot so 30fps double-buffered
     * games never evict their pending back buffer across repeated VBlanks. */
    int hr_slot = gs_hires_find_scanout_slot((int)x, (int)y, (int)width, height);
    if (hr_slot < 0)
        hr_slot = gs_hires_promote_scanout_slot((int)x, (int)y, (int)width, height);
    if (hr_slot >= 0) {
        const struct hires_slot *s = &gs_hires.slots[hr_slot];
        Tex_Cache_ReserveScanout(GS_PACKED_BYTES);
        unsigned present_base = s->base;
#if GAME_OSD
        if (osd_state.active) {
            unsigned other_base = gs_hires.slots[hr_slot ^ 1].base;
            gs_hires_invalidate_bank(other_base);
            gs_hires_blit_slot_to_bank(s, other_base, s->stride);
            present_base = other_base;
        }
#endif
#if GAME_FPS_HUD || GAME_OSD
        draw_hud_rgb15(present_base, s->stride, (unsigned)s->out_w, (unsigned)s->out_h);
#endif
#if GAME_OSD
        draw_osd_rgb15(present_base, s->stride, (unsigned)s->out_w, (unsigned)s->out_h);
#endif
        scanout_set_hires_geometry((unsigned)s->out_w, (unsigned)s->out_h);
        fence_display_copy();
        queue_display_buffer(GS_SET_DISPFB(present_base / 8192u, s->stride / 64u, PSX_VRAM_PSM, 0, 0),
                             2, GS_PACKED_BYTES / 2);
        ++buffered_scanouts;
        return;
    }

    gs_update_display();
    const unsigned base = reserve_back_buffer(GS_PACKED_BYTES / 2);
    gs_hires_invalidate_bank(base);
#if GAME_OUTPUT_480P || GAME_OSD
    if (SCANOUT_IS_480P() && (width != output_width || SCANOUT_FILTER_SMOOTH()))
        scale_display_rect(x, y, width, height, base, output_width);
    else
#endif
        copy_display_rect(x, y, width, height, base, stride);
#if GAME_FPS_HUD || GAME_OSD
    draw_hud_rgb15(base, stride, output_width, height);
#endif
#if GAME_OSD
    draw_osd_rgb15(base, stride, output_width, height);
#endif
    fence_display_copy();
    queue_display_buffer(GS_SET_DISPFB(base / 8192, stride / 64, PSX_VRAM_PSM, 0, 0), 2, GS_PACKED_BYTES / 2);
    ++buffered_scanouts;
    large_buffered_scanouts += footprint > 512 * 1024;
}

#if GAME_OUTPUT_480P || GAME_OSD
/* PS_GPU24 reads triples of bytes from CT16 storage. Scaling the underlying
 * halfwords as a GS texture would mix components from adjacent pixels. */
static void scale_packed_frame(unsigned x, unsigned y, unsigned width, unsigned rows)
{
    uint16_t wrapped[MAX_PACKED_WORDS];
    const unsigned words = width * 3 / 2;

    for (unsigned row = 0; row < rows; ++row) {
        const uint16_t *line = psx_vram_shadow + ((y + row) & 511) * PSX_VRAM_WIDTH;
        const uint16_t *source = line + x;
        if (x + words > PSX_VRAM_WIDTH) {
            const unsigned first = PSX_VRAM_WIDTH - x;
            memcpy(wrapped, source, first * sizeof *source);
            memcpy(wrapped + first, line, (words - first) * sizeof *source);
            source = wrapped;
        }
        uint8_t *dest = (uint8_t *)(pixels + row * MAX_PACKED_WORDS);
        expand_packed_row(dest, source, width);
    }
}
#endif

void present_packed_scanout(void)
{
    if (!scanout_finish_copy()) return;
    if (!(gpu_stat & PSX_DISPLAY_RGB24)) {
        if (packed_active) {
            Prim_FlushBatch();
            packed_active = 0;
        }
        present_buffered_scanout();
        set_scanout_output(gpu_stat & DISPLAY_DISABLED ? OUTPUT_OFF : OUTPUT_DIRECT);
        return;
    }

    int height = (disp_range_y2 - disp_range_y1) * (disp_vres + 1);
    if (height <= 0 || (gpu_stat & DISPLAY_DISABLED) || !psx_vram_shadow) {
        set_scanout_output(OUTPUT_OFF);
        if (!packed_active) {
            Prim_FlushBatch();
            packed_active = 1;
        }
        return;
    }

    // Finish an in-progress GP0 transfer before interrupting the GS upload.
    if (gpu_transfer_words) return;

    static const unsigned widths[] = {256, 320, 512, 640};
    unsigned width = disp_hres368 ? 368 : widths[disp_hres];
    unsigned words = width * 3 / 2;
    unsigned rows = height > PSX_VRAM_HEIGHT ? PSX_VRAM_HEIGHT : height;
    unsigned x = display_start_x & (PSX_VRAM_WIDTH - 1);
    unsigned y = display_start_y & (PSX_VRAM_HEIGHT - 1);
    if (output == OUTPUT_PACKED && x == last_x && y == last_y && words == last_words && (unsigned)height == last_height &&
#if GAME_FPS_HUD || GAME_OSD
        (!SCANOUT_HUD_ON() || hud.revision == packed_hud_revision) &&
#endif
#if GAME_OSD
        ((!osd_state.active && packed_osd_revision == 0u) ||
         (osd_state.active && osd_state.revision == packed_osd_revision)) &&
#endif
        vram_gen_counter == last_generation) {
        /* A guest can move the same packed frame without touching VRAM. */
        if (geometry != pending_geometry)
            queue_display_buffer(pending_fb, 1, pending_bank_size);
        return;
    }

    // Keep the source bytes exact, including the bits used as color flags by
    // 15-bit rendering. Each source row wraps independently in PS1 VRAM.
    unsigned row_words = (words + 7) & ~7u;
#if GAME_OUTPUT_480P || GAME_OSD
    if (SCANOUT_IS_480P() && width != progressive_scanout_width(width, height)) {
        scale_packed_frame(x, y, width, rows);
        row_words = MAX_PACKED_WORDS;
    } else
#endif
    {
        unsigned first_words = PSX_VRAM_WIDTH - x;
        if (first_words > words) first_words = words;
        for (unsigned row = 0; row < rows; ++row) {
            const uint16_t *source = psx_vram_shadow + ((y + row) & (PSX_VRAM_HEIGHT - 1)) * PSX_VRAM_WIDTH;
            uint16_t *dest = pixels + row * row_words;
            memcpy(dest, source + x, first_words * sizeof *dest);
            if (first_words < words) memcpy(dest + first_words, source, (words - first_words) * sizeof *dest);
            memset(dest + words, 0, (row_words - words) * sizeof *dest);
        }
    }

#if GAME_FPS_HUD || GAME_OSD
    unsigned overlay_width = width;
#if GAME_OUTPUT_480P || GAME_OSD
    if (SCANOUT_IS_480P())
        overlay_width = progressive_scanout_width(width, height);
#endif
    draw_hud_rgb24((uint8_t *)pixels, row_words * 2, overlay_width, rows);
    packed_hud_revision = hud.revision;
#endif
#if GAME_OSD
    draw_osd_rgb24((uint8_t *)pixels, row_words * 2, overlay_width, rows);
    packed_osd_revision = osd_state.active ? osd_state.revision : 0u;
#endif

    /* CT16 pages cover 64 by 64 halfwords. */
    unsigned stride = (row_words + 63) & ~63u;
    unsigned footprint = stride * ((rows + 63) & ~63u) * sizeof *pixels;
    Prim_FlushBatch();
    gs_update_display();
    const unsigned bank_size = footprint > GS_PACKED_BYTES / 2 ? GS_LARGE_BANK : GS_PACKED_BYTES / 2;
    const unsigned base = reserve_back_buffer(bank_size);
    if (bank_size > GS_PACKED_BYTES / 2) {
        gs_hires_sync_all_to_vram();
        gs_hires_bind_1x();
        hires_tracker_invalidate_all(&gs_hires);
    } else {
        gs_hires_invalidate_bank(base);
    }
    packed_active = 1;
    Flush_GIF_Sync();
    unsigned chain_qwc = ps2_gif_upload_ct16(packet, pixels, row_words, rows, base / 4, stride);
    SyncDCache(pixels, pixels + row_words * rows);
    ps2_dma_send_chain(PS2_DMA_GIF, packet, chain_qwc);
    ps2_dma_wait(PS2_DMA_GIF);

    const uint64_t fb = GS_SET_DISPFB(base / 8192, stride / 64, PS_GPU24, 0, 0);
    fence_display_copy();
    queue_display_buffer(fb, 1, bank_size);
    set_scanout_output(OUTPUT_PACKED);
    last_x = x;
    last_y = y;
    last_words = words;
    last_height = height;
    last_generation = vram_gen_counter;
    ++packed_scanouts;
}

#if GAME_OSD
void scanout_set_osd(const struct osd_view *view)
{
    if (view)
        osd_state = *view;
    else
        osd_state.active = 0;
}

void scanout_set_hud_enabled(int enable)
{
    scanout_hud_enabled = enable ? 1 : 0;
    if (!scanout_hud_enabled)
        hud.span_count = 0;
    packed_hud_revision = ~hud.revision;
}

void scanout_set_filter(int smooth)
{
    int want = smooth ? 1 : 0;
    if (scanout_filter == want)
        return;
    scanout_filter = want;
    last_generation = ~vram_gen_counter;
    gs_update_display();
}

void scanout_set_progressive(int enable_480p)
{
    int want = enable_480p ? 1 : 0;
    if (scanout_progressive == want)
        return;
    scanout_finish_copy();
    Prim_FlushBatch();
    Flush_GIF_Sync();
    scanout_progressive = want;
    ps2_gs_init(want, 640, want ? 480 : 448, PSX_VRAM_PSM);
    output = OUTPUT_OFF;
    last_generation = ~vram_gen_counter;
    gs_update_display();
}

void scanout_present_osd_frame(void)
{
    const int height = (disp_range_y2 - disp_range_y1) * (disp_vres + 1);
    if ((gpu_stat & DISPLAY_DISABLED) || height <= 0 || gpu_transfer_words) {
        /* Fallback black canvas on FRAME_2 when paused during a blank/disabled screen. */
        if (!scanout_finish_copy()) return;
        const unsigned w = 320u, h = 240u, stride = 320u;
        Prim_FlushBatch();
        const unsigned base = reserve_back_buffer(GS_PACKED_BYTES / 2);
        if (gif_buffer_end_safe - fast_gif_ptr <= 16) Flush_GIF();
        Push_GIF_Tag(GIF_TAG_LO(10, 1, 0, 0, 0, 1), GIF_REG_AD);
        Push_GIF_Data(GS_SET_FRAME(base / 8192, stride / 64, PSX_VRAM_PSM, 0), GS_REG_FRAME_2);
        Push_GIF_Data(GS_SET_ZBUF(0, 0, 1), GS_REG_ZBUF_2);
        Push_GIF_Data(GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, 1), GS_REG_TEST_2);
        Push_GIF_Data(GS_SET_SCISSOR(0, w - 1, 0, h - 1), GS_REG_SCISSOR_2);
        Push_GIF_Data(0, GS_REG_XYOFFSET_2);
        Push_GIF_Data(0, GS_REG_FBA_2);
        Push_GIF_Data(GS_SET_PRIM(6, 0, 0, 0, 0, 0, 0, 1, 0), GS_REG_PRIM);
        Push_GIF_Data(GS_SET_RGBAQ(0, 0, 0, 0x80, 0x3f800000), GS_REG_RGBAQ);
        Push_GIF_Data(GS_SET_XYZ(0, 0, 0), GS_REG_XYZ2);
        Push_GIF_Data(GS_SET_XYZ(w << 4, h << 4, 0), GS_REG_XYZ2);
        draw_osd_rgb15(base, stride, w, h);
        const int repeat_x = SCANOUT_IS_480P() ? (1440 / 320) : ((2560 + 160) / 320);
        const int dx = SCANOUT_IS_480P() ? (232 + (1440 - 320 * repeat_x) / 2)
                                         : (650 + (2560 - 320 * repeat_x) / 2);
        const int dy = SCANOUT_IS_480P() ? 35 : 48;
        scanout_set_geometry(GS_SET_DISPLAY(dx, dy, repeat_x - 1, 1, 320 * repeat_x - 1, 479));
        fence_display_copy();
        queue_display_buffer(GS_SET_DISPFB(base / 8192, stride / 64, PSX_VRAM_PSM, 0, 0), 2, GS_PACKED_BYTES / 2);
        set_scanout_output(OUTPUT_DIRECT);
        return;
    }
    present_packed_scanout();
}
#endif
