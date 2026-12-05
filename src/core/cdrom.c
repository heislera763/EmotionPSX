/* PS1 CD-ROM controller (0x1F801800..0x1F801803) with phase-locked XA/CD-DA */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "cd-xa.h"
#include "config.h"
#include "emotion.h"
#include "iso_image.h"
#include "runner-hooks.h"
#include "scheduler.h"
#include "spu.h"
#ifdef EE_GAME_RUNNER
#include "launch-config.h"
#endif

enum {
    CD_PARAM_CAP       = 16u,
    CD_RESP_CAP        = 16u,
    CD_RAW_DATA_BYTES  = 2340u,
    CD_DISC_MAX_LBA    = 335250u,
    CD_PREGAP_LBA      = 150u,
    CD_DELAY_ACK       = 4000u,
    CD_DELAY_IRQ_PROP  = 800u,
    CD_DELAY_SEEK_READ = 10000000u,
    CD_DELAY_INIT      = 3800000u,
    CD_DELAY_PAUSE     = 8000000u,
    CD_DELAY_STOP      = 6000000u,
    CD_DELAY_MOTORON   = 73000000u,
    CD_DELAY_GETID     = 800000u,
    CD_DELAY_SEEK      = 1000000u,
    CD_DELAY_READTOC   = 16000000u,
    CD_DELAY_SHELL     = 2000000u,
};

unsigned cdda_frames_mixed, cdda_frames_short;

#ifdef GAME_CD_TRACE_BASE
static uint32_t trace_staged_lba, trace_fifo_lba;
uint32_t cdrom_trace_irq, cdrom_trace_ack, cdrom_trace_request, cdrom_trace_empty_dma;
void CDROM_TraceDMA(uint32_t lba, unsigned position, unsigned length,
                    const uint8_t *data, unsigned bytes);
#endif

static struct {
    uint8_t  index;
    uint8_t  param[CD_PARAM_CAP];
    uint8_t  param_len;
    uint8_t  resp[CD_RESP_CAP];
    uint8_t  resp_len;
    uint8_t  resp_pos;

    uint8_t  sector_buf[CD_RAW_DATA_BYTES];
    uint32_t sector_len, sector_gen, fifo_gen;

    uint8_t  data_fifo[CD_RAW_DATA_BYTES];
    uint32_t data_pos, data_len;

    uint8_t  irq_mask, irq_flag, irq_line;
    uint8_t  stat, lid_latched;

    uint8_t  pend_resp[CD_RESP_CAP];
    uint8_t  pend_len, pend_int, has_pend;
    uint64_t pend_deadline;

    uint8_t  def_resp[CD_RESP_CAP];
    uint8_t  def_len, def_int, has_def;

    uint8_t  last_cmd, queued_cmd, has_queued_cmd, busy;
    uint32_t setloc_lba, cur_lba, last_play_lba;
    uint8_t  has_header, seek_err, seek_pending, loc_changed;
    uint8_t  reading, playing, play_track, audio_is_cdda, cdda_streaming;
    uint8_t  mode, disc_present;
    uint8_t  filter_file, filter_ch, xa_file, xa_ch, xa_selected;
    uint8_t  audio_mute, xa_mute, vol[4], next_vol[4];
} cd;

static uint32_t cmd_counter;

#ifdef GAME_CD_TRACE_BASE
static uint32_t trace_staged_mask(void)
{
    uint32_t idx = trace_staged_lba - GAME_CD_TRACE_BASE;
    return (cd.sector_len && idx < 32u) ? (1u << idx) : 0u;
}
#endif

#if GAME_USB_TRACE
#include "usb-trace.h"

void CDROM_TraceField(unsigned field)
{
    static unsigned prev_faults;
    unsigned drive = sched_active[SCHED_EVENT_CDROM];
    unsigned deferred = sched_active[SCHED_EVENT_CDROM_DEFERRED];
    unsigned faults = 0u;
    if (cd.data_pos > cd.data_len || cd.data_len > CD_RAW_DATA_BYTES ||
        cd.sector_len > CD_RAW_DATA_BYTES)
        faults |= 1u;
    if (cd.resp_pos > cd.resp_len || cd.resp_len > CD_RESP_CAP ||
        cd.pend_len > CD_RESP_CAP || cd.def_len > CD_RESP_CAP ||
        cd.param_len > CD_PARAM_CAP)
        faults |= 2u;
    if (cd.has_def && !deferred)
        faults |= 4u;
    if ((cd.reading || cd.playing) && !drive)
        faults |= 8u;
    if (faults == prev_faults && (field % 60u) != 0u)
        return;
    prev_faults = faults;

    uint32_t state = cd.reading | (cd.playing << 1) | (cd.has_def << 2) |
                     (cd.has_pend << 3) | (cd.has_queued_cmd << 4) |
                     (drive << 5) | (deferred << 6) | (cd.seek_pending << 7) |
                     ((unsigned)sched_active[SCHED_EVENT_CDROM_PENDING] << 8) |
                     ((unsigned)sched_active[SCHED_EVENT_CDROM_IRQ] << 9);
    uint32_t words[10] = {
        faults, cpu.pc, cd.cur_lba, state,
        cd.last_cmd | ((uint32_t)cd.mode << 8) | ((uint32_t)cd.stat << 16),
        cd.irq_flag | ((uint32_t)cd.irq_mask << 8),
        cd.data_pos, cd.data_len, cd.sector_len,
        cd.param_len | ((uint32_t)cd.resp_pos << 8) | ((uint32_t)cd.resp_len << 16),
    };
    usb_trace_state(field, TRACE_CD, words);
}
#endif

static inline uint8_t to_bcd(unsigned v) { return (uint8_t)(((v / 10u) << 4) | (v % 10u)); }
static inline unsigned from_bcd(uint8_t v)
{
    unsigned hi = v >> 4, lo = v & 0x0Fu;
    return (hi > 9u || lo > 9u) ? 0u : hi * 10u + lo;
}

static inline uint32_t msf_to_lba(uint8_t m, uint8_t s, uint8_t f)
{
    return (from_bcd(m) * 60u + from_bcd(s)) * 75u + from_bcd(f);
}

static inline void lba_to_bcd(uint32_t lba, uint8_t *m, uint8_t *s, uint8_t *f)
{
    *f = to_bcd(lba % 75u); lba /= 75u;
    *s = to_bcd(lba % 60u); lba /= 60u;
    *m = to_bcd(lba);
}

static inline uint32_t sector_period(void)
{
    return (cd.mode & 0x80u) ? CDROM_READ_CYCLES_2X : CDROM_READ_CYCLES_1X;
}

static inline uint64_t event_deadline(int ticks_late)
{
    return (ticks_late > 0 && (uint64_t)ticks_late < global_cycles)
               ? (global_cycles - (uint64_t)ticks_late)
               : global_cycles;
}

static inline uint64_t next_sector_cycle(uint64_t base, uint32_t period)
{
    uint64_t next = base + period;
    return next > global_cycles ? next : global_cycles + 1u;
}

static inline void set_stat(uint8_t s)
{
    cd.stat = s;
    if (!cd.disc_present || cd.lid_latched)
        cd.stat |= 0x10u;
}

static inline int can_notify(void)
{
    return !cd.irq_flag && !cd.has_pend && !cd.has_def;
}

static inline void reset_xa_stream(void)
{
    XA_Reset();
    cd.xa_selected = 0;
    cd.audio_is_cdda = 0;
    cd.cdda_streaming = 0;
}

static struct ISOPosition disc_position(uint32_t abs_lba)
{
    struct ISOPosition pos = { .track = 1 };
    if (abs_lba < CD_PREGAP_LBA)
        return pos;
    if (ISO_GetPosition(abs_lba - CD_PREGAP_LBA, &pos)) {
        pos.track = 0xAAu;
        pos.index = 1u;
        pos.track_start = ISO_GetSectorCount();
    }
    return pos;
}

static void cd_read_cb(int ticks_late);
static void cd_play_cb(int ticks_late);
static void cd_pend_cb(int ticks_late);
static void cd_def_cb(int ticks_late);
static void cd_irq_cb(int ticks_late);

static void refresh_irq_line(void)
{
    unsigned asserted = !sched_active[SCHED_EVENT_CDROM_IRQ] &&
                        ((cd.irq_flag & cd.irq_mask) != 0u);
    if (asserted && !cd.irq_line) {
#ifdef GAME_CD_TRACE_BASE
        if (cd.irq_flag == 1u)
            cdrom_trace_irq |= trace_staged_mask();
#endif
        SignalInterrupt(2u);
    }
    cd.irq_line = (uint8_t)asserted;
}

static void schedule_irq_prop(void)
{
    cd.irq_line = 0;
    Sched_Add(SCHED_EVENT_CDROM_IRQ, global_cycles + CD_DELAY_IRQ_PROP, cd_irq_cb);
}

static void cd_irq_cb(int ticks_late)
{
    (void)ticks_late;
    refresh_irq_line();
}

static void queue_resp_after(const uint8_t *data, unsigned len, uint8_t irq, uint32_t delay)
{
    if (len > CD_RESP_CAP)
        len = CD_RESP_CAP;
    memcpy(cd.def_resp, data, len);
    cd.def_len = (uint8_t)len;
    cd.def_int = irq;
    cd.has_def = 1;
    cd.busy = 1;
    Sched_Add(SCHED_EVENT_CDROM_DEFERRED, global_cycles + delay, cd_def_cb);
}

static void queue_resp(const uint8_t *data, unsigned len, uint8_t irq)
{
    queue_resp_after(data, len, irq, CD_DELAY_ACK);
}

static void queue_pending(const uint8_t *data, unsigned len, uint8_t irq, uint32_t delay)
{
    if (len > CD_RESP_CAP)
        len = CD_RESP_CAP;
    memcpy(cd.pend_resp, data, len);
    cd.pend_len = (uint8_t)len;
    cd.pend_int = irq;
    cd.has_pend = 1;
    cd.pend_deadline = global_cycles + delay;
}

static void cd_def_cb(int ticks_late)
{
    (void)ticks_late;
    if (!cd.has_def)
        return;
    memcpy(cd.resp, cd.def_resp, cd.def_len);
    cd.resp_len = cd.def_len;
    cd.resp_pos = 0;
    cd.irq_flag = cd.def_int;
    cd.has_def = 0;
    cd.busy = cd.has_queued_cmd;
    schedule_irq_prop();
}

static void cd_pend_cb(int ticks_late)
{
    (void)ticks_late;
    if (!cd.has_pend || cd.irq_flag != 0u)
        return;
    memcpy(cd.resp, cd.pend_resp, cd.pend_len);
    cd.resp_len = cd.pend_len;
    cd.resp_pos = 0;
    cd.irq_flag = cd.pend_int;
    cd.has_pend = 0;
    schedule_irq_prop();
}

static void stop_cdda(void)
{
    if (cd.audio_is_cdda) {
        if (psx_config.audio_enabled)
            SPU_CatchUp();
        reset_xa_stream();
    }
    if (cd.playing)
        Sched_Remove(SCHED_EVENT_CDROM);
    cd.playing = 0;
}

static void deliver_xa_sector(const uint8_t *raw, uint64_t cycle)
{
    if (!psx_config.audio_enabled || !(cd.mode & 0x40u) || memcmp(raw + 4, raw + 8, 4) != 0)
        return;
    uint8_t file = raw[4], ch = raw[5];
    if (cd.mode & 0x08u) {
        if (file != cd.filter_file || ch != cd.filter_ch)
            return;
    } else if (cd.xa_selected && (file != cd.xa_file || ch != cd.xa_ch)) {
        return;
    }
    cd.xa_selected = !(raw[6] & 0x80u);
    cd.xa_file = file;
    cd.xa_ch = ch;
    SPU_CatchUpTo(cycle);
    XA_QueueSector(raw + 12, raw[7]);
}

void CDROM_MixXA(int32_t *left, int32_t *right, unsigned frames,
                 int left_gain, int right_gain)
{
    if (cd.audio_mute || (cd.xa_mute && !cd.audio_is_cdda))
        left_gain = right_gain = 0;
    unsigned used = XA_Mix(left, right, frames, left_gain, right_gain, cd.vol);
    if (cd.audio_is_cdda) {
        cdda_frames_mixed += used;
        if (cd.playing && cd.cdda_streaming)
            cdda_frames_short += frames - used;
    }
}

void CDROM_Init(void)
{
    memset(&cd, 0, sizeof cd);
    cd.vol[XA_LL] = cd.vol[XA_RR] = 0x80u;
    memcpy(cd.next_vol, cd.vol, sizeof cd.vol);
    reset_xa_stream();
    cd.stat = 0x10u;
}

void CDROM_SetInterruptMask(uint8_t mask)
{
    cd.irq_mask = mask & 0x1Fu;
    refresh_irq_line();
}

void CDROM_InsertDisc(void)
{
    cd.disc_present = 1;
    cd.cur_lba = CD_PREGAP_LBA;
    set_stat(0x02u);
}

static void shell_stage3(int ticks_late)
{
    (void)ticks_late;
    cd.disc_present = 1;
    set_stat(0x00u);
}

static void shell_stage2(int ticks_late)
{
    (void)ticks_late;
    cd.stat = 0x10u;
    Sched_Add(SCHED_EVENT_CDROM_PENDING, global_cycles + CD_DELAY_SHELL, shell_stage3);
}

void CDROM_EjectDisc(void)
{
    if (cd.playing && psx_config.audio_enabled)
        SPU_CatchUp();
    cd.disc_present = 0;
    cd.reading = cd.playing = cd.loc_changed = 0;
    cd.sector_len = cd.data_pos = cd.data_len = 0;
    cd.has_header = cd.seek_pending = 0;
    reset_xa_stream();
    cd.has_pend = cd.has_def = cd.busy = cd.has_queued_cmd = 0;
    Sched_Remove(SCHED_EVENT_CDROM);
    Sched_Remove(SCHED_EVENT_CDROM_PENDING);
    Sched_Remove(SCHED_EVENT_CDROM_DEFERRED);
    cd.lid_latched = 1;
    set_stat(0x01u);

    cd.resp[0] = cd.stat;
    cd.resp[1] = 0x08u;
    cd.resp_len = 2;
    cd.resp_pos = 0;
    cd.irq_flag = 5;
    schedule_irq_prop();
}

void CDROM_CloseShell(void)
{
    cd.stat = 0x12u;
    Sched_Add(SCHED_EVENT_CDROM_PENDING, global_cycles + CD_DELAY_SHELL, shell_stage2);
}

uint32_t CDROM_ReadDataFIFO(uint8_t *dst, uint32_t count)
{
    uint32_t req = count;
    uint32_t avail = cd.data_len - cd.data_pos;
    if (count > avail)
        count = avail;
#ifdef GAME_CD_TRACE_BASE
    if (!count)
        cdrom_trace_empty_dma |= trace_staged_mask();
#endif
    if (count > 0u) {
        memcpy(dst, cd.data_fifo + cd.data_pos, count);
#ifdef GAME_CD_TRACE_BASE
        CDROM_TraceDMA(trace_fifo_lba, cd.data_pos, cd.data_len, dst, count);
#endif
        cd.data_pos += count;
    }
    runner_on_cdrom_fifo(count, req);
    return count;
}

static void report_cdda_sector(const struct ISOPosition *pos, unsigned peak)
{
    uint8_t r[8] = { cd.stat, to_bcd(pos->track), to_bcd(pos->index) };
    unsigned frame = cd.cur_lba % 75u;
    if ((frame / 10u) & 1u) {
        uint32_t start = pos->track_start + CD_PREGAP_LBA;
        uint32_t rel = cd.cur_lba >= start ? cd.cur_lba - start : start - cd.cur_lba;
        lba_to_bcd(rel, &r[3], &r[4], &r[5]);
        r[4] |= 0x80u;
    } else {
        lba_to_bcd(cd.cur_lba, &r[3], &r[4], &r[5]);
    }
    r[6] = (uint8_t)peak;
    r[7] = (uint8_t)((peak >> 8) | ((cd.cur_lba & 1u) << 7));
    queue_resp(r, 8u, 1u);
}

static void cd_play_cb(int ticks_late)
{
    if (!cd.playing)
        return;

    uint64_t cycle = event_deadline(ticks_late);
    struct ISOPosition pos = disc_position(cd.cur_lba);
    int leadout = (pos.track == 0xAAu);
    if (leadout || ((cd.mode & 2u) && pos.track != cd.play_track)) {
        if (!can_notify()) {
            Sched_Add(SCHED_EVENT_CDROM, global_cycles + CDROM_READ_CYCLES_1X / 2u, cd_play_cb);
            return;
        }
        if (psx_config.audio_enabled)
            SPU_CatchUpTo(cycle);
        uint8_t end_st = leadout ? (uint8_t)(cd.stat & ~0x80u) : cd.stat;
        cd.playing = 0;
        if (!leadout)
            cd.cur_lba = cd.last_play_lba;
        set_stat(leadout ? 0x00u : 0x02u);
        queue_resp(&end_st, 1u, 4u);
        return;
    }

    int report = pos.audio && (cd.mode & 4u) && ((cd.cur_lba % 75u) % 10u == 0u) && can_notify();
    int16_t pcm[CDDA_SECTOR_FRAMES * 2] __attribute__((aligned(64)));
    unsigned peak = 0u;
    if (psx_config.audio_enabled || report) {
        if (pos.audio && ISO_ReadAudio(cd.cur_lba - CD_PREGAP_LBA, pcm)) {
            if (!can_notify()) {
                Sched_Add(SCHED_EVENT_CDROM, global_cycles + CDROM_READ_CYCLES_1X / 2u, cd_play_cb);
                return;
            }
            stop_cdda();
            set_stat(0x03u);
            uint8_t err[2] = { cd.stat, 0x80u };
            queue_resp(err, 2u, 5u);
            return;
        }
        if (report) {
            for (unsigned i = cd.cur_lba & 1u; i < CDDA_SECTOR_FRAMES * 2u; i += 2u) {
                int s = pcm[i];
                unsigned mag = (unsigned)(s < 0 ? -s : s);
                if (mag > peak)
                    peak = mag;
            }
            if (peak > 0x7FFFu)
                peak = 0x7FFFu;
        }
        if (psx_config.audio_enabled) {
            SPU_CatchUpTo(cycle);
            cd.cdda_streaming = pos.audio ? 1u : 0u;
            if (pos.audio)
                CDDA_QueueSamples(pcm, CDDA_SECTOR_FRAMES);
        }
    }
    if (report)
        report_cdda_sector(&pos, peak);
    cd.last_play_lba = cd.cur_lba++;
    Sched_Add(SCHED_EVENT_CDROM, next_sector_cycle(cycle, CDROM_READ_CYCLES_1X), cd_play_cb);
}

static void cd_read_cb(int ticks_late)
{
    if (!cd.reading)
        return;

    uint64_t cycle = event_deadline(ticks_late);
    if (cd.seek_pending) {
        cd.seek_pending = 0;
        set_stat(0x22u);
        Sched_Add(SCHED_EVENT_CDROM, global_cycles + sector_period(), cd_read_cb);
        return;
    }

    unsigned bytes = (cd.mode & 0x20u) ? CD_RAW_DATA_BYTES : ISO_SECTOR_SIZE;
    int is_data = 1;
    uint8_t raw[CD_RAW_DATA_BYTES];
    int raw_ok = 0;

    if (ISO_IsLoaded()) {
        uint32_t file_lba = (cd.cur_lba >= CD_PREGAP_LBA) ? (cd.cur_lba - CD_PREGAP_LBA) : 0u;
        uint32_t total = ISO_GetSectorCount();

        if (file_lba < total && (cd.mode & 0x48u)) {
            if (ISO_ReadRawData(file_lba, raw) == 0) {
                raw_ok = 1;
                is_data = !(raw[3] == 2u && (raw[6] & 0x44u) == 0x44u);
            }
        }

        if (is_data && !can_notify()) {
            Sched_Add(SCHED_EVENT_CDROM, global_cycles + sector_period() / 2u, cd_read_cb);
            return;
        }

        if (file_lba >= total) {
            cd.reading = cd.loc_changed = 0;
            set_stat(0x02u);
            uint8_t r = cd.stat;
            queue_resp(&r, 1u, 4u);
            return;
        }

        int rc = 0;
        if (!is_data) {
            deliver_xa_sector(raw, cycle);
        } else if (raw_ok) {
            unsigned off = (bytes == CD_RAW_DATA_BYTES) ? 0u : (raw[3] == 2u ? 12u : 4u);
            memcpy(cd.sector_buf, raw + off, bytes);
        } else if (cd.mode & 0x48u) {
            rc = (bytes == ISO_SECTOR_SIZE) ? ISO_ReadSector(file_lba, cd.sector_buf) : -1;
        } else {
            rc = (bytes == CD_RAW_DATA_BYTES) ? ISO_ReadRawData(file_lba, cd.sector_buf)
                                              : ISO_ReadSector(file_lba, cd.sector_buf);
        }
        if (rc < 0)
            memset(cd.sector_buf, 0, bytes);
    } else {
        if (!can_notify()) {
            Sched_Add(SCHED_EVENT_CDROM, global_cycles + sector_period() / 2u, cd_read_cb);
            return;
        }
        memset(cd.sector_buf, 0, bytes);
    }

    if (is_data) {
        cd.sector_len = bytes;
#ifdef GAME_CD_TRACE_BASE
        trace_staged_lba = cd.cur_lba >= CD_PREGAP_LBA ? cd.cur_lba - CD_PREGAP_LBA : 0u;
#endif
        ++cd.sector_gen;
        uint8_t r = cd.stat;
        queue_resp(&r, 1u, 1u);
    }

    ++cd.cur_lba;
    cd.loc_changed = 0;
    Sched_Add(SCHED_EVENT_CDROM, next_sector_cycle(cycle, sector_period()), cd_read_cb);
}

void CDROM_ScheduleEvent(void)
{
    if (cd.reading)
        Sched_Add(SCHED_EVENT_CDROM, global_cycles + sector_period(), cd_read_cb);
}

static void execute_cmd(uint8_t cmd)
{
    uint8_t r[16];
    cd.last_cmd = cmd;
    if (++cmd_counter % 500u == 0u)
        printf("[CDROM] %" PRIu32 " commands processed\n", cmd_counter);

    if (!cd.disc_present &&
        (cmd == 0x03u || cmd == 0x06u || cmd == 0x13u || cmd == 0x14u || cmd == 0x1Bu)) {
        r[0] = cd.stat | 0x01u;
        r[1] = 0x08u;
        cd.param_len = 0;
        queue_resp(r, 2u, 5u);
        return;
    }

    switch (cmd) {
    case 0x01u: /* GetStat / Nop */
        r[0] = cd.stat;
        if (cd.disc_present) {
            cd.lid_latched = 0;
            cd.stat &= ~0x10u;
        }
        queue_resp(r, 1u, 3u);
        break;

    case 0x02u: { /* Setloc */
        uint8_t m = cd.param_len > 0 ? cd.param[0] : 0u;
        uint8_t s = cd.param_len > 1 ? cd.param[1] : 0u;
        uint8_t f = cd.param_len > 2 ? cd.param[2] : 0u;
        cd.setloc_lba = msf_to_lba(m, s, f);
        cd.loc_changed = 1;
        r[0] = cd.stat;
        queue_resp(r, 1u, 3u);
        break;
    }

    case 0x03u: { /* Play */
        uint8_t p = cd.param_len ? cd.param[0] : 0u;
        uint32_t start = cd.loc_changed ? cd.setloc_lba : cd.cur_lba;
        if (p) {
            unsigned trk = from_bcd(p);
            uint32_t lba = 0;
            if (!trk || (ISO_GetTrackStart(trk, &lba) &&
                         ISO_GetTrackStart(disc_position(start).track, &lba))) {
                r[0] = cd.stat | 0x01u;
                r[1] = 0x10u;
                queue_resp(r, 2u, 5u);
                break;
            }
            start = CD_PREGAP_LBA + lba;
        }
        if (psx_config.audio_enabled)
            SPU_CatchUp();
        reset_xa_stream();
        cd.audio_is_cdda = 1;
        cd.reading = cd.seek_pending = cd.loc_changed = 0;
        cd.seek_err = cd.has_header = 0;
        cd.sector_len = cd.data_pos = cd.data_len = 0;
        cd.cur_lba = cd.last_play_lba = start;
        cd.play_track = (uint8_t)disc_position(start).track;
        r[0] = cd.stat;
        cd.playing = 1;
        set_stat(0x82u);
        queue_resp(r, 1u, 3u);
        Sched_Add(SCHED_EVENT_CDROM, global_cycles + CDROM_READ_CYCLES_1X, cd_play_cb);
        break;
    }

    case 0x06u: /* ReadN */
    case 0x1Bu: /* ReadS */
        stop_cdda();
        cd.cur_lba = cd.setloc_lba;
        if (cd.loc_changed)
            reset_xa_stream();
        cd.reading = 1;
        cd.has_header = 1;
        cd.seek_err = 0;
        set_stat(0x42u);
        cd.seek_pending = 1;
        r[0] = cd.stat;
        queue_resp(r, 1u, 3u);
        Sched_Add(SCHED_EVENT_CDROM, global_cycles + CD_DELAY_SEEK_READ, cd_read_cb);
        break;

    case 0x07u: /* MotorOn */
        if (!cd.disc_present || (cd.stat & 0x02u)) {
            r[0] = cd.stat | 0x01u;
            r[1] = cd.disc_present ? 0x20u : 0x80u;
            queue_resp_after(r, 2u, 5u, cd.disc_present ? 38000u : 24000u);
            break;
        }
        r[0] = cd.stat;
        queue_resp_after(r, 1u, 3u, 62000u);
        set_stat(0x02u);
        r[0] = cd.stat;
        queue_pending(r, 1u, 2u, CD_DELAY_MOTORON);
        break;

    case 0x08u: /* Stop */
        stop_cdda();
        reset_xa_stream();
        cd.reading = 0;
        set_stat(0x00u);
        r[0] = cd.stat;
        queue_resp(r, 1u, 3u);
        queue_pending(r, 1u, 2u, CD_DELAY_STOP);
        break;

    case 0x09u: { /* Pause */
        int idle = cd.disc_present && cd.stat == 0x02u && !cd.reading &&
                   !cd.playing && !cd.seek_pending && !cd.has_pend;
        uint32_t ack = idle ? 33000u : CD_DELAY_ACK;
        uint32_t done = idle ? ack + 7800u : CD_DELAY_PAUSE;
        r[0] = cd.stat;
        stop_cdda();
        cd.reading = 0;
        set_stat(0x02u);
        queue_resp_after(r, 1u, 3u, ack);
        r[0] = cd.stat;
        queue_pending(r, 1u, 2u, done);
        break;
    }

    case 0x0Au: { /* Init */
        stop_cdda();
        reset_xa_stream();
        cd.audio_mute = 0;
        uint8_t had_hdr = cd.has_header;
        cd.reading = cd.seek_err = 0;
        cd.sector_len = cd.data_pos = cd.data_len = 0;
        set_stat(0x02u);
        if (had_hdr) {
            cd.cur_lba = CD_PREGAP_LBA;
            cd.has_header = 1;
        }
        r[0] = cd.stat;
        queue_resp(r, 1u, 3u);
        queue_pending(r, 1u, 2u, CD_DELAY_INIT);
        break;
    }

    case 0x0Bu: /* Mute */
        if (psx_config.audio_enabled) SPU_CatchUp();
        cd.audio_mute = 1;
        r[0] = cd.stat;
        queue_resp(r, 1u, 3u);
        break;

    case 0x0Cu: /* Demute */
        if (psx_config.audio_enabled) SPU_CatchUp();
        cd.audio_mute = 0;
        r[0] = cd.stat;
        queue_resp(r, 1u, 3u);
        break;

    case 0x0Du: { /* SetFilter */
        uint8_t file = cd.param_len > 0 ? cd.param[0] : 0u;
        uint8_t ch   = cd.param_len > 1 ? cd.param[1] : 0u;
        if (!cd.playing && (file != cd.filter_file || ch != cd.filter_ch))
            reset_xa_stream();
        cd.filter_file = file;
        cd.filter_ch = ch;
        r[0] = cd.stat;
        queue_resp(r, 1u, 3u);
        break;
    }

    case 0x0Eu: /* SetMode */
        cd.mode = cd.param_len > 0 ? cd.param[0] : 0u;
        r[0] = cd.stat;
        queue_resp(r, 1u, 3u);
        break;

    case 0x0Fu: /* GetParam */
        r[0] = cd.stat; r[1] = cd.mode; r[2] = 0u;
        r[3] = cd.filter_file; r[4] = cd.filter_ch;
        queue_resp(r, 5u, 3u);
        break;

    case 0x10u: /* GetlocL */
        if (!cd.has_header || cd.seek_err) {
            r[0] = cd.stat; r[1] = 0x80u;
            queue_resp(r, 2u, 5u);
        } else {
            lba_to_bcd(cd.cur_lba, &r[0], &r[1], &r[2]);
            r[3] = 0x02u; r[4] = r[5] = r[6] = r[7] = 0u;
            queue_resp(r, 8u, 3u);
        }
        break;

    case 0x11u: /* GetlocP */
        if (cd.seek_err) {
            r[0] = cd.stat; r[1] = 0x80u;
            queue_resp(r, 2u, 5u);
        } else {
            uint32_t lba = cd.playing ? cd.last_play_lba : cd.cur_lba;
            struct ISOPosition pos = disc_position(lba);
            uint32_t start = CD_PREGAP_LBA + pos.track_start;
            r[0] = pos.track == 0xAAu ? 0xAAu : to_bcd(pos.track);
            r[1] = to_bcd(pos.index);
            lba_to_bcd(lba >= start ? lba - start : start - lba, &r[2], &r[3], &r[4]);
            lba_to_bcd(lba, &r[5], &r[6], &r[7]);
            queue_resp(r, 8u, 3u);
        }
        break;

    case 0x13u: /* GetTN */
        r[0] = cd.stat;
        r[1] = 0x01u;
        r[2] = to_bcd(ISO_GetTrackCount());
        queue_resp(r, 3u, 3u);
        break;

    case 0x14u: { /* GetTD */
        uint8_t trk_bcd = cd.param_len ? cd.param[0] : 0u;
        uint32_t lba = ISO_GetSectorCount();
        unsigned trk = from_bcd(trk_bcd);
        if (!trk_bcd || (trk && ISO_GetTrackStart(trk, &lba) == 0)) {
            uint8_t dummy_f;
            r[0] = cd.stat;
            lba_to_bcd(lba + CD_PREGAP_LBA, &r[1], &r[2], &dummy_f);
            queue_resp(r, 3u, 3u);
        } else {
            r[0] = cd.stat | 0x01u;
            r[1] = 0x10u;
            queue_resp(r, 2u, 5u);
        }
        break;
    }

    case 0x15u: /* SeekL */
    case 0x16u: /* SeekP */
        stop_cdda();
        cd.reading = cd.seek_pending = 0;
        if (cd.setloc_lba >= CD_DISC_MAX_LBA) {
            cd.seek_err = 1;
            set_stat(0x04u);
            r[0] = cd.stat;
            queue_resp(r, 1u, 3u);
            r[1] = 0x04u;
            queue_pending(r, 2u, 5u, CD_DELAY_SEEK);
        } else {
            cd.cur_lba = cd.setloc_lba;
            cd.has_header = 1;
            cd.seek_err = 0;
            set_stat(0x02u);
            r[0] = cd.stat;
            queue_resp(r, 1u, 3u);
            queue_pending(r, 1u, 2u, CD_DELAY_SEEK);
        }
        break;

    case 0x19u: { /* Test */
        uint8_t sub = cd.param_len ? cd.param[0] : 0u;
        if (sub == 0x20u) {
            r[0] = 0x94u; r[1] = 0x09u; r[2] = 0x19u; r[3] = 0xC0u;
            queue_resp(r, 4u, 3u);
        } else if (sub == 0x04u || sub == 0x05u) {
            r[0] = 0u; r[1] = 0u;
            queue_resp(r, 2u, 3u);
        } else {
            r[0] = cd.stat;
            queue_resp(r, 1u, 3u);
        }
        break;
    }

    case 0x1Au: /* GetID */
        if (cd.disc_present) {
            r[0] = cd.stat;
            queue_resp(r, 1u, 3u);
            r[1] = 0x00u; r[2] = 0x20u; r[3] = 0x00u;
            r[4] = 'S';   r[5] = 'C';   r[6] = 'E';   r[7] = 'A';
            queue_pending(r, 8u, 2u, CD_DELAY_GETID);
        } else {
            r[0] = cd.stat; r[1] = 0x00u;
            queue_resp(r, 2u, 3u);
            memset(r, 0, 8u);
            r[0] = 0x08u; r[1] = 0x40u;
            queue_pending(r, 8u, 5u, CD_DELAY_GETID);
        }
        break;

    case 0x1Eu: /* ReadTOC */
        r[0] = cd.stat;
        queue_resp(r, 1u, 3u);
        queue_pending(r, 1u, 2u, CD_DELAY_READTOC);
        break;

    default:
        r[0] = cd.stat | 0x01u;
        r[1] = 0x40u;
        queue_resp(r, 2u, 5u);
        break;
    }

    cd.param_len = 0;
}

uint32_t CDROM_Read(uint32_t addr)
{
    switch (addr & 3u) {
    case 0: {
        uint8_t st = cd.index & 3u;
        if (cd.param_len == 0u)         st |= 0x08u;
        if (cd.param_len < CD_PARAM_CAP) st |= 0x10u;
        if (cd.resp_pos < cd.resp_len)  st |= 0x20u;
        if (cd.data_pos < cd.data_len)  st |= 0x40u;
        if (cd.busy)                    st |= 0x80u;
        return st;
    }
    case 1:
        return (cd.resp_pos < cd.resp_len) ? cd.resp[cd.resp_pos++] : 0u;
    case 2:
        return (cd.data_pos < cd.data_len) ? cd.data_fifo[cd.data_pos++] : 0u;
    case 3:
        return (cd.index & 1u) ? (uint32_t)(cd.irq_flag | 0xE0u) : cd.irq_mask;
    }
    return 0u;
}

static inline int is_data_irq(uint8_t irq)
{
    return irq == 1u || irq == 4u;
}

void CDROM_Write(uint32_t addr, uint32_t data)
{
    runner_on_cdrom_write(addr, data);
    uint8_t val = (uint8_t)(data & 0xFFu);

    switch (addr & 3u) {
    case 0:
        cd.index = val & 3u;
        break;

    case 1:
        if (cd.index == 0u) {
            cd.busy = 1;
            if (is_data_irq(cd.irq_flag) || (cd.has_def && is_data_irq(cd.def_int))) {
                cd.queued_cmd = val;
                cd.has_queued_cmd = 1;
            } else {
                execute_cmd(val);
            }
        } else if (cd.index == 3u) {
            cd.next_vol[XA_RR] = val;
        }
        break;

    case 2:
        if (cd.index == 0u) {
            if (cd.param_len < CD_PARAM_CAP)
                cd.param[cd.param_len++] = val;
        } else if (cd.index == 1u) {
            CDROM_SetInterruptMask(val);
        } else if (cd.index == 2u) {
            cd.next_vol[XA_LL] = val;
        } else {
            cd.next_vol[XA_RL] = val;
        }
        break;

    case 3:
        if (cd.index == 0u) {
            if (val & 0x80u) {
#ifdef GAME_CD_TRACE_BASE
                cdrom_trace_request |= trace_staged_mask();
#endif
                if (cd.sector_len && (!cd.data_len || cd.fifo_gen != cd.sector_gen)) {
                    memcpy(cd.data_fifo, cd.sector_buf, cd.sector_len);
                    cd.data_pos = 0;
                    cd.data_len = cd.sector_len;
                    cd.fifo_gen = cd.sector_gen;
#ifdef GAME_CD_TRACE_BASE
                    trace_fifo_lba = trace_staged_lba;
#endif
                }
            } else {
                cd.data_pos = cd.data_len = 0;
            }
        } else if (cd.index == 1u) {
#ifdef GAME_CD_TRACE_BASE
            uint8_t prev_flag = cd.irq_flag;
#endif
            cd.irq_flag &= (uint8_t)~(val & 0x07u);
#ifdef GAME_CD_TRACE_BASE
            if (prev_flag == 1u && !cd.irq_flag)
                cdrom_trace_ack |= trace_staged_mask();
#endif
            if (cd.irq_flag == 0u)
                Sched_Remove(SCHED_EVENT_CDROM_IRQ);
            refresh_irq_line();
            if (val & 0x40u)
                cd.param_len = 0;
            if (cd.has_pend && cd.irq_flag == 0u) {
                uint64_t at = cd.pend_deadline > global_cycles ? cd.pend_deadline : global_cycles + 200u;
                Sched_Add(SCHED_EVENT_CDROM_PENDING, at, cd_pend_cb);
            }
            if (cd.irq_flag == 0u && !cd.has_def && cd.has_queued_cmd) {
                cd.has_queued_cmd = 0;
                execute_cmd(cd.queued_cmd);
            }
        } else if (cd.index == 2u) {
            cd.next_vol[XA_LR] = val;
        } else {
            if (psx_config.audio_enabled)
                SPU_CatchUp();
            cd.xa_mute = val & 1u;
            if (val & 0x20u)
                memcpy(cd.vol, cd.next_vol, sizeof cd.vol);
        }
        break;
    }
}
