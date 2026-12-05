/*
 * EmotionPSX — PS1 Root Counters (Timers 0, 1, 2)
 *
 * Implements the three 16-bit hardware root counters with lazy cycle sync,
 * scheduler-driven IRQ delivery, raster-synchronized dotclock/HBlank counting,
 * sync modes 0..3, and fast-path polling bounds for the EE JIT.
 */
#include <stdint.h>
#include "emotion.h"
#include "scheduler.h"
#include "psx_timers.h"
#include "psx_raster.h"
#include "gpu.h"
#include "config.h"

enum {
    TMR_SYNC_EN      = 1u << 0,
    TMR_RESET_TGT    = 1u << 3,
    TMR_IRQ_TGT      = 1u << 4,
    TMR_IRQ_OVF      = 1u << 5,
    TMR_IRQ_REPEAT   = 1u << 6,
    TMR_FLAG_TGT     = 1u << 11,
    TMR_FLAG_OVF     = 1u << 12,
    TMR_VISIBLE_CYCLES = 1630u,
};

typedef struct {
    uint32_t value;
    uint32_t mode;
    uint32_t target;
    uint64_t sync_cycle;
    uint64_t mode_cycle;
    uint32_t divider;
    uint8_t  stopped;
    uint8_t  irq_latched;
    uint8_t  mode3_released;
} root_timer_t;

#ifndef PLATFORM_PS2
uint64_t jit_chain_origin_cycle;
uint64_t timer1_fast_safe_until;
uint32_t timer1_fast_val;
uint64_t timer2_mode_fast_safe_until;
uint32_t timer2_mode_fast_val;
#endif

static root_timer_t rc[3] = {
    { .divider = 1u },
    { .divider = 1u },
    { .divider = 1u },
};

static uint64_t t1_hblank_cursor;
static uint64_t t0_dot_cursor;
static uint32_t t0_dot_num;
static uint32_t t0_dot_rem;

static void tmr_cb0(int late);
static void tmr_cb1(int late);
static void tmr_cb2(int late);
static const sched_callback_t tmr_callbacks[3] = { tmr_cb0, tmr_cb1, tmr_cb2 };

static inline int uses_ext_raster(uint32_t mode)
{
    return ((mode & 0x101u) == 0x100u) && Raster_IsRunning();
}

static inline uint32_t line_cycles(void)
{
    return psx_config.region_pal ? CYCLES_PER_HBLANK_PAL : CYCLES_PER_HBLANK_NTSC;
}

static uint32_t count_visible_cycles(uint64_t start, uint64_t end)
{
    uint32_t cps = line_cycles();
    uint32_t vis = TMR_VISIBLE_CYCLES;
    if (end <= start || cps == 0u)
        return 0u;

    uint32_t phase = (uint32_t)((start - hblank_frame_start_cycle) % cps);
    uint32_t rem = (uint32_t)(end - start);
    uint32_t acc = 0u;

    uint32_t to_eol = cps - phase;
    if (rem <= to_eol) {
        if (phase < vis) {
            uint32_t vis_left = vis - phase;
            acc = (rem < vis_left) ? rem : vis_left;
        }
        return acc;
    }

    if (phase < vis)
        acc += vis - phase;
    rem -= to_eol;

    uint32_t whole_lines = rem / cps;
    acc += whole_lines * vis;
    rem -= whole_lines * cps;
    acc += (rem < vis) ? rem : vis;
    return acc;
}

static void refresh_divider(int id)
{
    if (id < 0 || id > 2)
        return;

    uint32_t clk_src = (rc[id].mode >> 8) & 3u;
    if (id == 0 && (clk_src == 1u || clk_src == 3u)) {
        static const uint8_t div_tbl[4] = {
            DOTCLOCK_DIV_256, DOTCLOCK_DIV_320, DOTCLOCK_DIV_512, DOTCLOCK_DIV_640
        };
        static const uint8_t num_tbl[4] = {
            DOTCLOCK_NUM_256, DOTCLOCK_NUM_320, DOTCLOCK_NUM_512, DOTCLOCK_NUM_640
        };
        if (disp_hres368) {
            rc[0].divider = DOTCLOCK_DIV_368;
            t0_dot_num = DOTCLOCK_NUM_368;
        } else {
            unsigned idx = (disp_hres <= 3) ? (unsigned)disp_hres : 1u;
            rc[0].divider = div_tbl[idx];
            t0_dot_num = num_tbl[idx];
        }
        Raster_SetDotDivider(guest_current_cycle(), t0_dot_num / 7u);
        t0_dot_rem = 0u;
        return;
    }

    if (id == 0)
        t0_dot_num = 0u;

    if (id == 1 && (clk_src == 1u || clk_src == 3u)) {
        rc[1].divider = line_cycles() - 1u;
        return;
    }

    if (id == 2 && (clk_src == 2u || clk_src == 3u)) {
        rc[2].divider = 8u;
        return;
    }

    rc[id].divider = 1u;
}

static void refresh_stopped(int id)
{
    if (id < 0 || id > 2)
        return;
    uint32_t m = rc[id].mode;
    uint32_t sm = (m >> 1) & 3u;
    rc[id].stopped = (uint8_t)(id == 2 && (m & TMR_SYNC_EN) && (sm == 0u || sm == 3u));
}

static inline void advance_ticks(int id, uint32_t mode, uint32_t ticks)
{
    if (ticks == 0u)
        return;

    uint32_t cur = rc[id].value & 0xFFFFu;
    uint32_t tgt = rc[id].target & 0xFFFFu;
    uint32_t sum = cur + ticks;
    int hit_tgt = 0;
    int hit_ovf = 0;

    if ((mode & TMR_RESET_TGT) && tgt > 0u) {
        /* Reset-on-target includes a 1-tick dead-zero slot (period = target + 2). */
        if ((cur < tgt && sum >= tgt) || (cur == tgt + 1u && ticks > tgt)) {
            hit_tgt = 1;
            rc[id].mode |= TMR_FLAG_TGT;
        }
        if (sum > tgt) {
            if (tgt >= 0xFFFFu && sum > 0xFFFFu) {
                hit_ovf = 1;
                rc[id].mode |= TMR_FLAG_OVF;
            }
            sum %= (tgt + 2u);
        }
        rc[id].value = sum;
    } else {
        if (tgt > 0u && cur < tgt && sum >= tgt) {
            hit_tgt = 1;
            rc[id].mode |= TMR_FLAG_TGT;
        }
        if (sum > 0xFFFFu) {
            hit_ovf = 1;
            rc[id].mode |= TMR_FLAG_OVF;
            sum -= 0x10000u;
        }
        rc[id].value = sum & 0xFFFFu;
    }

    int allow_irq = (mode & TMR_IRQ_REPEAT) || !rc[id].irq_latched;
    if (allow_irq && hit_tgt && (mode & TMR_IRQ_TGT)) {
        SignalInterrupt(4 + id);
        rc[id].irq_latched = 1u;
    }
    if (allow_irq && hit_ovf && (mode & TMR_IRQ_OVF)) {
        SignalInterrupt(4 + id);
        rc[id].irq_latched = 1u;
    }
}

static inline uint32_t consume_t1_hblanks(uint64_t now)
{
    uint64_t hb = Raster_HBlankCount(now);
    uint32_t delta = (uint32_t)(hb - t1_hblank_cursor);
    t1_hblank_cursor = hb;
    rc[1].sync_cycle = now;
    return delta;
}

static void sync_timer(int id)
{
    if (id < 0 || id > 2)
        return;
    if (id == 1)
        timer1_fast_safe_until = 0;
    else if (id == 2)
        timer2_mode_fast_safe_until = 0;

    uint64_t now = guest_current_cycle();
    if (rc[id].stopped) {
        rc[id].sync_cycle = now;
        return;
    }

    uint32_t div = rc[id].divider;
    uint64_t span = now - rc[id].sync_cycle;
    uint32_t mode = rc[id].mode;

    if ((mode & TMR_SYNC_EN) && id == 0) {
        uint32_t sm = (mode >> 1) & 3u;
        uint32_t cps = line_cycles();
        uint32_t vis = TMR_VISIBLE_CYCLES;
        uint64_t off0 = rc[0].sync_cycle - hblank_frame_start_cycle;
        uint64_t off1 = now - hblank_frame_start_cycle;
        uint32_t p0 = (uint32_t)(off0 % cps);
        uint32_t p1 = (uint32_t)(off1 % cps);
        uint32_t s0 = (uint32_t)(off0 / cps);
        uint32_t s1 = (uint32_t)(off1 / cps);
        int crossed = (s1 > s0) || (s1 == s0 && p0 < vis && p1 >= vis);

        switch (sm) {
        case 0:
            span = count_visible_cycles(rc[0].sync_cycle, now);
            break;
        case 1:
            if (crossed) {
                rc[0].value = 0u;
                if (t0_dot_num > 0u)
                    t0_dot_rem = 0u;
                uint64_t last_hb = (p1 >= vis)
                    ? (hblank_frame_start_cycle + (uint64_t)s1 * cps + vis)
                    : (s1 > 0u ? (hblank_frame_start_cycle + (uint64_t)(s1 - 1u) * cps + vis)
                               : rc[0].sync_cycle);
                span = now - last_hb;
            }
            break;
        case 2:
            rc[0].value = 0u;
            if (t0_dot_num > 0u)
                t0_dot_rem = 0u;
            if (p1 < vis) {
                rc[0].sync_cycle = now;
                return;
            }
            span = now - (hblank_frame_start_cycle + (uint64_t)s1 * cps + vis);
            break;
        case 3:
            if (!rc[0].mode3_released) {
                if (!crossed) {
                    rc[0].sync_cycle = now;
                    return;
                }
                rc[0].mode3_released = 1u;
                rc[0].value = 0u;
                if (t0_dot_num > 0u)
                    t0_dot_rem = 0u;
                uint64_t first_hb = hblank_frame_start_cycle +
                    (uint64_t)(p0 < vis ? s0 : (s0 + 1u)) * cps + vis;
                span = now - first_hb;
            }
            break;
        }
    } else if ((mode & TMR_SYNC_EN) && id == 1) {
        uint32_t sm = (mode >> 1) & 3u;
        uint32_t cps = line_cycles();
        uint32_t vb_sl = psx_config.region_pal ? VBLANK_START_SCANLINE_PAL : VBLANK_START_SCANLINE_NTSC;
        uint32_t lines = psx_config.region_pal ? SCANLINES_PER_FRAME_PAL : SCANLINES_PER_FRAME;
        uint32_t cpf = lines * cps;
        uint64_t f_off = now - hblank_frame_start_cycle;
        uint32_t f_phase = (uint32_t)(f_off % cpf);
        uint32_t vb_off = vb_sl * cps;
        int in_vb = (f_phase >= vb_off);

        switch (sm) {
        case 0:
            if (in_vb) {
                rc[1].sync_cycle = now;
                return;
            }
            break;
        case 1: {
            uint32_t from_phase = (uint32_t)((rc[1].sync_cycle - hblank_frame_start_cycle) % cpf);
            int crossed = (span >= cpf) ||
                          (from_phase < vb_off && f_phase >= vb_off) ||
                          (f_phase < from_phase);
            if (crossed) {
                rc[1].value = 0u;
                uint64_t vb_at = hblank_frame_start_cycle + (f_off / cpf) * cpf + vb_off;
                if (vb_at > now)
                    vb_at -= cpf;
                span = now - vb_at;
            }
            break;
        }
        case 2:
            if (!in_vb) {
                rc[1].value = 0u;
                rc[1].sync_cycle = now;
                return;
            }
            break;
        case 3:
            if (!rc[1].mode3_released) {
                if (in_vb || (now - rc[1].mode_cycle) >= cpf) {
                    rc[1].mode3_released = 1u;
                    rc[1].value = 0u;
                    rc[1].sync_cycle = now;
                } else {
                    rc[1].sync_cycle = now;
                    return;
                }
            }
            break;
        }
    }

    uint32_t ticks;
    if (id == 1 && uses_ext_raster(mode)) {
        ticks = consume_t1_hblanks(now);
    } else if (id == 0 && uses_ext_raster(mode)) {
        uint64_t dots = Raster_DotCount(now);
        ticks = (uint32_t)(dots - t0_dot_cursor);
        t0_dot_cursor = dots;
        rc[0].sync_cycle = now;
    } else if (id == 0 && t0_dot_num > 0u) {
        uint64_t sub11 = span * 11u + t0_dot_rem;
        ticks = (uint32_t)(sub11 / t0_dot_num);
        uint32_t rem11 = (uint32_t)(sub11 - (uint64_t)ticks * t0_dot_num);
        rc[0].sync_cycle = now - (rem11 / 11u);
        t0_dot_rem = rem11 % 11u;
    } else {
        ticks = (uint32_t)(span / div);
        rc[id].sync_cycle += (uint64_t)ticks * div;
    }
    advance_ticks(id, mode, ticks);
}

static void schedule_timer(int id)
{
    if (id < 0 || id > 2)
        return;

    sync_timer(id);
    if (rc[id].stopped)
        return;

    uint32_t mode = rc[id].mode;
    int irq_armed = (mode & (TMR_IRQ_TGT | TMR_IRQ_OVF)) &&
                    ((mode & TMR_IRQ_REPEAT) || !rc[id].irq_latched);
    if (!irq_armed) {
        Sched_Remove(SCHED_EVENT_TIMER0 + id);
        return;
    }

    uint32_t cur = rc[id].value & 0xFFFFu;
    uint32_t tgt = rc[id].target & 0xFFFFu;
    uint32_t div = rc[id].divider ? rc[id].divider : 1u;
    uint32_t wait_ticks;

    if ((mode & TMR_RESET_TGT) && tgt > 0u) {
        wait_ticks = (cur <= tgt) ? ((tgt + 1u) - cur) : (tgt + 2u);
    } else {
        wait_ticks = 0x10000u - cur;
        if ((mode & TMR_IRQ_TGT) && tgt > 0u && cur <= tgt) {
            uint32_t to_tgt = (tgt + 1u) - cur;
            if (to_tgt < wait_ticks)
                wait_ticks = to_tgt;
        }
    }
    if (wait_ticks == 0u)
        wait_ticks = 1u;

    uint64_t now = guest_current_cycle();
    uint64_t due;
    if (id == 1 && uses_ext_raster(mode)) {
        if ((mode & TMR_IRQ_TGT) && cur < tgt && (tgt - cur) < wait_ticks)
            wait_ticks = tgt - cur;
        due = Raster_HBlankDeadline(now, wait_ticks);
        if (due == UINT64_MAX) {
            Sched_Remove(SCHED_EVENT_TIMER1);
            return;
        }
    } else if (id == 0 && uses_ext_raster(mode)) {
        if ((mode & TMR_IRQ_TGT) && cur < tgt && (tgt - cur) < wait_ticks)
            wait_ticks = tgt - cur;
        due = Raster_DotDeadline(now, wait_ticks);
        if (due == UINT64_MAX) {
            Sched_Remove(SCHED_EVENT_TIMER0);
            return;
        }
    } else if (id == 0 && t0_dot_num > 0u) {
        due = now + ((uint64_t)wait_ticks * t0_dot_num + 10u) / 11u;
    } else {
        due = now + (uint64_t)wait_ticks * div;
    }

    Sched_Add(SCHED_EVENT_TIMER0 + id, due, tmr_callbacks[id]);
}

static void tmr_cb0(int late) { (void)late; schedule_timer(0); }
static void tmr_cb1(int late) { (void)late; schedule_timer(1); }
static void tmr_cb2(int late) { (void)late; schedule_timer(2); }

static inline uint32_t read_visible_value(int id)
{
    uint32_t v = rc[id].value;
    uint32_t tgt = rc[id].target & 0xFFFFu;
    if ((rc[id].mode & TMR_RESET_TGT) && tgt && v > tgt)
        return 0u;
    return v & 0xFFFFu;
}

static inline uint32_t read_and_clear_mode(int id)
{
    uint32_t m = rc[id].mode;
    rc[id].mode &= ~(TMR_FLAG_TGT | TMR_FLAG_OVF);
    return m;
}

int Timer1_WaitWindow(uint64_t now, uint32_t base, uint32_t limit, uint64_t *deadline)
{
    uint32_t mode = rc[1].mode;
    uint32_t div = rc[1].divider;
    uint64_t last = rc[1].sync_cycle;
    if ((mode & 0x03FFu) != 0x0107u || !rc[1].mode3_released || rc[1].stopped ||
        now < last || (now - last) >= div)
        return 0;

    uint32_t cnt = read_visible_value(1);
    uint32_t elapsed = (cnt - base) & 0xFFFFu;
    if (elapsed >= limit)
        return 0;

    uint32_t need = limit - elapsed;
    uint32_t to_ovf = 0x10000u - cnt;
    uint32_t tgt = rc[1].target & 0xFFFFu;
    if (need > to_ovf)
        need = to_ovf;
    if (tgt > cnt && need > tgt - cnt)
        need = tgt - cnt;

    *deadline = last + (uint64_t)need * div;
    return 1;
}

static int is_free_running_divided(int id, uint32_t mode)
{
    if (id == 1 && (mode & 7u) == 7u && rc[1].mode3_released)
        return 1;
    if ((mode & TMR_SYNC_EN) != 0u)
        return 0;
    if (id == 0 && (uses_ext_raster(mode) || t0_dot_num > 0u))
        return 0;
    return 1;
}

int Timer_PeekCounter(int id, uint64_t now, uint32_t *out_val, uint64_t *out_next_change)
{
    if (id < 0 || id > 2)
        return 0;

    uint32_t mode = rc[id].mode;
    if (rc[id].stopped) {
        if (mode & TMR_SYNC_EN)
            return 0;
        *out_val = read_visible_value(id);
        *out_next_change = UINT64_MAX;
        return 1;
    }

    uint32_t tgt = rc[id].target & 0xFFFFu;
    if (id == 1 && uses_ext_raster(mode)) {
        uint64_t hbc = Raster_HBlankCount(now);
        if (hbc < t1_hblank_cursor)
            return 0;
        uint32_t delta = (uint32_t)(hbc - t1_hblank_cursor);
        if (delta == 0u) {
            *out_val = read_visible_value(1);
        } else {
            uint32_t cur = rc[1].value;
            if ((mode & 0x0038u) != 0u || cur + delta > 0xFFFFu)
                return 0;
            if (!(mode & TMR_FLAG_TGT) && tgt > cur && cur + delta >= tgt)
                return 0;
            *out_val = cur + delta;
        }
        *out_next_change = Raster_HBlankDeadline(now, 1u);
        return 1;
    }

    if (is_free_running_divided(id, mode)) {
        uint32_t div = rc[id].divider;
        uint64_t last = rc[id].sync_cycle;
        if (div < 8u || now < last)
            return 0;
        uint64_t delta = (now - last) / div;
        if (delta == 0u) {
            *out_val = read_visible_value(id);
        } else {
            uint32_t cur = rc[id].value;
            if ((mode & 0x0038u) != 0u || delta > 0xFFFFu || cur + (uint32_t)delta > 0xFFFFu)
                return 0;
            if (!(mode & TMR_FLAG_TGT) && tgt > cur && cur + (uint32_t)delta >= tgt)
                return 0;
            *out_val = cur + (uint32_t)delta;
        }
        *out_next_change = last + (delta + 1u) * div;
        return 1;
    }

    return 0;
}

static uint32_t clamp_horizon_ticks(uint32_t mode, uint32_t cur, uint32_t tgt, uint32_t raw)
{
    uint32_t ovf_lim = (cur <= 0xFFFFu) ? (0xFFFFu - cur) : 0u;
    if (raw > ovf_lim)
        raw = ovf_lim;
    if (!(mode & TMR_FLAG_TGT) && tgt > cur) {
        uint32_t tgt_lim = tgt - cur - 1u;
        if (raw > tgt_lim)
            raw = tgt_lim;
    }
    return raw;
}

int Timer_PeekHorizon(int id, uint64_t now, uint64_t deadline,
                      uint32_t *out_base_val, uint32_t *out_max_ticks)
{
    if (id < 0 || id > 2 || deadline <= now)
        return 0;

    uint32_t mode = rc[id].mode;
    if (rc[id].stopped) {
        if (mode & TMR_SYNC_EN)
            return 0;
        *out_base_val = read_visible_value(id);
        *out_max_ticks = 0u;
        return 1;
    }

    uint32_t tgt = rc[id].target & 0xFFFFu;
    if (id == 1 && uses_ext_raster(mode)) {
        uint64_t hb_now = Raster_HBlankCount(now);
        if (hb_now < t1_hblank_cursor)
            return 0;
        uint32_t d_now = (uint32_t)(hb_now - t1_hblank_cursor);
        uint32_t cur = (d_now == 0u) ? read_visible_value(1) : (rc[1].value + d_now);
        if (d_now > 0u) {
            if ((mode & 0x0038u) != 0u || cur > 0xFFFFu)
                return 0;
            if (!(mode & TMR_FLAG_TGT) && tgt > rc[1].value && cur >= tgt)
                return 0;
        }
        uint32_t max_t = 0u;
        if ((mode & 0x0038u) == 0u) {
            uint64_t hb_end = Raster_HBlankCount(deadline - 1u);
            if (hb_end > hb_now)
                max_t = clamp_horizon_ticks(mode, cur, tgt, (uint32_t)(hb_end - hb_now));
        }
        *out_base_val = cur;
        *out_max_ticks = max_t;
        return 1;
    }

    if (is_free_running_divided(id, mode)) {
        uint32_t div = rc[id].divider;
        uint64_t last = rc[id].sync_cycle;
        if (div < 8u || now < last)
            return 0;
        uint64_t d_now = (now - last) / div;
        uint32_t cur;
        if (d_now == 0u) {
            cur = read_visible_value(id);
        } else {
            if ((mode & 0x0038u) != 0u || d_now > 0xFFFFu || rc[id].value + (uint32_t)d_now > 0xFFFFu)
                return 0;
            cur = rc[id].value + (uint32_t)d_now;
            if (!(mode & TMR_FLAG_TGT) && tgt > rc[id].value && cur >= tgt)
                return 0;
        }
        uint32_t max_t = 0u;
        if ((mode & 0x0038u) == 0u) {
            uint64_t d_end = (deadline - 1u - last) / div;
            if (d_end > d_now) {
                uint64_t diff = d_end - d_now;
                uint32_t raw = (diff > 0xFFFFu) ? 0xFFFFu : (uint32_t)diff;
                max_t = clamp_horizon_ticks(mode, cur, tgt, raw);
            }
        }
        *out_base_val = cur;
        *out_max_ticks = max_t;
        return 1;
    }

    return 0;
}

uint64_t Timer_TickDeadline(int id, uint64_t now, uint32_t ticks)
{
    if (id < 0 || id > 2 || ticks == 0u || rc[id].stopped)
        return UINT64_MAX;
    if (id == 1 && uses_ext_raster(rc[1].mode))
        return Raster_HBlankDeadline(now, ticks);
    uint32_t div = rc[id].divider;
    if (div < 8u || now < rc[id].sync_cycle)
        return UINT64_MAX;
    uint64_t d_now = (now - rc[id].sync_cycle) / div;
    return rc[id].sync_cycle + (d_now + ticks) * div;
}

static inline void arm_t1_fast_cache(uint64_t now, uint32_t val)
{
    uint32_t mode = rc[1].mode;
    if (rc[1].stopped) {
        if ((mode & TMR_SYNC_EN) == 0u) {
            timer1_fast_val = val;
            timer1_fast_safe_until = UINT64_MAX;
            return;
        }
    } else if (uses_ext_raster(mode)) {
        uint64_t edge = Raster_HBlankDeadline(now, 1u);
        if (edge != UINT64_MAX && edge > now + TIMER_FAST_MARGIN) {
            timer1_fast_val = val;
            timer1_fast_safe_until = edge - TIMER_FAST_MARGIN;
            return;
        }
    }
    timer1_fast_safe_until = 0;
}

static inline void arm_t2_mode_fast_cache(uint64_t now)
{
    uint32_t mode = rc[2].mode;
    if ((mode & (TMR_FLAG_TGT | TMR_FLAG_OVF)) != 0u) {
        timer2_mode_fast_safe_until = 0;
        return;
    }
    if (rc[2].stopped) {
        timer2_mode_fast_val = mode;
        timer2_mode_fast_safe_until = UINT64_MAX;
        return;
    }
    if ((mode & TMR_SYNC_EN) == 0u) {
        uint32_t val = rc[2].value & 0xFFFFu;
        uint32_t tgt = rc[2].target & 0xFFFFu;
        uint32_t ticks = 0x10000u - val;
        if (tgt > 0u) {
            if (val < tgt && (tgt - val) < ticks)
                ticks = tgt - val;
            else if ((mode & TMR_RESET_TGT) && val == tgt)
                ticks = 1u;
        }
        uint64_t edge = rc[2].sync_cycle + (uint64_t)ticks * rc[2].divider;
        if (edge > now + TIMER_FAST_MARGIN) {
            timer2_mode_fast_val = mode;
            timer2_mode_fast_safe_until = edge - TIMER_FAST_MARGIN;
            return;
        }
    }
    timer2_mode_fast_safe_until = 0;
}

uint32_t Timer1_ReadCounter(void)
{
    uint32_t mode = rc[1].mode;
    uint64_t now = guest_current_cycle();
    if (!rc[1].stopped && uses_ext_raster(mode)) {
        uint32_t ticks = consume_t1_hblanks(now);
        if (ticks)
            advance_ticks(1, mode, ticks);
    } else if ((mode & 7u) == 7u && rc[1].mode3_released && !rc[1].stopped) {
        uint32_t div = rc[1].divider;
        uint64_t span = now - rc[1].sync_cycle;
        uint32_t ticks = (span <= UINT32_MAX) ? ((uint32_t)span / div) : (uint32_t)(span / div);
        rc[1].sync_cycle += (uint64_t)ticks * div;
        if (ticks)
            advance_ticks(1, mode, ticks);
    } else {
        sync_timer(1);
    }
    uint32_t val = read_visible_value(1);
    arm_t1_fast_cache(now, val);
    return val;
}

uint32_t Timer2_ReadHalf(uint32_t addr)
{
    uint64_t now = guest_current_cycle();
    if (rc[2].stopped) {
        rc[2].sync_cycle = now;
    } else {
        unsigned shift = (rc[2].divider == 8u) ? 3u : 0u;
        uint32_t ticks = (uint32_t)((now - rc[2].sync_cycle) >> shift);
        rc[2].sync_cycle += (uint64_t)ticks << shift;
        advance_ticks(2, rc[2].mode, ticks);
    }
    if (addr & 4u) {
        uint32_t m = read_and_clear_mode(2);
        arm_t2_mode_fast_cache(now);
        return m;
    }
    return read_visible_value(2);
}

uint32_t Timers_Read(uint32_t addr)
{
    uint32_t off = (addr & 0x1FFFFFFFu) - 0x1F801100u;
    int id = (int)(off >> 4);
    int reg = (int)((off & 0xFu) >> 2);
    if (id < 0 || id > 2)
        return 0u;

    switch (reg) {
    case 0: {
        sync_timer(id);
        uint32_t val = read_visible_value(id);
        if (id == 1)
            arm_t1_fast_cache(guest_current_cycle(), val);
        return val;
    }
    case 1: {
        sync_timer(id);
        uint32_t m = read_and_clear_mode(id);
        if (id == 2)
            arm_t2_mode_fast_cache(guest_current_cycle());
        return m;
    }
    case 2:
        return rc[id].target;
    }
    return 0u;
}

void Timers_Write(uint32_t addr, uint32_t data)
{
    uint32_t off = (addr & 0x1FFFFFFFu) - 0x1F801100u;
    int id = (int)(off >> 4);
    int reg = (int)((off & 0xFu) >> 2);
    if (id < 0 || id > 2)
        return;

    uint64_t now = guest_current_cycle();
    switch (reg) {
    case 0:
        rc[id].value = data;
        rc[id].sync_cycle = now;
        if (id == 0 && uses_ext_raster(rc[0].mode))
            t0_dot_cursor = Raster_DotCount(now);
        if (id == 1 && uses_ext_raster(rc[1].mode))
            t1_hblank_cursor = Raster_HBlankCount(now);
        break;
    case 1:
        rc[id].value = 0u;
        rc[id].mode = data & ~(TMR_FLAG_TGT | TMR_FLAG_OVF);
        rc[id].sync_cycle = now;
        rc[id].mode_cycle = now;
        rc[id].irq_latched = 0u;
        rc[id].mode3_released = 0u;
        refresh_stopped(id);
        refresh_divider(id);
        if (id == 0 && uses_ext_raster(rc[0].mode))
            t0_dot_cursor = Raster_DotCount(now);
        if (id == 1 && uses_ext_raster(rc[1].mode))
            t1_hblank_cursor = Raster_HBlankCount(now);
        break;
    case 2:
        rc[id].target = data;
        break;
    }
    schedule_timer(id);
}

void Timer_RefreshDividerCache(void)
{
    if (!(rc[0].mode & 0x100u))
        return;
    sync_timer(0);
    refresh_divider(0);
    schedule_timer(0);
}

void Timer_SetHorizontalRange(unsigned start, unsigned end)
{
    Raster_SetHorizontalRange(guest_current_cycle(), start, end);
    timer1_fast_safe_until = 0;
    if (uses_ext_raster(rc[1].mode))
        schedule_timer(1);
}

void Timer_ScheduleAll(void)
{
    for (int id = 0; id < 3; ++id)
        schedule_timer(id);
}
