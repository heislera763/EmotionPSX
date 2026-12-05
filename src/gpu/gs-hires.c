/*
 * EmotionPSX — Selective 2x Internal 3D PS2 GS Resolution Pipeline
 *
 * Renders eligible progressive PS1 display framebuffers (256/320/512/640 x <=256)
 * directly into the two reserved 640 KiB CT16S GS scanout banks at 640 x (2*H),
 * while keeping PS1 1024x512 VRAM (FBP 0), all 32 4BPP texture slots, and all
 * 12 8BPP texture slots intact. Synchronizes CPU uploads, VRAM copies, fills,
 * readbacks, and framebuffer-as-texture samples transparently via GS Context 2.
 */
#include "gs.h"
#include "scanout.h"

#ifdef GAME_HIRES
int gs_hires_enabled = GAME_HIRES;
#else
int gs_hires_enabled = 0;
#endif

struct hires_tracker gs_hires;
int gs_hires_active = 0;
int gs_hires_dirty_route = 0;
int gs_hires_ox_sub = 0;
int gs_hires_oy_sub = 0;
int gs_hires_sx_fp4 = 16;
int gs_hires_sy_fp4 = 16;

static void emit_ctx2_blit_vram_to_slot(const struct hires_slot *s,
                                        int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0)
        return;
    Prim_FlushBatch();
    if (gif_buffer_end_safe - fast_gif_ptr <= 24)
        Flush_GIF();

    const unsigned dx0 = (unsigned)((x - s->psx_x) * s->sx_fp4);
    const unsigned dy0 = (unsigned)((y - s->psx_y) * s->sy_fp4);
    const unsigned dx1 = (unsigned)((x + w - s->psx_x) * s->sx_fp4);
    const unsigned dy1 = (unsigned)((y + h - s->psx_y) * s->sy_fp4);

    Push_GIF_Tag(GIF_TAG_LO(18, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_FRAME(s->base / 8192u, s->stride / 64u, PSX_VRAM_PSM, 0), GS_REG_FRAME_2);
    Push_GIF_Data(GS_SET_ZBUF(0, 0, 1), GS_REG_ZBUF_2);
    Push_GIF_Data(GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, 1), GS_REG_TEST_2);
    Push_GIF_Data(GS_SET_SCISSOR(0, (unsigned)s->out_w - 1u, 0, (unsigned)s->out_h - 1u), GS_REG_SCISSOR_2);
    Push_GIF_Data(0, GS_REG_XYOFFSET_2);
    Push_GIF_Data(0, GS_REG_FBA_2);
    Push_GIF_Data(GS_SET_TEX0(0, PSX_VRAM_FBW, PSX_VRAM_PSM, 10, 9, 1, 1, 0, 0, 0, 0, 0), GS_REG_TEX0_2);
    Push_GIF_Data(GS_SET_TEX1(1, 0, 0, 0, 0, 0, 0), GS_REG_TEX1_2);
    Push_GIF_Data(0, GS_REG_CLAMP_2);
    Push_GIF_Data(0, GS_REG_TEXFLUSH);
    Push_GIF_Data(0, GS_REG_DTHE);
    /* SPRITE (6), TME=1, FST=1 (UV), CTXT=2 (1) */
    Push_GIF_Data(GS_SET_PRIM(6, 0, 1, 0, 0, 0, 1, 1, 0), GS_REG_PRIM);
    Push_GIF_Data(GS_SET_RGBAQ(128, 128, 128, 128, 0x3F800000), GS_REG_RGBAQ);
    Push_GIF_Data(GS_SET_UV((unsigned)x << 4, (unsigned)y << 4), GS_REG_UV);
    Push_GIF_Data(GS_SET_XYZ(dx0, dy0, 0), GS_REG_XYZ2);
    Push_GIF_Data(GS_SET_UV((unsigned)(x + w) << 4, (unsigned)(y + h) << 4), GS_REG_UV);
    Push_GIF_Data(GS_SET_XYZ(dx1, dy1, 0), GS_REG_XYZ2);
    Push_GIF_Data(GS_SET_DTHE(gs_state.dthe), GS_REG_DTHE);
    gs_state.last_cmd_key = -1;
}

static void emit_ctx2_sync_slot_to_vram(struct hires_slot *s)
{
    if (!s->valid || !s->dirty_1x)
        return;
    Prim_FlushBatch();
    if (gif_buffer_end_safe - fast_gif_ptr <= 24)
        Flush_GIF();

    Push_GIF_Tag(GIF_TAG_LO(19, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_FRAME(0, PSX_VRAM_FBW, PSX_VRAM_PSM, 0), GS_REG_FRAME_2);
    Push_GIF_Data(GS_SET_ZBUF(0, 0, 1), GS_REG_ZBUF_2);
    Push_GIF_Data(GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, 1), GS_REG_TEST_2);
    Push_GIF_Data(GS_SET_SCISSOR(0, PSX_VRAM_WIDTH - 1, 0, PSX_VRAM_HEIGHT - 1), GS_REG_SCISSOR_2);
    Push_GIF_Data(0, GS_REG_XYOFFSET_2);
    Push_GIF_Data(0, GS_REG_FBA_2);
    Push_GIF_Data(GS_SET_TEX0(s->base / 256u, s->stride / 64u, PSX_VRAM_PSM, 10, 9,
                              1, 1, 0, 0, 0, 0, 0), GS_REG_TEX0_2);
    Push_GIF_Data(GS_SET_TEX1(1, 0, 0, 0, 0, 0, 0), GS_REG_TEX1_2);
    Push_GIF_Data(0, GS_REG_CLAMP_2);
    Push_GIF_Data(0, GS_REG_TEXFLUSH);
    Push_GIF_Data(0, GS_REG_DTHE);
    Push_GIF_Data(GS_SET_PRIM(6, 0, 1, 0, 0, 0, 1, 1, 0), GS_REG_PRIM);
    Push_GIF_Data(GS_SET_RGBAQ(128, 128, 128, 128, 0x3F800000), GS_REG_RGBAQ);
    Push_GIF_Data(GS_SET_UV(0, 0), GS_REG_UV);
    Push_GIF_Data(GS_SET_XYZ((unsigned)s->psx_x << 4, (unsigned)s->psx_y << 4, 0), GS_REG_XYZ2);
    Push_GIF_Data(GS_SET_UV((unsigned)s->out_w << 4, (unsigned)s->out_h << 4), GS_REG_UV);
    Push_GIF_Data(GS_SET_XYZ((unsigned)(s->psx_x + s->psx_w) << 4,
                             (unsigned)(s->psx_y + s->psx_h) << 4, 0), GS_REG_XYZ2);
    Push_GIF_Data(0, GS_REG_TEXFLUSH);
    Push_GIF_Data(GS_SET_DTHE(gs_state.dthe), GS_REG_DTHE);
    s->dirty_1x = 0;
    gs_state.last_cmd_key = -1;
}

void gs_hires_blit_slot_to_bank(const struct hires_slot *s, unsigned dst_base, unsigned dst_stride)
{
    Prim_FlushBatch();
    if (gif_buffer_end_safe - fast_gif_ptr <= 24)
        Flush_GIF();

    Push_GIF_Tag(GIF_TAG_LO(18, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_FRAME(dst_base / 8192u, dst_stride / 64u, PSX_VRAM_PSM, 0), GS_REG_FRAME_2);
    Push_GIF_Data(GS_SET_ZBUF(0, 0, 1), GS_REG_ZBUF_2);
    Push_GIF_Data(GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, 1), GS_REG_TEST_2);
    Push_GIF_Data(GS_SET_SCISSOR(0, (unsigned)s->out_w - 1u, 0, (unsigned)s->out_h - 1u), GS_REG_SCISSOR_2);
    Push_GIF_Data(0, GS_REG_XYOFFSET_2);
    Push_GIF_Data(0, GS_REG_FBA_2);
    Push_GIF_Data(GS_SET_TEX0(s->base / 256u, s->stride / 64u, PSX_VRAM_PSM, 10, 9,
                              1, 1, 0, 0, 0, 0, 0), GS_REG_TEX0_2);
    Push_GIF_Data(GS_SET_TEX1(1, 0, 0, 0, 0, 0, 0), GS_REG_TEX1_2);
    Push_GIF_Data(0, GS_REG_CLAMP_2);
    Push_GIF_Data(0, GS_REG_TEXFLUSH);
    Push_GIF_Data(0, GS_REG_DTHE);
    Push_GIF_Data(GS_SET_PRIM(6, 0, 1, 0, 0, 0, 1, 1, 0), GS_REG_PRIM);
    Push_GIF_Data(GS_SET_RGBAQ(128, 128, 128, 128, 0x3F800000), GS_REG_RGBAQ);
    Push_GIF_Data(GS_SET_UV(0, 0), GS_REG_UV);
    Push_GIF_Data(GS_SET_XYZ(0, 0, 0), GS_REG_XYZ2);
    Push_GIF_Data(GS_SET_UV((unsigned)s->out_w << 4, (unsigned)s->out_h << 4), GS_REG_UV);
    Push_GIF_Data(GS_SET_XYZ((unsigned)s->out_w << 4, (unsigned)s->out_h << 4, 0), GS_REG_XYZ2);
    Push_GIF_Data(GS_SET_DTHE(gs_state.dthe), GS_REG_DTHE);
    gs_state.last_cmd_key = -1;
}

void gs_hires_init(void)
{
    hires_tracker_init(&gs_hires, GS_BANK_SPLIT - GS_PACKED_BYTES / 2u, GS_BANK_SPLIT);
    gs_hires_active = 0;
    gs_hires_dirty_route = gs_hires_enabled ? 1 : 0;
    gs_hires_ox_sub = 0;
    gs_hires_oy_sub = 0;
    gs_hires_sx_fp4 = 16;
    gs_hires_sy_fp4 = 16;
    if (gs_hires_enabled)
        Tex_Cache_ReserveScanout(GS_PACKED_BYTES);
}

void gs_hires_bind_1x(void)
{
    if (gs_hires_active) {
        Prim_FlushBatch();
        if (gif_buffer_end_safe - fast_gif_ptr <= 8)
            Flush_GIF();
        Push_GIF_Tag(GIF_TAG_LO(1, 1, 0, 0, 0, 1), GIF_REG_AD);
        Push_GIF_Data(GS_SET_FRAME(0, PSX_VRAM_FBW, PSX_VRAM_PSM, 0), GS_REG_FRAME_1);
        gs_hires.active_slot = -1;
        gs_hires_active = 0;
        gs_hires_ox_sub = 0;
        gs_hires_oy_sub = 0;
        gs_hires_sx_fp4 = 16;
        gs_hires_sy_fp4 = 16;
        gs_set_scissor(draw_clip_x1, draw_clip_y1, draw_clip_x2, draw_clip_y2);
    }
}

void gs_hires_on_draw_area(void)
{
    if (gs_hires_enabled)
        gs_hires_dirty_route = 1;
}

void gs_hires_on_display_start(int x, int y)
{
    hires_record_display_origin(&gs_hires, x, y);
    if (gs_hires_enabled)
        gs_hires_dirty_route = 1;
}

void gs_hires_route_draw(void)
{
    gs_hires_dirty_route = 0;
    if (!gs_hires_enabled) {
        gs_hires_bind_1x();
        return;
    }

    static const int widths[4] = {256, 320, 512, 640};
    const int disp_w = disp_hres368 ? 368 : widths[disp_hres & 3u];
    const int disp_h = (disp_range_y2 - disp_range_y1) * ((int)disp_vres + 1);
    int ow, oh, sxf, syf;
    if (!hires_choose_scale(disp_w, disp_h, (int)disp_vres,
                            (int)((gpu_stat & PSX_DISPLAY_RGB24) != 0),
                            &ow, &oh, &sxf, &syf)) {
        gs_hires_bind_1x();
        gs_set_scissor(draw_clip_x1, draw_clip_y1, draw_clip_x2, draw_clip_y2);
        return;
    }

    int rx, ry;
    if (!hires_resolve_draw_anchor(&gs_hires,
                                   draw_clip_x1, draw_clip_y1, draw_clip_x2, draw_clip_y2,
                                   display_start_x, display_start_y, disp_w, disp_h,
                                   &rx, &ry)) {
        gs_hires_bind_1x();
        gs_set_scissor(draw_clip_x1, draw_clip_y1, draw_clip_x2, draw_clip_y2);
        return;
    }

    Tex_Cache_ReserveScanout(GS_PACKED_BYTES);

    int is_new = 0;
    int slot_idx = hires_find_or_pick_slot(&gs_hires, rx, ry, disp_w, disp_h,
                                           scanout_front_bank(), &is_new);
    struct hires_slot *s = &gs_hires.slots[slot_idx];
    if (is_new) {
        if (s->valid && s->dirty_1x)
            emit_ctx2_sync_slot_to_vram(s);
        s->psx_x = rx;
        s->psx_y = ry;
        s->psx_w = disp_w;
        s->psx_h = disp_h;
        s->out_w = ow;
        s->out_h = oh;
        s->stride = ((unsigned)ow + 63u) & ~63u;
        s->sx_fp4 = sxf;
        s->sy_fp4 = syf;
        s->valid = 1;
        s->dirty_1x = 0;
        emit_ctx2_blit_vram_to_slot(s, rx, ry, disp_w, disp_h);
    }

    Prim_FlushBatch();
    if (gif_buffer_end_safe - fast_gif_ptr <= 8)
        Flush_GIF();

    int scx1, scy1, scx2, scy2;
    hires_compute_scissor(s, draw_clip_x1, draw_clip_y1, draw_clip_x2, draw_clip_y2,
                          &scx1, &scy1, &scx2, &scy2);
    Push_GIF_Tag(GIF_TAG_LO(2, 1, 0, 0, 0, 1), GIF_REG_AD);
    Push_GIF_Data(GS_SET_FRAME(s->base / 8192u, s->stride / 64u, PSX_VRAM_PSM, 0), GS_REG_FRAME_1);
    Push_GIF_Data(GS_SET_SCISSOR((unsigned)scx1, (unsigned)scx2, (unsigned)scy1, (unsigned)scy2),
                  GS_REG_SCISSOR_1);

    gs_hires.active_slot = slot_idx;
    gs_hires_active = 1;
    gs_hires_ox_sub = s->psx_x;
    gs_hires_oy_sub = s->psx_y;
    gs_hires_sx_fp4 = s->sx_fp4;
    gs_hires_sy_fp4 = s->sy_fp4;
}

void gs_hires_on_vram_write(int x, int y, int w, int h)
{
    if (!gs_hires_enabled || w <= 0 || h <= 0)
        return;
    for (int dy = 0; dy < h;) {
        int top = (y + dy) & (PSX_VRAM_HEIGHT - 1);
        int rows = PSX_VRAM_HEIGHT - top;
        if (rows > h - dy) rows = h - dy;
        for (int dx = 0; dx < w;) {
            int left = (x + dx) & (PSX_VRAM_WIDTH - 1);
            int cols = PSX_VRAM_WIDTH - left;
            if (cols > w - dx) cols = w - dx;
            for (int i = 0; i < HIRES_SLOTS; ++i) {
                const struct hires_slot *s = &gs_hires.slots[i];
                struct hires_rect ov;
                if (s->valid &&
                    hires_rect_intersect(s->psx_x, s->psx_y, s->psx_w, s->psx_h,
                                         left, top, cols, rows, &ov)) {
                    emit_ctx2_blit_vram_to_slot(s, ov.x, ov.y, ov.w, ov.h);
                }
            }
            dx += cols;
        }
        dy += rows;
    }
}

void gs_hires_on_fill_vram(int x, int y, int w, int h, uint32_t r, uint32_t g, uint32_t b)
{
    if (!gs_hires_enabled || w <= 0 || h <= 0)
        return;
    for (int dy = 0; dy < h;) {
        int top = (y + dy) & (PSX_VRAM_HEIGHT - 1);
        int rows = PSX_VRAM_HEIGHT - top;
        if (rows > h - dy) rows = h - dy;
        for (int dx = 0; dx < w;) {
            int left = (x + dx) & (PSX_VRAM_WIDTH - 1);
            int cols = PSX_VRAM_WIDTH - left;
            if (cols > w - dx) cols = w - dx;
            for (int i = 0; i < HIRES_SLOTS; ++i) {
                struct hires_slot *s = &gs_hires.slots[i];
                struct hires_rect ov;
                if (!s->valid ||
                    !hires_rect_intersect(s->psx_x, s->psx_y, s->psx_w, s->psx_h,
                                          left, top, cols, rows, &ov))
                    continue;
                Prim_FlushBatch();
                if (gif_buffer_end_safe - fast_gif_ptr <= 16)
                    Flush_GIF();
                unsigned dx0 = (unsigned)((ov.x - s->psx_x) * s->sx_fp4);
                unsigned dy0 = (unsigned)((ov.y - s->psx_y) * s->sy_fp4);
                unsigned dx1 = (unsigned)((ov.x + ov.w - s->psx_x) * s->sx_fp4);
                unsigned dy1 = (unsigned)((ov.y + ov.h - s->psx_y) * s->sy_fp4);
                Push_GIF_Tag(GIF_TAG_LO(12, 1, 0, 0, 0, 1), GIF_REG_AD);
                Push_GIF_Data(GS_SET_FRAME(s->base / 8192u, s->stride / 64u, PSX_VRAM_PSM, 0), GS_REG_FRAME_2);
                Push_GIF_Data(GS_SET_ZBUF(0, 0, 1), GS_REG_ZBUF_2);
                Push_GIF_Data(GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, 1), GS_REG_TEST_2);
                Push_GIF_Data(GS_SET_SCISSOR(0, (unsigned)s->out_w - 1u, 0, (unsigned)s->out_h - 1u), GS_REG_SCISSOR_2);
                Push_GIF_Data(0, GS_REG_XYOFFSET_2);
                Push_GIF_Data(0, GS_REG_FBA_2);
                Push_GIF_Data(0, GS_REG_DTHE);
                Push_GIF_Data(GS_SET_PRIM(6, 0, 0, 0, 0, 0, 0, 1, 0), GS_REG_PRIM);
                Push_GIF_Data(GS_SET_RGBAQ(r, g, b, 0x40, 0x3F800000), GS_REG_RGBAQ);
                Push_GIF_Data(GS_SET_XYZ(dx0, dy0, 0), GS_REG_XYZ2);
                Push_GIF_Data(GS_SET_XYZ(dx1, dy1, 0), GS_REG_XYZ2);
                Push_GIF_Data(GS_SET_DTHE(gs_state.dthe), GS_REG_DTHE);
                gs_state.last_cmd_key = -1;
                if (ov.x == s->psx_x && ov.y == s->psx_y &&
                    ov.w == s->psx_w && ov.h == s->psx_h)
                    s->dirty_1x = 0;
            }
            dx += cols;
        }
        dy += rows;
    }
}

void gs_hires_sync_before_vram_read(int x, int y, int w, int h)
{
    if (!gs_hires_enabled || w <= 0 || h <= 0)
        return;
    int synced = 0;
    for (int dy = 0; dy < h;) {
        int top = (y + dy) & (PSX_VRAM_HEIGHT - 1);
        int rows = PSX_VRAM_HEIGHT - top;
        if (rows > h - dy) rows = h - dy;
        for (int dx = 0; dx < w;) {
            int left = (x + dx) & (PSX_VRAM_WIDTH - 1);
            int cols = PSX_VRAM_WIDTH - left;
            if (cols > w - dx) cols = w - dx;
            for (int i = 0; i < HIRES_SLOTS; ++i) {
                struct hires_slot *s = &gs_hires.slots[i];
                if (s->valid && s->dirty_1x &&
                    hires_rect_intersect(s->psx_x, s->psx_y, s->psx_w, s->psx_h,
                                         left, top, cols, rows, NULL)) {
                    emit_ctx2_sync_slot_to_vram(s);
                    synced = 1;
                }
            }
            dx += cols;
        }
        dy += rows;
    }
    if (synced)
        Flush_GIF();
}

int gs_hires_find_scanout_slot(int disp_x, int disp_y, int disp_w, int disp_h)
{
    if (!gs_hires_enabled)
        return -1;
    for (int i = 0; i < HIRES_SLOTS; ++i) {
        if (hires_slot_matches_display(&gs_hires.slots[i], disp_x, disp_y, disp_w, disp_h))
            return i;
    }
    return -1;
}

int gs_hires_promote_scanout_slot(int disp_x, int disp_y, int disp_w, int disp_h)
{
    if (!gs_hires_enabled)
        return -1;
    if (disp_x < 0 || disp_y < 0 ||
        disp_x + disp_w > PSX_VRAM_WIDTH || disp_y + disp_h > PSX_VRAM_HEIGHT)
        return -1;
    int ow, oh, sxf, syf;
    if (!hires_choose_scale(disp_w, disp_h, (int)disp_vres,
                            (int)((gpu_stat & PSX_DISPLAY_RGB24) != 0),
                            &ow, &oh, &sxf, &syf))
        return -1;

    Tex_Cache_ReserveScanout(GS_PACKED_BYTES);
    int idx = hires_pick_promote_slot(&gs_hires, scanout_front_bank());
    struct hires_slot *s = &gs_hires.slots[idx];
    if (s->valid && s->dirty_1x)
        emit_ctx2_sync_slot_to_vram(s);
    if (gs_hires.active_slot == idx) {
        gs_hires_bind_1x();
        gs_hires_dirty_route = 1;
    }
    s->psx_x = disp_x;
    s->psx_y = disp_y;
    s->psx_w = disp_w;
    s->psx_h = disp_h;
    s->out_w = ow;
    s->out_h = oh;
    s->stride = ((unsigned)ow + 63u) & ~63u;
    s->sx_fp4 = sxf;
    s->sy_fp4 = syf;
    s->valid = 1;
    s->dirty_1x = 0;
    emit_ctx2_blit_vram_to_slot(s, disp_x, disp_y, disp_w, disp_h);
    hires_record_display_origin(&gs_hires, disp_x, disp_y);
    return idx;
}

void gs_hires_sync_all_to_vram(void)
{
    for (int i = 0; i < HIRES_SLOTS; ++i) {
        if (gs_hires.slots[i].valid && gs_hires.slots[i].dirty_1x)
            emit_ctx2_sync_slot_to_vram(&gs_hires.slots[i]);
    }
}

void gs_hires_invalidate_bank(unsigned base)
{
    for (int i = 0; i < HIRES_SLOTS; ++i) {
        if (gs_hires.slots[i].base == base) {
            if (gs_hires.slots[i].valid && gs_hires.slots[i].dirty_1x)
                emit_ctx2_sync_slot_to_vram(&gs_hires.slots[i]);
            if (gs_hires.active_slot == i)
                gs_hires_bind_1x();
            gs_hires.slots[i].valid = 0;
            gs_hires.slots[i].dirty_1x = 0;
            if (gs_hires_enabled)
                gs_hires_dirty_route = 1;
        }
    }
}

void gpu_set_hires(int enable)
{
    int want = enable ? 1 : 0;
    if (gs_hires_enabled == want)
        return;
    scanout_finish_copy();
    Prim_FlushBatch();
    if (!want) {
        for (int i = 0; i < HIRES_SLOTS; ++i)
            emit_ctx2_sync_slot_to_vram(&gs_hires.slots[i]);
        gs_hires_bind_1x();
        hires_tracker_invalidate_all(&gs_hires);
        gs_hires_enabled = 0;
        gs_hires_dirty_route = 0;
        gs_update_display();
        Flush_GIF();
    } else {
        Tex_Cache_ReserveScanout(GS_PACKED_BYTES);
        hires_tracker_invalidate_all(&gs_hires);
        gs_hires_enabled = 1;
        gs_hires_dirty_route = 1;
        Flush_GIF();
    }
}
