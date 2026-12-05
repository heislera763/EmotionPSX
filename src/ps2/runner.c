#define NEWLIB_PORT_AWARE
#include "launch-config.h"
#include "pcm-client.h"
#include <debug.h>
#include <errno.h>
#include <fcntl.h>
#include <iopcontrol.h>
#include <iopheap.h>
#include <kernel.h>
#include <libpad.h>
#include <loadfile.h>
#include "sdk-input.h"
#include <sbv_patches.h>
#include <sifrpc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <timer.h>
#include <unistd.h>
#include "cd-xa.h"
#include "ee-cd-trace.h"
#include "config.h"
#include "ee-counter-wait.h"
#include "ee-profile.h"
#include "runner-hooks.h"
#include "disc-picker.h"
#include "fastmem.h"
#include "iso_fs.h"
#include "iso_image.h"
#include "joystick.h"
#include "memorycard.h"
#include "psx_timing.h"
#include "psx_sio.h"
#include "spu.h"
#include "emotion.h"
#include "jit-publish.h"
#include "scanout.h"
#include "gpu.h"
#if GAME_USB_TRACE
#include "usb-trace.h"
#include <gs_privileged.h>
static int trace_connected;
#endif
#include "bench-hdd.h"
#include "screen-report.h"
#include "store-window.h"
#if GAME_OSD
#include <elf-loader.h>
#include <fileXio_rpc.h>
#include <strings.h>
#include "game-cfg.h"
#include "launch-args.h"
#include "osd.h"
#endif

#if GAME_PHYSICAL_CARDS
#include "card-ps2.h"
static int physical_cards_ready;
#endif

extern const unsigned char openbios_blob[], openbios_end[];
extern uint64_t global_cycles;

char psx_exe_filename_buf[DISC_PATH_SIZE] = GAME_PATH;
const char *psx_exe_filename = psx_exe_filename_buf;
const char **psx_host_args;
int psx_host_argc, psx_boot_mode;
#if GAME_DISC_PICKER || GAME_OSD
static char first_disc_path[DISC_PATH_SIZE] = GAME_PATH;
static char next_disc_path[DISC_PATH_SIZE] = GAME_NEXT_PATH;
#else
static const char first_disc_path[] = GAME_PATH;
static const char next_disc_path[] = GAME_NEXT_PATH;
#endif
char disc_image_path[512];
uint32_t replay_stop_pc;

enum run_phase {
    RUN_GUEST, RUN_VBLANK, RUN_READ_COOKED, RUN_READ_RAW, RUN_REPORT,
    RUN_PAD_INIT, RUN_DISC_SWAP, RUN_AUDIO_INIT, RUN_AUDIO_SUBMIT, RUN_OSD
};
static volatile enum run_phase phase;
static volatile unsigned fields;
static unsigned last_ticks, sectors, raw_sectors, last_lba, pad_polls, buttons_seen;
static unsigned pad_init_result = ~0u, pad_open_result = ~0u, pad_states, pad_reads, pad_raw_buttons;
#ifdef GAME_GUEST_PRESSES
static unsigned pad_poll_port, pad_low, pad_low_read;
static unsigned sio_buttons_read, sio_pad_reads, sio_pressed_reads, sio_first_pressed_field;
#endif
static uint64_t elapsed_ticks;
static uint64_t audio_rpc_ticks;
static uint64_t profile_start_ticks, profile_ticks[COST_COUNT];
static uint32_t profile_refills, profile_store_faults, profile_load_faults;
int ee_profile_active;
#if GAME_CHAIN_PROFILE
struct chain_profile ee_chains;
#endif
#if GAME_PROFILE_AFTER
static unsigned profile_last_ticks;
static enum cost profile_scope = COST_COUNT;
#endif
static unsigned audio_ready, audio_packets, audio_bytes_sent, audio_bytes_queued;
static int audio_init_result;
static unsigned audio_signal_frames;
#if GAME_PACING_AFTER
#if !GAME_FIELD_COSTS
static unsigned pacing_intervals[GAME_FIELDS - GAME_PACING_AFTER];
#endif
static unsigned pacing_count, pacing_late, pacing_source_frames, pacing_zero_frames;
static unsigned pacing_output_blocks, pacing_underrun_blocks, pacing_queue_valid;
static uint64_t pacing_start_ticks, pacing_guest_start;
static unsigned pacing_refills, pacing_load_faults;
#endif
static uint64_t gpu_status_cycles, gpu_dma_cycles;
static unsigned gpu_status_advances, gpu_dma_advances;
extern uint64_t hblank_slip_cycles, max_hblank_slip;
extern uint32_t hblank_slips, jit_negative_cycle_deltas;
static uint64_t swap_close_at;
static int swap_held, swap_requested, alternate_disc, report_requested;
#if GAME_OSD
enum runner_action_kind {
    RUNNER_ACTION_NONE = 0,
    RUNNER_ACTION_RESET,
    RUNNER_ACTION_PICKER,
    RUNNER_ACTION_EXIT_OPL,
};
static struct launch_args launch_cfg;
static int osd_requested, osd_held;
static enum runner_action_kind runner_action;
static char active_disc_serial[LAUNCH_SERIAL_MAX];
static struct launch_playlist active_playlist;
static int active_playlist_index = -1;
static char launch_target_path[DISC_PATH_SIZE];
static char active_disc_path[DISC_PATH_SIZE];
static char active_cfg_path[LAUNCH_PATH_MAX];

static const char *active_storage_device(void)
{
    return GAME_HOST ? "host:" : (GAME_EXFAT ? "mass0:" : "pfs0:");
}

static void capture_current_game_cfg(struct game_cfg *out)
{
    game_cfg_init(out);
    out->output_480p   = scanout_progressive ? 1 : 0;
    out->smooth_filter = scanout_filter ? 1 : 0;
    out->dither_off    = gs_dither_override ? 1 : 0;
    out->widescreen    = gte_widescreen ? 1 : 0;
    out->hires         = gs_hires_enabled ? 1 : 0;
    out->pad_profile   = (int)SIO_GetPadProfile(0);
    out->fps_hud       = scanout_hud_enabled ? 1 : 0;
}

static void apply_game_cfg(const struct game_cfg *cfg)
{
    if (cfg->output_480p >= 0)
        scanout_progressive = cfg->output_480p;
    if (cfg->smooth_filter >= 0)
        scanout_filter = cfg->smooth_filter;
    if (cfg->dither_off >= 0)
        gs_dither_override = cfg->dither_off;
    if (cfg->widescreen >= 0)
        GTE_SetWidescreen(cfg->widescreen);
    if (cfg->hires >= 0)
        gs_hires_enabled = cfg->hires;
    if (cfg->fps_hud >= 0)
        scanout_hud_enabled = cfg->fps_hud;
    if (cfg->pad_profile >= 0 && cfg->pad_profile <= 2) {
        SIO_SetPadProfile(0, (enum psx_pad_profile)cfg->pad_profile);
        SIO_SetPadProfile(1, (enum psx_pad_profile)cfg->pad_profile);
    }
}

static void apply_launch_overrides(void)
{
    if (launch_cfg.output_480p >= 0)
        scanout_progressive = launch_cfg.output_480p;
    if (launch_cfg.fps_hud >= 0)
        scanout_hud_enabled = launch_cfg.fps_hud;
    if (launch_cfg.smooth_filter >= 0)
        scanout_filter = launch_cfg.smooth_filter;
    if (launch_cfg.dither_off >= 0)
        gs_dither_override = launch_cfg.dither_off;
    if (launch_cfg.widescreen >= 0)
        GTE_SetWidescreen(launch_cfg.widescreen);
    if (launch_cfg.hires >= 0)
        gs_hires_enabled = launch_cfg.hires;
    if (launch_cfg.pad_profile >= 0 && launch_cfg.pad_profile <= 2) {
        SIO_SetPadProfile(0, (enum psx_pad_profile)launch_cfg.pad_profile);
        SIO_SetPadProfile(1, (enum psx_pad_profile)launch_cfg.pad_profile);
    }
}

static void load_per_game_cfg(void)
{
    /* Reset to build defaults first, then layer saved per-game cfg, then CLI overrides. */
    scanout_progressive = GAME_OUTPUT_480P;
    scanout_hud_enabled = GAME_FPS_HUD;
    scanout_filter      = 0;
    gs_dither_override  = GAME_DITHER_OFF;
    GTE_SetWidescreen(GAME_WIDESCREEN);
    gs_hires_enabled    = GAME_HIRES;
    SIO_SetPadProfile(0, PSX_PAD_DUALSHOCK);
    SIO_SetPadProfile(1, PSX_PAD_DUALSHOCK);

    active_cfg_path[0] = '\0';
    if (active_disc_serial[0] &&
        game_cfg_format_path(active_storage_device(), active_disc_serial, active_cfg_path) == 0) {
        struct game_cfg saved;
        game_cfg_init(&saved);
        if (game_cfg_load_file(&saved, active_cfg_path) == 0)
            apply_game_cfg(&saved);
    }
    apply_launch_overrides();
}

static int save_per_game_cfg(void)
{
    if (!active_disc_serial[0])
        return -1;
    const char *dev = active_storage_device();
    if (!GAME_HOST) {
        char dir[64];
        snprintf(dir, sizeof dir, "%s/CFG", dev);
        (void)fileXioMkdir(dir, 0777);
        snprintf(dir, sizeof dir, "%s/CFG/EMOTIONPSX", dev);
        (void)fileXioMkdir(dir, 0777);
    }
    if (!active_cfg_path[0] &&
        game_cfg_format_path(dev, active_disc_serial, active_cfg_path) != 0)
        return -1;
    struct game_cfg cur;
    capture_current_game_cfg(&cur);
    return game_cfg_save_file(&cur, active_cfg_path);
}
#endif
static unsigned swaps, swap_errors, swap_reads, swap_dma_bytes;
static uint32_t swap_first_lba, swap_first_size, swap_first_hash, swap_volume_hash;
extern unsigned gs_readback_completed, gs_readback_failed;
static int runner_tid;
static unsigned char watchdog_stack[16384] __attribute__((aligned(16)));

#ifdef GAME_CD_TRACE_BASE
enum { CD_TRACE_SECTORS = 32, CD_TRACE_RAW_BYTES = RAW_SECTOR_SIZE - 12 };
static uint8_t trace_raw[CD_TRACE_SECTORS][CD_TRACE_RAW_BYTES];
static unsigned trace_contiguous[CD_TRACE_SECTORS];
static uint32_t trace_reads, trace_dma, trace_full, trace_bad, trace_bytes;
extern uint32_t cdrom_trace_irq, cdrom_trace_ack, cdrom_trace_request, cdrom_trace_empty_dma;
static const uint32_t trace_watch[] = { GAME_CD_TRACE_WORDS };
static uint32_t trace_peak[sizeof trace_watch / sizeof *trace_watch];
#ifdef GAME_CD_TRACE_PCS
struct cd_pc_trace ee_cd_pc_trace;
#endif
#endif

static struct {
    uint32_t pc, sp, ra, stack_below_sp;
    uint32_t a0, a1, a2, stack_at_sp16;
} address_fault;

extern uint8_t scratchpad_buf[];

#if GAME_PROFILE_AFTER
enum cost profile_switch(enum cost next)
{
    if (!ee_profile_active)
        return COST_COUNT;
    unsigned now = cpu_ticks();
    enum cost previous = profile_scope;
    if (previous != COST_COUNT)
        profile_ticks[previous] += now - profile_last_ticks;
    profile_scope = next;
    profile_last_ticks = now;
    return previous;
}
#endif

#if GAME_FIELD_COSTS
/* A timestamp per field captures scopes that continue across VBlank. Sort
 * only after the route ends so classification cannot stall a slow field. */
struct field_cost {
    unsigned ticks, index, costs[COST_COUNT];
};
static struct field_cost cost_history[GAME_FIELDS - GAME_PACING_AFTER];
static uint64_t previous_costs[COST_COUNT];

static void sample_field_cost(unsigned now, unsigned interval, unsigned index)
{
    struct field_cost *sample = &cost_history[index];
    sample->ticks = interval;
    sample->index = index;
    for (int i = 0; i < COST_COUNT; ++i) {
        uint64_t through_boundary = profile_ticks[i];
        if (profile_scope == (enum cost)i)
            through_boundary += (unsigned)(now - profile_last_ticks);
        sample->costs[i] = through_boundary - previous_costs[i];
        previous_costs[i] = through_boundary;
    }
}

static int compare_field_cost(const void *a, const void *b)
{
    const struct field_cost *left = a, *right = b;
    if (left->ticks == right->ticks)
        return (left->index > right->index) - (left->index < right->index);
    return (left->ticks > right->ticks) - (left->ticks < right->ticks);
}

static void show_field_costs(char *result, size_t size)
{
    uint64_t means[2][1 + COST_COUNT] = {{0}};
    unsigned tail_count = (pacing_count + 99) / 100;
    qsort(cost_history, pacing_count, sizeof cost_history[0], compare_field_cost);
    for (unsigned i = 0; i < pacing_count; ++i) {
        const struct field_cost *sample = &cost_history[i];
        for (unsigned k = 0; k <= COST_COUNT; ++k) {
            unsigned ticks = k ? sample->costs[k - 1] : sample->ticks;
            means[0][k] += ticks;
            if (i >= pacing_count - tail_count) means[1][k] += ticks;
        }
    }
    unsigned shift = 0;
    for (unsigned group = 0; group < 2; ++group) {
        for (unsigned k = 0; k <= COST_COUNT; ++k) {
            means[group][k] /= group ? tail_count : pacing_count;
            while ((means[group][k] >> shift) > 0xffff) ++shift;
        }
    }
    /* Fixed-width words keep both groups inside one version-5 QR even
     * when every scope is nonzero. A shared tick scale preserves units. */
    int len = snprintf(result, size, "EE3TAIL %X %X %lX %X %X ",
                       GAME_PACING_AFTER, pacing_count, (unsigned long)cpu.pc, last_lba, shift);
    for (unsigned group = 0; group < 2; ++group)
        for (unsigned k = 0; k <= COST_COUNT; ++k)
            len += snprintf(result + len, size - len, "%04X", (unsigned)(means[group][k] >> shift));
}
#endif

static uint32_t guest_memory_word(uint32_t address)
{
    uint32_t value = 0;
    address &= 0x1fffffff;
    if (address & 3)
        return 0;
    if (address < 4 * PSX_RAM_SIZE)
        memcpy(&value, psx_ram + (address & (PSX_RAM_SIZE - 1)), sizeof value);
    else if (address - 0x1f800000 < PSX_SCRATCHPAD_SIZE)
        memcpy(&value, scratchpad_buf + (address - 0x1f800000), sizeof value);
    return value;
}

#ifdef GAME_CD_TRACE_BASE
void CDROM_TraceDMA(uint32_t lba, unsigned position, unsigned length,
                   const uint8_t *data, unsigned bytes)
{
    const uint32_t index = lba - GAME_CD_TRACE_BASE;
    if (index >= CD_TRACE_SECTORS)
        return;

    const uint32_t mask = 1u << index;
    const uint8_t *raw = trace_raw[index];
    const unsigned offset = length == CD_TRACE_RAW_BYTES ? 0 : raw[3] == 2 ? 12 : 4;
    trace_dma |= mask;
    trace_bytes += bytes;
    if (!(trace_reads & mask) || offset + position + bytes > CD_TRACE_RAW_BYTES ||
        memcmp(raw + offset + position, data, bytes) != 0) {
        trace_bad |= mask;
        trace_contiguous[index] = 0;
        return;
    }
    if (!position || position == trace_contiguous[index]) {
        trace_contiguous[index] = position + bytes;
        if (position + bytes == length)
            trace_full |= mask;
    }
}

static char *write_cd_trace_word(char *out, uint32_t word)
{
    static const char digits[] = "0123456789ABCDEFGHIJKLMNOPQRSTUV";
    for (int shift = 30; shift >= 0; shift -= 5)
        *out++ = digits[(word >> shift) & 31];
    return out;
}

static void show_cd_trace(char *result, const char *tag)
{
    const uint32_t words[] = {
        fields, cpu.pc, raw_sectors, last_lba, GAME_CD_TRACE_BASE, trace_reads, trace_dma, trace_full,
        trace_bad, trace_bytes, cdrom_trace_irq, cdrom_trace_ack, cdrom_trace_request, cdrom_trace_empty_dma,
    };
    /* Seven base-32 digits per word keep the full report in the version 5 QR. */
    char *out = result;
    while (*tag) *out++ = *tag++;
    *out++ = ' ';
    for (unsigned i = 0; i < sizeof words / sizeof *words; ++i)
        out = write_cd_trace_word(out, words[i]);
#ifdef GAME_CD_TRACE_PCS
    static const uint32_t sites[] = { GAME_CD_TRACE_PCS };
    for (unsigned i = 0; i < sizeof sites / sizeof *sites; ++i)
        out = write_cd_trace_word(out, ee_cd_pc_trace.hits[i]);
#else
    for (unsigned i = 0; i < sizeof trace_watch / sizeof *trace_watch; ++i) {
        out = write_cd_trace_word(out, guest_memory_word(trace_watch[i]));
        out = write_cd_trace_word(out, trace_peak[i]);
    }
#endif
    *out = '\0';
}
#endif

void runner_on_exception(uint32_t cause)
{
    if (cause == 4 || cause == 5) {
        address_fault.pc = cpu.pc;
        address_fault.sp = cpu.regs[29];
        address_fault.ra = cpu.regs[31];
        address_fault.stack_below_sp = guest_memory_word(address_fault.sp - 4);
        address_fault.a0 = cpu.regs[4];
        address_fault.a1 = cpu.regs[5];
        address_fault.a2 = cpu.regs[6];
        address_fault.stack_at_sp16 = guest_memory_word(address_fault.sp + 16);
    }
}

#if GAME_PACING_AFTER
static int read_queue_stats(unsigned *blocks, unsigned *underruns)
{
    struct pcm_reply stats;
    if (ps2_pcm_status(&stats) < 0) return 0;
    *blocks = stats.output_blocks;
    *underruns = stats.underrun_blocks;
    return 1;
}

#if !GAME_FIELD_COSTS
static int compare_field_ticks(const void *lhs, const void *rhs)
{
    unsigned left = *(const unsigned *)lhs, right = *(const unsigned *)rhs;
    return (left > right) - (left < right);
}

static unsigned pacing_percentile(unsigned percentile)
{
    const unsigned rank = (pacing_count * percentile + 99) / 100;
    return rank ? pacing_intervals[rank - 1] : 0;
}

static void show_pacing_result(char *result, size_t size)
{
    qsort(pacing_intervals, pacing_count, sizeof pacing_intervals[0], compare_field_ticks);
    snprintf(result, size, "EE3PACE %X %X %lX %llX %llX %X %X %X %X %X %X %X %X %X %X %X %X",
             (unsigned)GAME_PACING_AFTER, fields, (unsigned long)cpu.pc,
             (unsigned long long)(elapsed_ticks - pacing_start_ticks),
             (unsigned long long)(global_cycles - pacing_guest_start), raw_sectors, last_lba,
             GAME_PACING_TARGET_TICKS, pacing_percentile(50), pacing_percentile(95),
             pacing_percentile(99), pacing_percentile(100), pacing_late, pacing_source_frames,
             pacing_zero_frames, pacing_output_blocks, pacing_underrun_blocks);
    if (jit_store_window_active) {
        size_t used = strlen(result);
        snprintf(result + used, size - used, " %X %X %X", (unsigned)store_window_slot_mask + 1,
                 (unsigned)store_window_refills - pacing_refills,
                 (unsigned)jit_load_window_faults - pacing_load_faults);
    }
}
#endif
#endif

static void result_report(const char *text)
{
#if GAME_USB_TRACE
    if (phase == RUN_REPORT) usb_trace_report(fields, text);
#endif
    draw_report(text);
}

static void show_result(const char *tag)
{
    scanout_sync_stop();
    init_scr();
    char result[256];
#if GAME_GUEST_EXIT
    if (phase == RUN_REPORT) {
        extern unsigned guest_exit_count, guest_exit_code;
        snprintf(result, sizeof result, "EE3EXIT %X %X %X %X", fields,
                 (unsigned)cpu.pc, guest_exit_count, guest_exit_code);
        result_report(result);
        puts(result);
        return;
    }
#endif
#if GAME_PACING_AFTER
    if (phase == RUN_REPORT) {
#if GAME_PROFILE_AFTER && !GAME_FIELD_COSTS
        /* Both windows have closed. Send the exclusive costs before the
         * terminal pacing report so the bench can collect both in one boot. */
#if GAME_USB_TRACE
        if (ee_pure_idle_batches) {
            snprintf(result, sizeof result, "PIB %X %llX", ee_pure_idle_batches,
                     (unsigned long long)ee_pure_idle_cycles);
            usb_trace_report(fields, result);
        }
#endif
        int n = snprintf(result, sizeof result, "EE3TOTAL %X %X", GAME_PROFILE_AFTER, fields);
        for (unsigned i = 0; i < COST_COUNT; ++i)
            n += snprintf(result + n, sizeof result - n, " %llX", (unsigned long long)profile_ticks[i]);
        result_report(result);
        puts(result);
        /* HDMI capture may take several seconds to lock after init_scr(). */
        usleep(6000000);
#endif
        if (pacing_queue_valid && pacing_count) {
#if GAME_FIELD_COSTS
            show_field_costs(result, sizeof result);
#else
            show_pacing_result(result, sizeof result);
#endif
        }
        else
            snprintf(result, sizeof result, "EE3PACEFAIL %X %X %X", fields, pacing_count, pacing_queue_valid);
        result_report(result);
        puts(result);
        return;
    }
#endif
#if GAME_PHYSICAL_CARDS
#ifdef GAME_GUEST_PRESSES
    snprintf(result, sizeof result, "EE3PADMON %X %X %X %X %X %X %X %X %X %X %X",
             pad_init_result, pad_open_result, pad_states, pad_reads, pad_raw_buttons,
             pad_polls, buttons_seen, sio_pad_reads, sio_buttons_read, sio_pressed_reads, sio_first_pressed_field);
    result_report(result);
    puts(result);
    usleep(5000000);
#endif
    const unsigned present = MCD_IsLoaded(0) | (MCD_IsLoaded(1) << 1);
    snprintf(result, sizeof result, "%s %X %lX %llX %llX %X %X %X %X %X %X %X %X",
             phase == RUN_REPORT ? "EE3CARD" : "EE3CARDSTALL", fields,
             (unsigned long)cpu.pc, (unsigned long long)(elapsed_ticks >> 16),
             (unsigned long long)global_cycles, raw_sectors, last_lba, physical_cards_ready,
             ps2_card_reads[0], ps2_card_reads[1], ps2_card_writes[0], ps2_card_writes[1], present);
    result_report(result);
    puts(result);
    return;
#endif
#ifdef GAME_CD_TRACE_BASE
#ifdef GAME_CD_TRACE_PCS
    show_cd_trace(result, phase == RUN_REPORT ? "EE3CDPC" : "EE3CDPSTALL");
#else
    show_cd_trace(result, phase == RUN_REPORT ? "EE3CDTRACE" : "EE3CDSTALL");
#endif
    result_report(result);
    puts(result);
    return;
#endif
#if GAME_CHAIN_PROFILE
    const uint64_t window = fields > GAME_PROFILE_AFTER ? elapsed_ticks - profile_start_ticks : 0;
    const uint64_t counters[] = {
        fields, cpu.pc, elapsed_ticks >> 16, GAME_PROFILE_AFTER, window >> 16, global_cycles,
        raw_sectors, last_lba, packed_scanouts, ee_chains.chains, ee_chains.expired, ee_chains.irq,
        ee_chains.aborted, ee_chains.short_budget, ee_chains.hblank, ee_chains.timers,
        ee_chains.cdrom, ee_chains.other, ee_chains.charged_cycles, ee_chains.early_cycles,
        profile_ticks[COST_EXEC] >> 16,
    };
    int len = snprintf(result, sizeof result, "%s", phase == RUN_REPORT ? "EE3CHAIN" : "EE3CHNSTALL");
    for (unsigned i = 0; i < sizeof counters / sizeof *counters && len >= 0 && (size_t)len < sizeof result; ++i)
        len += snprintf(result + len, sizeof result - len, " %llX", (unsigned long long)counters[i]);
    result_report(result);
    puts(result);
    return;
#endif
    if (GAME_PROFILE_AFTER) {
        const uint64_t window = fields > GAME_PROFILE_AFTER ? elapsed_ticks - profile_start_ticks : 0;
        const char *tag = phase == RUN_REPORT ? "EE3RC" : "EE3RCS";
        int len = snprintf(result, sizeof result, "%s %X %lX %llX %X %llX %llX %X %X %X",
                           tag, fields, (unsigned long)cpu.pc,
                           (unsigned long long)(elapsed_ticks >> 16), (unsigned)GAME_PROFILE_AFTER,
                           (unsigned long long)(window >> 16), (unsigned long long)global_cycles,
                           raw_sectors, last_lba, packed_scanouts);
        for (unsigned i = 0; i < COST_COUNT && len >= 0 && (size_t)len < sizeof result; ++i)
            len += snprintf(result + len, sizeof result - len, " %llX",
                            (unsigned long long)(profile_ticks[i] >> 16));
        if (len >= 0 && (size_t)len < sizeof result)
            len += snprintf(result + len, sizeof result - len, " %X %lX %lX %X %lX", jit_store_window_active,
                            (unsigned long)(store_window_refills - profile_refills),
                            (unsigned long)(jit_store_window_faults - profile_store_faults),
                            jit_load_window_active,
                            (unsigned long)(jit_load_window_faults - profile_load_faults));
        result_report(result);
        puts(result);
        return;
    }
    if (GAME_TIMING) {
        snprintf(result, sizeof result, "%s %X %lX %llX %llX %llX %lX %llX %llX %X %llX %X %lX %X %X",
                 phase == RUN_REPORT ? "EE3TIME" : "EE3TIMSTALL", fields, (unsigned long)cpu.pc,
                 (unsigned long long)elapsed_ticks, (unsigned long long)global_cycles,
                 (unsigned long long)hblank_slip_cycles, (unsigned long)hblank_slips,
                 (unsigned long long)max_hblank_slip, (unsigned long long)gpu_status_cycles, gpu_status_advances,
                 (unsigned long long)gpu_dma_cycles, gpu_dma_advances, (unsigned long)jit_negative_cycle_deltas,
                 raw_sectors, last_lba);
        result_report(result);
        puts(result);
        return;
    }
    if (next_disc_path[0]) {
        const char *tag = phase == RUN_REPORT ? "EE3SWAP" : "EE3SWSTALL";
        if (jit_store_window_active)
            tag = phase == RUN_REPORT ? "EE3WSWAP" : "EE3WSWSTALL";
        if (jit_load_window_active)
            tag = phase == RUN_REPORT ? "EE3RSWAP" : "EE3RSWSTALL";
        int len = snprintf(result, sizeof result, "%s %X %lX %llX %llX %X %X %X %X %X %X %X %lX %lX %lX %X %lX %X %X",
                 tag, fields,
                 (unsigned long)cpu.pc, (unsigned long long)elapsed_ticks,
                 (unsigned long long)global_cycles, sectors, raw_sectors, last_lba,
                 (unsigned)phase, swaps, swap_errors, swap_reads, (unsigned long)swap_first_lba,
                 (unsigned long)swap_first_size, (unsigned long)swap_first_hash, swap_dma_bytes,
                 (unsigned long)swap_volume_hash, pad_raw_buttons, buttons_seen);
#ifdef GAME_GUEST_PRESSES
        if (len >= 0 && (size_t)len < sizeof result)
            snprintf(result + len, sizeof result - len, " %X %X %X %X %X %X",
                     sio_buttons_read, sio_pad_reads, sio_pressed_reads, sio_first_pressed_field,
                     gs_readback_completed, gs_readback_failed);
#else
        (void)len;
#endif
        result_report(result);
        puts(result);
        return;
    }
    if (GAME_AUDIO) {
        int used = snprintf(result, sizeof result, "%s %X %lX %llX %llX %X %X %X %X %X %llX %X %X %X %X %X %X %X %X %llX",
                 phase == RUN_REPORT ? "EE3AUDIO" : "EE3AUDSTALL", fields, (unsigned long)cpu.pc,
                 (unsigned long long)elapsed_ticks, (unsigned long long)global_cycles,
                 (unsigned)phase, audio_ready, audio_packets, audio_bytes_sent, audio_bytes_queued,
                 (unsigned long long)audio_rpc_ticks, raw_sectors, last_lba, buttons_seen, packed_scanouts,
                 xa_sectors_decoded, xa_frames_mixed, jit_range_batches, jit_full_batches,
                 0ULL /* legacy receipt field for separate queue waits */);
        if ((cdda_sectors_played || !audio_ready) && used >= 0 && (size_t)used < sizeof result)
            snprintf(result + used, sizeof result - used, " %X %X %X %X %X %X %X", cdda_sectors_played,
                     4u, (unsigned)audio_init_result, 0u,
                     cdda_frames_mixed, cdda_frames_short, audio_signal_frames);
        result_report(result);
        puts(result);
        return;
    }
    uint32_t cause = cpu.cop0[PSX_COP0_CAUSE], epc = cpu.cop0[PSX_COP0_EPC];
    uint32_t fault = epc + ((cause >> 31) << 2);
    int have_fault = address_fault.pc == epc && ((cause & 0x7c) == 16 || (cause & 0x7c) == 20);
    int used = snprintf(result, sizeof result, "%s %X %lX %llX %llX %X %X %X %X %X %X %X %lX %lX %lX %lX %X %X %X %X %X",
             tag, fields,
             (unsigned long)cpu.pc, (unsigned long long)elapsed_ticks,
             (unsigned long long)global_cycles, sectors, raw_sectors, last_lba, pad_polls, buttons_seen,
             (unsigned)phase, packed_scanouts, (unsigned long)cause, (unsigned long)epc,
             (unsigned long)cpu.cop0[PSX_COP0_BADVADDR], (unsigned long)guest_memory_word(fault),
             pad_init_result, pad_open_result, pad_states, pad_reads, pad_raw_buttons);
    if (have_fault && used > 0 && (size_t)used < sizeof result)
        snprintf(result + used, sizeof result - used, " %lX %lX %lX %lX %lX %lX %lX",
                 (unsigned long)address_fault.sp, (unsigned long)address_fault.ra,
                 (unsigned long)address_fault.stack_below_sp, (unsigned long)address_fault.a0,
                 (unsigned long)address_fault.a1, (unsigned long)address_fault.a2,
                 (unsigned long)address_fault.stack_at_sp16);
    result_report(result);
    puts(result);
}

static void watchdog(void *arg)
{
    (void)arg;
    unsigned previous = fields;
    unsigned unchanged = 0;
    for (;;) {
        usleep(1000000);
        unsigned current = fields;
        unchanged = current == previous ? unchanged + 1 : 0;
        if (phase == RUN_REPORT) return;
        if (phase == RUN_OSD) {
            unchanged = 0;
            previous = current;
            continue;
        }
        if (unchanged >= 5) {
            // Stop the runner before taking over GS output. Success returns its thread ID.
            if (SuspendThread(runner_tid) >= 0) show_result("EE3STALL");
            SleepThread();
        }
        previous = current;
    }
}

static int start_watchdog(void)
{
    runner_tid = GetThreadId();
    ee_thread_t thread = {.func = watchdog, .stack = watchdog_stack,
                          .stack_size = sizeof watchdog_stack, .gp_reg = &_gp, .initial_priority = 8};
    int tid = CreateThread(&thread);
    if (tid < 0) return tid;
    int result = StartThread(tid, NULL);
    if (result < 0) DeleteThread(tid);
    return result;
}

int runner_load_bios(void)
{
    if (openbios_end - openbios_blob != GUEST_BIOS_BYTES) return -1;
    memcpy(psx_bios, openbios_blob, GUEST_BIOS_BYTES);
    return 0;
}

void runner_on_pad_start(int result)
{
    pad_init_result = (unsigned)result;
}

void runner_on_pad_open(int port, int slot, int result)
{
    if (port == 0 && slot == 0)
        pad_open_result = (unsigned)result;
}

void runner_on_pad_state(int port, int slot, int state)
{
    if (port == 0 && slot == 0 && (unsigned)state < 32)
        pad_states |= 1u << state;
}

void runner_on_pad_read(int port, int slot, unsigned char read, uint16_t btns)
{
    if (port == 0 && slot == 0 && read) {
        ++pad_reads;
        pad_raw_buttons |= 0xffff ^ btns;
    }
}

enum { SWAP_CHORD = PAD_SELECT | PAD_L1 | PAD_R1, REPORT_CHORD = SWAP_CHORD | PAD_START };

static unsigned bench_chord(unsigned pressed)
{
    if ((pressed & REPORT_CHORD) == REPORT_CHORD) return REPORT_CHORD;
    if (next_disc_path[0] && (pressed & SWAP_CHORD) == SWAP_CHORD) return SWAP_CHORD;
    return 0;
}

static void poll_bench_buttons(void)
{
    struct padButtonStatus status;
    unsigned pressed = 0;
    if (padRead(0, 0, &status) >= 4 && status.ok == 0)
        pressed = 0xffff ^ status.btns;
    unsigned chord = bench_chord(pressed);
#if GAME_OSD
    if (chord == REPORT_CHORD) {
        if (!osd_held)
            osd_requested = 1;
    } else if (chord == SWAP_CHORD && !swap_held && !swap_close_at) {
        swap_requested = 1;
    }
    osd_held = (pressed & REPORT_CHORD) == REPORT_CHORD;
#else
    if (chord == REPORT_CHORD)
        report_requested = 1;
    else if (chord == SWAP_CHORD && !swap_held && !swap_close_at)
        swap_requested = 1;
#endif
    swap_held = (pressed & SWAP_CHORD) == SWAP_CHORD;
}

#ifdef GAME_GUEST_PRESSES
static unsigned scheduled_guest_buttons(unsigned field)
{
    static const struct { unsigned field, buttons; } presses[] = { GAME_GUEST_PRESSES };
    static unsigned next;
    const unsigned count = sizeof presses / sizeof *presses;
    while (next < count && field >= presses[next].field + 8)
        ++next;
    return next < count && field >= presses[next].field ? presses[next].buttons : 0;
}

void runner_on_sio_read(uint32_t phys, int prev_state, int is_pad_data, uint32_t value)
{
    const int pad_data = phys == 0x1f801040 && is_pad_data && pad_poll_port == 0;
    if (pad_data && prev_state == 4) {
        pad_low = value & 0xff;
        pad_low_read = 1;
    } else if (pad_data && prev_state == 5 && pad_low_read) {
        const unsigned pressed = 0xffff ^ (pad_low | ((value & 0xff) << 8));
        pad_low_read = 0;
        ++sio_pad_reads;
        sio_buttons_read |= pressed;
        if (pressed) {
            if (!sio_pressed_reads)
                sio_first_pressed_field = fields;
            ++sio_pressed_reads;
        }
    }
}
#endif

void runner_filter_pad_response(int port, int slot, uint8_t response[3])
{
#ifdef GAME_GUEST_PRESSES
    pad_poll_port = (unsigned)port;
    pad_low_read = 0;
#endif
    if (port == 0 && slot == 0) {
        ++pad_polls;
        const unsigned pressed = 0xffff ^ (response[1] | response[2] << 8);
        const unsigned consumed = bench_chord(pressed);
        unsigned gameplay = pressed & ~consumed;
#ifdef GAME_GUEST_PRESSES
        gameplay |= scheduled_guest_buttons(fields);
#endif
        response[1] = 0xff ^ (gameplay & 0xff);
        response[2] = 0xff ^ (gameplay >> 8);
        buttons_seen |= gameplay;
    }
}

static void update_disc(void)
{
    if (GAME_SWAP_FIELD && fields == GAME_SWAP_FIELD && !swaps && !swap_close_at)
        swap_requested = 1;
    if (swap_requested) {
        swap_requested = 0;
#if GAME_USB_TRACE
        usb_trace_text(fields, "disc lid opened");
#endif
        CDROM_EjectDisc();
        ISO_Close();
        swap_close_at = global_cycles + 2ULL * PSX_CPU_FREQ;
    }
    if (!swap_close_at || global_cycles < swap_close_at)
        return;

    phase = RUN_DISC_SWAP;
    const char *next = alternate_disc ? first_disc_path : next_disc_path;
    const char *previous = alternate_disc ? next_disc_path : first_disc_path;
    if (ISO_Open(next) == 0 && ISOFS_Init() == 0) {
        alternate_disc = !alternate_disc;
        ++swaps;
#if GAME_OSD
        strcpy(active_disc_path, next);
        if (active_playlist.count > 0) {
            for (int pi = 0; pi < active_playlist.count; ++pi) {
                if (strcmp(active_playlist.paths[pi], next) == 0) {
                    active_playlist_index = pi;
                    break;
                }
            }
        }
#endif
#if GAME_USB_TRACE
        usb_trace_text(fields, "next disc mounted");
#endif
        swap_reads = swap_dma_bytes = 0;
        swap_first_lba = swap_first_size = swap_first_hash = 0;
        CDROM_InsertDisc();
    } else {
        ++swap_errors;
        if (ISO_Open(previous) == 0 && ISOFS_Init() == 0) {
            CDROM_InsertDisc();
        } else {
            ISO_Close();
            swap_volume_hash = 0;
        }
    }
    swap_close_at = 0;
}

static const uint32_t hash_offset = 2166136261u;

static uint32_t hash_bytes(uint32_t hash, const uint8_t *bytes, size_t size)
{
    for (size_t i = 0; i < size; ++i)
        hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}

#if GAME_USB_TRACE
static void trace_virtual_cards(int ended)
{
    if (!trace_connected) return;
    const char *checkpoint = ended ? "end" : "boot";
    const char *paths[] = { GAME_CARD1_PATH, GAME_CARD2_PATH };
    for (unsigned slot = 0; slot < 2; ++slot) {
        if (!paths[slot][0]) continue;
        char message[80];
        FILE *card = fopen(paths[slot], "rb");
        if (!card) {
            snprintf(message, sizeof message, "VMC%u %s %s", slot + 1, checkpoint,
                     errno == ENOENT ? "missing" : "open failed");
        } else {
            uint8_t bytes[1024];
            uint32_t digest = hash_offset;
            unsigned total = 0;
            while (total < MCD_SIZE) {
                size_t size = fread(bytes, 1, sizeof bytes, card);
                digest = hash_bytes(digest, bytes, size);
                total += size;
                if (size < sizeof bytes) break;
            }
            int valid = total == MCD_SIZE && fgetc(card) == EOF && !ferror(card);
            if (fclose(card) != 0) valid = 0;
            if (valid)
                snprintf(message, sizeof message, "VMC%u %s fnv1a=%08lx", slot + 1, checkpoint, (unsigned long)digest);
            else
                snprintf(message, sizeof message, "VMC%u %s invalid image", slot + 1, checkpoint);
        }
        usb_trace_text(fields, message);
        if (ended) {
            unsigned writes, last_sector;
            MCD_GetFileWrites(slot, &writes, &last_sector);
            if (writes)
                snprintf(message, sizeof message, "VMC%u writes=%u last_frame=%u", slot + 1, writes, last_sector);
            else
                snprintf(message, sizeof message, "VMC%u writes=0", slot + 1);
            usb_trace_text(fields, message);
        }
    }
}
#endif

static void record_swap_read(uint32_t lba, const uint8_t *data, uint32_t size)
{
    if (!next_disc_path[0] || !swaps || swap_close_at) return;
    if (swap_reads++ != 0) return;
    swap_first_lba = lba;
    swap_first_size = size;
    swap_first_hash = hash_bytes(hash_offset, data, size);
}

#if GAME_HOST
void runner_on_cdrom_write(uint32_t addr, uint32_t value)
{
    static unsigned index;
    const unsigned port = addr & 3;
    if (port == 0) index = value & 3;
    else
        printf("PSXCD %X %lX W %u/%u %02lX\n",
               fields, (unsigned long)cpu.pc, index, port, (unsigned long)(value & 0xff));
}
#endif

void runner_on_cdrom_fifo(uint32_t got, uint32_t bytes)
{
    if (next_disc_path[0] && swaps && !swap_close_at)
        swap_dma_bytes += got;
    if (GAME_HOST)
        printf("PSXCD %X %lX DMA %lu/%lu\n", fields, (unsigned long)cpu.pc,
               (unsigned long)got, (unsigned long)bytes);
}


void runner_audio_play(const int16_t *buffer, int size_bytes)
{
    enum cost previous = profile_switch(COST_AUDIO);
    if (cdda_sectors_played) {
        for (int i = 0; i < size_bytes / (int)sizeof(*buffer); i += 2)
            audio_signal_frames += (buffer[i] | buffer[i + 1]) != 0;
    }
    const enum run_phase previous_phase = phase;
    phase = RUN_AUDIO_SUBMIT;
    unsigned start = cpu_ticks();
    int queued = ps2_pcm_write(buffer, size_bytes);
    audio_rpc_ticks += cpu_ticks() - start;
#if GAME_PACING_AFTER
    if (fields >= GAME_PACING_AFTER && fields < GAME_FIELDS) {
        const int frames = size_bytes / (2 * (int)sizeof *buffer);
        pacing_source_frames += frames;
        for (int frame = 0; frame < frames; ++frame)
            pacing_zero_frames += (buffer[2 * frame] | buffer[2 * frame + 1]) == 0;
    }
#endif
    ++audio_packets;
    audio_bytes_sent += size_bytes;
    if (queued > 0) audio_bytes_queued += queued;
    phase = previous_phase;
    profile_switch(previous);
}

void runner_audio_play_frame(const struct spu2_core0_delta *delta,
                             const int16_t *buffer, unsigned frames, int pcm_silent)
{
    enum cost previous = profile_switch(COST_AUDIO);
    const int size_bytes = (int)(frames * 4u);
    if (!pcm_silent && cdda_sectors_played && buffer) {
        for (unsigned i = 0; i < frames * 2u; i += 2)
            audio_signal_frames += (buffer[i] | buffer[i + 1]) != 0;
    }
    const enum run_phase previous_phase = phase;
    phase = RUN_AUDIO_SUBMIT;
    unsigned start = cpu_ticks();
    int queued_frames = ps2_pcm_submit_frame(delta, pcm_silent ? NULL : buffer, frames, pcm_silent);
    audio_rpc_ticks += cpu_ticks() - start;
#if GAME_PACING_AFTER
    if (fields >= GAME_PACING_AFTER && fields < GAME_FIELDS) {
        pacing_source_frames += frames;
        if (pcm_silent || !buffer) {
            pacing_zero_frames += frames;
        } else {
            for (unsigned frame = 0; frame < frames; ++frame)
                pacing_zero_frames += (buffer[2 * frame] | buffer[2 * frame + 1]) == 0;
        }
    }
#endif
    ++audio_packets;
    audio_bytes_sent += size_bytes;
    if (queued_frames > 0) audio_bytes_queued += (unsigned)queued_frames * 4u;
    phase = previous_phase;
    profile_switch(previous);
}

void runner_on_audio_init(int result)
{
    audio_init_result = result;
}

#if GAME_TIMING
void runner_on_gpu_status(uint64_t before)
{
    if (global_cycles > before) {
        gpu_status_cycles += global_cycles - before;
        ++gpu_status_advances;
    }
}

void runner_on_gpu_dma_done(uint64_t before)
{
    if (global_cycles > before) {
        gpu_dma_cycles += global_cycles - before;
        ++gpu_dma_advances;
    }
}
#endif

int runner_on_iso_sector_begin(void)
{
    int previous = (int)phase;
    phase = RUN_READ_COOKED;
    return previous;
}

void runner_on_iso_sector_end(int previous, uint32_t lba, const uint8_t *buf, int status)
{
    phase = (enum run_phase)previous;
    if (status == 0) {
        ++sectors;
        last_lba = lba;
        if (next_disc_path[0] && previous == RUN_DISC_SWAP && lba == 16)
            swap_volume_hash = hash_bytes(hash_offset, buf, ISO_SECTOR_SIZE);
        record_swap_read(lba, buf, ISO_SECTOR_SIZE);
    }
}

void runner_on_iso_raw_begin(void)
{
    phase = RUN_READ_RAW;
}

void runner_on_iso_raw_end(uint32_t lba, const uint8_t *buf, int status)
{
    phase = RUN_GUEST;
    if (status == 0) {
        ++raw_sectors;
        last_lba = lba;
#ifdef GAME_CD_TRACE_BASE
        const uint32_t index = lba - GAME_CD_TRACE_BASE;
#ifdef GAME_CD_TRACE_PCS
        ee_cd_pc_trace.sector_bit = index < CD_TRACE_SECTORS ? 1u << index : 0;
#endif
        if (index < CD_TRACE_SECTORS) {
            memcpy(trace_raw[index], buf, CD_TRACE_RAW_BYTES);
            trace_reads |= 1u << index;
        }
#endif
        record_swap_read(lba, buf, RAW_SECTOR_SIZE - 12);
    }
}

#if GAME_USB_TRACE
static void trace_device_state(unsigned field, unsigned interval)
{
    static unsigned pending, previous_underruns, last_snapshot;
    struct pcm_reply pcm = {0};
    if (audio_ready) ps2_pcm_last_stats(&pcm);
    if (previous_underruns != pcm.underrun_blocks) pending |= 2;
    previous_underruns = pcm.underrun_blocks;
    if (interval > 2 * GAME_PACING_TARGET_TICKS) pending |= 4;
    /* Capture the machine state when either cached IRQ flag disagrees with
     * its source. The level remains asserted until guest acknowledgement. */
    static int previous_difference;
    const int latched = (cpu.i_stat & cpu.i_mask & 0x7ff) != 0;
    const int difference = !!cpu.irq_pending != latched ||
                           !!cpu.irq_pending_fast != (latched && (cpu.cop0[PSX_COP0_SR] & 1));
    if (difference) {
        pending |= 8;
        if (!previous_difference) {
            uint32_t irq[] = {cpu.pc, cpu.i_stat, cpu.i_mask, cpu.irq_pending, cpu.irq_pending_fast,
                              cpu.cop0[PSX_COP0_SR], cpu.cop0[PSX_COP0_CAUSE], cpu.cop0[PSX_COP0_EPC],
                              (uint32_t)global_cycles, (uint32_t)(global_cycles >> 32)};
            usb_trace_state(field, TRACE_IRQ, irq);
        }
    }
    previous_difference = difference;
    static unsigned previous_timeouts;
    if (scanout_finish_timeouts != previous_timeouts) pending |= 16;
    previous_timeouts = scanout_finish_timeouts;
    if (field % 60 == 0) pending |= 1;
    if (!pending || (field - last_snapshot < 30 && !(pending & 1))) return;
    /* The GS CSR is read-only here. Sampling guest backing state avoids
     * acknowledging IRQs, draining FIFOs, or touching timed I/O handlers. */
    uint32_t words[] = {pending, cpu.pc, cpu.i_stat, cpu.i_mask, gpu_stat,
                        last_lba, (uint32_t)*GS_REG_CSR,
                        pcm.output_blocks, pcm.underrun_blocks, pcm.queued_frames};
    usb_trace_state(field, TRACE_STATE, words);
    pending = 0;
    last_snapshot = field;
}
#endif

#if GAME_OSD
static const char *path_basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static unsigned osd_poll_held(void)
{
    int state = padGetState(0, 0);
    if (state == PAD_STATE_DISCONN || state == PAD_STATE_EXECCMD || state == PAD_STATE_ERROR)
        return 0u;
    struct padButtonStatus st;
    if (padRead(0, 0, &st) >= 4 && st.ok == 0)
        return (unsigned)(0xffffu ^ st.btns);
    return 0u;
}

static void osd_wait_release(unsigned mask)
{
    for (unsigned i = 0; i < 120u; ++i) {
        if ((osd_poll_held() & mask) == 0u)
            break;
        usleep(16000);
    }
}

struct osd_dir_entry {
    char name[sizeof ((iox_dirent_t *)0)->name];
    int  is_dir;
};

static int osd_dir_cmp(const void *a, const void *b)
{
    const struct osd_dir_entry *ea = a, *eb = b;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    int c = strcasecmp(ea->name, eb->name);
    return c ? c : strcmp(ea->name, eb->name);
}

static int osd_load_dir(const char *dir, struct osd_dir_entry **out_entries, int *out_count)
{
    int fd = fileXioDopen(dir);
    if (fd < 0) return -1;
    struct osd_dir_entry *list = NULL;
    int count = 0, cap = 0;
    iox_dirent_t item;
    int rc;
    while ((rc = fileXioDread(fd, &item)) > 0) {
        item.name[sizeof item.name - 1] = '\0';
        if (!item.name[0] || !strcmp(item.name, ".") || !strcmp(item.name, "..") ||
            strpbrk(item.name, "/\\:"))
            continue;
        int is_dir = FIO_S_ISDIR(item.stat.mode) ? 1 : 0;
        if (!is_dir && (!FIO_S_ISREG(item.stat.mode) || !ISO_HasDiscExtension(item.name)))
            continue;
        if (count == cap) {
            int ncap = cap ? cap * 2 : 32;
            struct osd_dir_entry *nl = realloc(list, (size_t)ncap * sizeof *nl);
            if (!nl) { rc = -1; break; }
            list = nl;
            cap = ncap;
        }
        strcpy(list[count].name, item.name);
        list[count].is_dir = is_dir;
        ++count;
    }
    fileXioDclose(fd);
    if (rc < 0) {
        free(list);
        return -1;
    }
    if (count > 1)
        qsort(list, (size_t)count, sizeof *list, osd_dir_cmp);
    free(*out_entries);
    *out_entries = list;
    *out_count = count;
    return 0;
}

static void osd_copy_text(char *dst, size_t cap, const char *prefix, const char *src)
{
    if (!cap) return;
    size_t pos = 0;
    if (prefix) {
        size_t plen = strlen(prefix);
        if (plen >= cap) plen = cap - 1;
        memcpy(dst, prefix, plen);
        pos = plen;
    }
    if (src && pos + 1 < cap) {
        size_t slen = strlen(src);
        size_t avail = cap - 1 - pos;
        if (slen > avail) slen = avail;
        memcpy(dst + pos, src, slen);
        pos += slen;
    }
    dst[pos] = '\0';
}

static int run_osd_swap_browser(uint32_t *rev, char chosen[DISC_PATH_SIZE])
{
    const char *root = GAME_EXFAT ? "mass0:/" : "pfs0:/";
    const size_t root_len = strlen(root);
    char dir[DISC_PATH_SIZE];
    strcpy(dir, first_disc_path);
    char *slash = strrchr(dir, '/');
    if (slash && (size_t)(slash - dir) >= root_len)
        *slash = '\0';
    else
        strcpy(dir, root);

    struct osd_dir_entry *entries = NULL;
    int count = 0;
    if (osd_load_dir(dir, &entries, &count) < 0) {
        strcpy(dir, root);
        if (osd_load_dir(dir, &entries, &count) < 0)
            return 0;
    }

    int sel = 0;
    unsigned prev = osd_poll_held();
    int dirty = 1;
    int picked = 0;
    enum { PAGE_ROWS = 8 };

    for (;;) {
        if (dirty) {
            struct osd_view v;
            memset(&v, 0, sizeof v);
            v.active = 1;
            v.revision = ++(*rev);
            strcpy(v.title, "Swap Disc");
            osd_copy_text(v.subtitle, sizeof v.subtitle, NULL, dir);
            int page_start = (sel / PAGE_ROWS) * PAGE_ROWS;
            if (count == 0) {
                strcpy(v.rows[0], "(No disc images here)");
                v.row_count = 1;
                v.selected = -1;
            } else {
                for (int i = 0; i < PAGE_ROWS && page_start + i < count; ++i) {
                    const struct osd_dir_entry *e = &entries[page_start + i];
                    osd_copy_text(v.rows[i], sizeof v.rows[i], e->is_dir ? "/" : NULL, e->name);
                    v.row_count++;
                }
                v.selected = sel - page_start;
            }
            strcpy(v.footer, "X:Open/Swap  O:Up/Back  L1/R1:Page");
            scanout_set_osd(&v);
            scanout_present_osd_frame();
            dirty = 0;
        }

        usleep(16000);
        unsigned held = osd_poll_held();
        unsigned pressed = held & ~prev;
        prev = held;
        if (!pressed) continue;

        if (pressed & PAD_CIRCLE) {
            if (strlen(dir) > root_len) {
                char *p = strrchr(dir, '/');
                size_t keep = (p && (size_t)(p - dir) >= root_len) ? (size_t)(p - dir) : root_len;
                char parent[DISC_PATH_SIZE];
                memcpy(parent, dir, keep);
                parent[keep] = '\0';
                if (osd_load_dir(parent, &entries, &count) == 0) {
                    strcpy(dir, parent);
                    sel = 0;
                    dirty = 1;
                    continue;
                }
            }
            break;
        }
        if (count > 0) {
            if ((pressed & PAD_UP) && sel > 0) { --sel; dirty = 1; }
            if ((pressed & PAD_DOWN) && sel + 1 < count) { ++sel; dirty = 1; }
            if (pressed & PAD_L1) { sel = (sel >= PAGE_ROWS) ? (sel - PAGE_ROWS) : 0; dirty = 1; }
            if (pressed & PAD_R1) { sel = (sel + PAGE_ROWS < count) ? (sel + PAGE_ROWS) : (count - 1); dirty = 1; }
            if (pressed & PAD_CROSS) {
                const struct osd_dir_entry *e = &entries[sel];
                char target[DISC_PATH_SIZE];
                int n = snprintf(target, sizeof target, "%s%s%s", dir,
                                 strlen(dir) == root_len ? "" : "/", e->name);
                if (n > 0 && (size_t)n < sizeof target) {
                    if (e->is_dir) {
                        if (osd_load_dir(target, &entries, &count) == 0) {
                            strcpy(dir, target);
                            sel = 0;
                            dirty = 1;
                        }
                    } else {
                        strcpy(chosen, target);
                        picked = 1;
                        break;
                    }
                }
            }
        }
    }

    free(entries);
    return picked;
}

static int run_osd_playlist_swap(uint32_t *rev, char chosen[DISC_PATH_SIZE])
{
    if (active_playlist.count <= 1)
        return run_osd_swap_browser(rev, chosen);

    const int browse_row = active_playlist.count;
    const int total_rows = active_playlist.count + 1;
    int sel = (active_playlist_index >= 0 && active_playlist_index + 1 < active_playlist.count)
                  ? (active_playlist_index + 1)
                  : 0;
    unsigned prev = osd_poll_held();
    int dirty = 1;

    for (;;) {
        if (dirty) {
            struct osd_view v;
            memset(&v, 0, sizeof v);
            v.active = 1;
            v.revision = ++(*rev);
            strcpy(v.title, "Swap Disc");
            osd_copy_text(v.subtitle, sizeof v.subtitle, NULL, path_basename(launch_target_path));
            for (int i = 0; i < active_playlist.count && i < OSD_MAX_ROWS - 1; ++i) {
                char prefix[20];
                snprintf(prefix, sizeof prefix, "%sDisc %d: ",
                         (i == active_playlist_index) ? "* " : "  ", i + 1);
                osd_copy_text(v.rows[i], sizeof v.rows[i], prefix,
                              path_basename(active_playlist.paths[i]));
                v.row_count++;
            }
            strcpy(v.rows[v.row_count], "  Browse files...");
            v.row_count++;
            v.selected = sel;
            strcpy(v.footer, "X:Swap  O:Back");
            scanout_set_osd(&v);
            scanout_present_osd_frame();
            dirty = 0;
        }

        usleep(16000);
        unsigned held = osd_poll_held();
        unsigned pressed = held & ~prev;
        prev = held;
        if (!pressed) continue;

        if (pressed & PAD_CIRCLE)
            return 0;
        if (pressed & PAD_UP) {
            sel = (sel > 0) ? (sel - 1) : (total_rows - 1);
            dirty = 1;
        } else if (pressed & PAD_DOWN) {
            sel = (sel + 1 < total_rows) ? (sel + 1) : 0;
            dirty = 1;
        } else if (pressed & PAD_CROSS) {
            if (sel == browse_row)
                return run_osd_swap_browser(rev, chosen);
            strcpy(chosen, active_playlist.paths[sel]);
            return 1;
        }
    }
}

static void run_osd_menu(void)
{
    static uint32_t osd_rev = 1u;
    enum run_phase prev_phase = phase;
    phase = RUN_OSD;

    Joystick_SilenceRumble();
    if (audio_ready)
        SPU_SetHostMute(1);
    osd_wait_release(REPORT_CHORD);

    enum {
        ITEM_RESUME = 0,
        ITEM_SWAP,
        ITEM_PAD,
        ITEM_VIDEO,
        ITEM_RES,
        ITEM_ASPECT,
        ITEM_FILTER,
        ITEM_DITHER,
        ITEM_HUD,
        ITEM_SAVE_CFG,
        ITEM_RESET,
#if GAME_DISC_PICKER
        ITEM_SWITCH,
#endif
        ITEM_EXIT_OPL,
        ITEM_COUNT,
    };

    int sel = ITEM_RESUME;
    unsigned prev = osd_poll_held();
    int dirty = 1;
    char note[OSD_LINE_MAX];
    note[0] = '\0';

    for (;;) {
        if (dirty) {
            struct osd_view v;
            memset(&v, 0, sizeof v);
            v.active = 1;
            v.revision = ++osd_rev;
#ifndef EMOTION_VERSION
#define EMOTION_VERSION "dev"
#endif
            osd_copy_text(v.title, sizeof v.title, "EmotionPSX ", EMOTION_VERSION);
            osd_copy_text(v.subtitle, sizeof v.subtitle, NULL,
                          path_basename(active_disc_path[0] ? active_disc_path : first_disc_path));
            static const char *const pad_names[] = {"DualShock", "Analog", "Digital"};
            unsigned pmode = (unsigned)SIO_GetPadProfile(0);
            if (pmode > 2u) pmode = 0u;
            strcpy(v.rows[ITEM_RESUME], "Resume Game");
            strcpy(v.rows[ITEM_SWAP], "Swap Disc...");
            snprintf(v.rows[ITEM_PAD], sizeof v.rows[ITEM_PAD], "Controller: %s", pad_names[pmode]);
            snprintf(v.rows[ITEM_VIDEO], sizeof v.rows[ITEM_VIDEO], "Video Mode: %s",
                     scanout_progressive ? "480p" : "480i");
            snprintf(v.rows[ITEM_RES], sizeof v.rows[ITEM_RES], "Resolution: %s",
                     gs_hires_enabled ? "2x" : "1x");
            snprintf(v.rows[ITEM_ASPECT], sizeof v.rows[ITEM_ASPECT], "Aspect: %s",
                     gte_widescreen ? "16:9" : "4:3");
            snprintf(v.rows[ITEM_FILTER], sizeof v.rows[ITEM_FILTER], "Filter: %s",
                     scanout_filter ? "Smooth" : "Sharp");
            snprintf(v.rows[ITEM_DITHER], sizeof v.rows[ITEM_DITHER], "Dither: %s",
                     gs_dither_override ? "Off" : "Native");
            snprintf(v.rows[ITEM_HUD], sizeof v.rows[ITEM_HUD], "FPS HUD: %s",
                     scanout_hud_enabled ? "On" : "Off");
            strcpy(v.rows[ITEM_SAVE_CFG], "Save Game Settings");
            strcpy(v.rows[ITEM_RESET], "Reset PS1");
#if GAME_DISC_PICKER
            strcpy(v.rows[ITEM_SWITCH], "Switch Game");
#endif
            strcpy(v.rows[ITEM_EXIT_OPL], "Exit to OPL");
            v.row_count = ITEM_COUNT;
            v.selected = sel;
            if (note[0]) {
                osd_copy_text(v.status, sizeof v.status, NULL, note);
            } else if (psx_config.mcd1_path[0]) {
                osd_copy_text(v.status, sizeof v.status, "VMC: ", path_basename(psx_config.mcd1_path));
            }
            strcpy(v.footer, "X:Select  O:Resume");
            scanout_set_osd(&v);
            scanout_present_osd_frame();
            dirty = 0;
        }

        usleep(16000);
        unsigned held = osd_poll_held();
        unsigned pressed = held & ~prev;
        prev = held;
        if (!pressed) continue;

        if ((pressed & PAD_CIRCLE) || ((held & REPORT_CHORD) == REPORT_CHORD)) {
            break;
        }
        if ((pressed & PAD_UP)) {
            sel = (sel > 0) ? (sel - 1) : (ITEM_COUNT - 1);
            dirty = 1;
        } else if ((pressed & PAD_DOWN)) {
            sel = (sel + 1 < ITEM_COUNT) ? (sel + 1) : 0;
            dirty = 1;
        } else if (pressed & PAD_CROSS) {
            if (sel == ITEM_RESUME) {
                break;
            } else if (sel == ITEM_SWAP) {
                char chosen[DISC_PATH_SIZE];
                if (run_osd_playlist_swap(&osd_rev, chosen)) {
                    if (active_disc_path[0])
                        strcpy(first_disc_path, active_disc_path);
                    strcpy(next_disc_path, chosen);
                    alternate_disc = 0;
                    swap_requested = 1;
                    break;
                }
                prev = osd_poll_held();
                dirty = 1;
            } else if (sel == ITEM_PAD) {
                enum psx_pad_profile next_p = (enum psx_pad_profile)(((unsigned)SIO_GetPadProfile(0) + 1u) % 3u);
                SIO_SetPadProfile(0, next_p);
                SIO_SetPadProfile(1, next_p);
                dirty = 1;
            } else if (sel == ITEM_VIDEO) {
                scanout_set_progressive(!scanout_progressive);
                note[0] = '\0';
                dirty = 1;
            } else if (sel == ITEM_RES) {
                gpu_set_hires(!gs_hires_enabled);
                note[0] = '\0';
                dirty = 1;
            } else if (sel == ITEM_ASPECT) {
                GTE_SetWidescreen(!gte_widescreen);
                note[0] = '\0';
                dirty = 1;
            } else if (sel == ITEM_FILTER) {
                scanout_set_filter(!scanout_filter);
                note[0] = '\0';
                dirty = 1;
            } else if (sel == ITEM_DITHER) {
                gpu_set_dither_override(!gs_dither_override);
                note[0] = '\0';
                dirty = 1;
            } else if (sel == ITEM_HUD) {
                scanout_set_hud_enabled(!scanout_hud_enabled);
                note[0] = '\0';
                dirty = 1;
            } else if (sel == ITEM_SAVE_CFG) {
                if (save_per_game_cfg() == 0)
                    osd_copy_text(note, sizeof note, "Saved ", path_basename(active_cfg_path));
                else
                    osd_copy_text(note, sizeof note, NULL, "Save failed");
                dirty = 1;
            } else if (sel == ITEM_RESET) {
                runner_action = RUNNER_ACTION_RESET;
                emu_exit_requested = 1;
                break;
#if GAME_DISC_PICKER
            } else if (sel == ITEM_SWITCH) {
                runner_action = RUNNER_ACTION_PICKER;
                emu_exit_requested = 1;
                break;
#endif
            } else if (sel == ITEM_EXIT_OPL) {
                runner_action = RUNNER_ACTION_EXIT_OPL;
                emu_exit_requested = 1;
                break;
            }
        }
    }

    osd_wait_release(PAD_CROSS | PAD_CIRCLE | REPORT_CHORD);
    scanout_set_osd(NULL);
    if (!emu_exit_requested) {
        present_packed_scanout();
        if (audio_ready)
            SPU_SetHostMute(0);
    }
    osd_held = 0;
    swap_held = 0;
    last_ticks = cpu_ticks();
    phase = prev_phase;
}

static void setup_auto_vmc(const char *disc_path)
{
    strcpy(psx_config.mcd1_path, GAME_CARD1_PATH);
    strcpy(psx_config.mcd2_path, GAME_CARD2_PATH);
    if (launch_cfg.card1_path[0])
        strcpy(psx_config.mcd1_path, launch_cfg.card1_path);
    if (launch_cfg.card2_path[0])
        strcpy(psx_config.mcd2_path, launch_cfg.card2_path);

    char boot_path[256];
    boot_path[0] = '\0';
    if (ISO_Open(disc_path) == 0) {
        if (ISOFS_Init() == 0)
            (void)ISOFS_ReadBootPath(boot_path, sizeof boot_path);
        ISO_Close();
    }
    launch_args_extract_serial(boot_path, disc_path, active_disc_serial);

    if (GAME_HOST || psx_config.mcd1_path[0] || !launch_cfg.auto_vmc || GAME_CARD1_MODE)
        return;

    const char *dev = GAME_EXFAT ? "mass0:" : "pfs0:";
    char vmc_dir[32];
    snprintf(vmc_dir, sizeof vmc_dir, "%s/VMC", dev);
    (void)fileXioMkdir(vmc_dir, 0777);
    (void)launch_args_format_auto_vmc(dev, active_disc_serial, psx_config.mcd1_path);
}

static void exit_to_return_elf(const char *elf_path)
{
    phase = RUN_REPORT;
    scanout_set_osd(NULL);
    scanout_sync_stop();
    if (audio_ready) {
        SPU_SetHostMute(1);
        SPU_Shutdown();
        audio_ready = 0;
    }
    ISO_Close();
    GPU_FlushSync();
    jit_store_window_close();
    Joystick_Shutdown();

    if (elf_path && elf_path[0]) {
        if (strncmp(elf_path, "mc0:", 4) == 0 || strncmp(elf_path, "mc1:", 4) == 0) {
            if (SifIopReset(NULL, 0)) {
                for (unsigned w = 0; w < 250 && !SifIopSync(); ++w)
                    usleep(20000);
            }
            sceSifInitRpc(0);
            SifLoadFileInit();
            sbv_patch_disable_prefix_check();
            SifLoadModule("rom0:SIO2MAN", 0, NULL);
            SifLoadModule("rom0:MCMAN", 0, NULL);
            LoadELFFromFile(elf_path, 0, NULL);
        } else {
            sbv_patch_disable_prefix_check();
            LoadELFFromFile(elf_path, 0, NULL);
        }
    }
    Exit(0);
}
#endif

void runner_on_vblank(void)
{
    phase = RUN_VBLANK;
    enum cost scope = profile_switch(COST_SCANOUT);
    present_packed_scanout();
    profile_switch(scope);
    if (GAME_PAD) poll_bench_buttons();
#if GAME_OSD
    if (osd_requested) {
        osd_requested = 0;
        run_osd_menu();
        if (emu_exit_requested)
            return;
    }
#endif
    if (next_disc_path[0]) update_disc();
#ifdef GAME_CD_TRACE_BASE
    if (trace_reads) {
        for (unsigned i = 0; i < sizeof trace_watch / sizeof *trace_watch; ++i) {
            const uint32_t value = guest_memory_word(trace_watch[i]);
            if (value > trace_peak[i])
                trace_peak[i] = value;
        }
    }
#endif
    phase = RUN_GUEST;
#if GAME_FIELD_COSTS
    /* Charge the initial queue query to warmup, outside the ranked fields. */
    if (fields + 1 == GAME_PACING_AFTER)
        pacing_queue_valid = audio_ready && read_queue_stats(&pacing_output_blocks, &pacing_underrun_blocks);
#endif
    unsigned now = cpu_ticks();
    const unsigned interval = now - last_ticks;
    if (fields++) {
        elapsed_ticks += interval;
#if GAME_USB_TRACE
        usb_trace_field(fields, interval, cpu.pc);
        trace_device_state(fields, interval);
        CDROM_TraceField(fields);
#endif
#if GAME_FPS_HUD || GAME_OSD
        scanout_sample_frametime(interval);
#endif
    }
    last_ticks = now;
#if GAME_PACING_AFTER
    if (fields == GAME_PACING_AFTER) {
        pacing_start_ticks = elapsed_ticks;
        pacing_guest_start = global_cycles;
#if !GAME_FIELD_COSTS
        pacing_refills = store_window_refills;
        pacing_load_faults = jit_load_window_faults;
        pacing_queue_valid = audio_ready && read_queue_stats(&pacing_output_blocks, &pacing_underrun_blocks);
#endif
    } else if (fields > GAME_PACING_AFTER) {
#if GAME_FIELD_COSTS
        sample_field_cost(now, interval, pacing_count++);
#else
        pacing_intervals[pacing_count++] = interval;
#endif
        pacing_late += interval > GAME_PACING_TARGET_TICKS;
    }
#endif
    if (!report_requested && (!GAME_FIELDS || fields < GAME_FIELDS)) {
        if (GAME_PROFILE_AFTER && fields == GAME_PROFILE_AFTER) {
            profile_start_ticks = elapsed_ticks;
            {
                profile_refills = store_window_refills;
                profile_load_faults = jit_load_window_faults;
                profile_store_faults = jit_store_window_faults;
            }
            ee_profile_active = 1;
        }
        return;
    }
    if (GAME_PROFILE_AFTER) {
        profile_switch(COST_COUNT);
        ee_profile_active = 0;
    }
#if GAME_PACING_AFTER
    unsigned blocks, underruns;
    if (pacing_queue_valid && read_queue_stats(&blocks, &underruns)) {
        pacing_output_blocks = blocks - pacing_output_blocks;
        pacing_underrun_blocks = underruns - pacing_underrun_blocks;
    } else {
        pacing_queue_valid = 0;
    }
#endif
    if (audio_ready) SPU_FlushAudio();
    GPU_FlushSync();
#if GAME_HOST
    puts("EE3SNAP");
    fflush(stdout);
#endif
    usleep(900000);
    phase = RUN_REPORT;
#if GAME_USB_TRACE
    trace_virtual_cards(1);
#endif
    show_result("EE3RESULT");
#if GAME_USB_TRACE
    usb_trace_finish(fields);
#endif
    jit_store_window_close();
    SleepThread();
}

extern const unsigned char bench_iomanx[], bench_iomanx_end[], bench_filexio[], bench_filexio_end[];
extern const unsigned char bench_dev9[], bench_dev9_end[], bench_atad[], bench_atad_end[];
extern const unsigned char bench_hdd[], bench_hdd_end[], bench_pfs[], bench_pfs_end[];

extern const unsigned char bench_bdm[], bench_bdm_end[], bench_fatfs[], bench_fatfs_end[];

static int start_clean_iop(void)
{
    static const struct { const unsigned char *start, *end; } drivers[] = {
        {bench_iomanx, bench_iomanx_end}, {bench_filexio, bench_filexio_end},
        {bench_dev9, bench_dev9_end},
#if GAME_EXFAT
        {bench_bdm, bench_bdm_end}, {bench_fatfs, bench_fatfs_end}, {bench_atad, bench_atad_end},
#else
        {bench_atad, bench_atad_end},
        {bench_hdd, bench_hdd_end}, {bench_pfs, bench_pfs_end},
#endif
    };
    draw_report("EE3IOPRESET");
    if (!SifIopReset(NULL, 0))
        return -1;
    for (unsigned wait = 0; wait < 250 && !SifIopSync(); ++wait)
        usleep(20000);
    if (!SifIopSync())
        return -1;
    draw_report("EE3IOPHEAP");
    sceSifInitRpc(0);
    if (SifInitIopHeap() < 0 || sbv_patch_enable_lmb() < 0)
        return -1;
    for (unsigned i = 0; i < sizeof drivers / sizeof drivers[0]; ++i) {
        char progress[24];
        snprintf(progress, sizeof progress, "EE3IOPDRIVER %X", i);
        draw_report(progress);
        int status = -1;
        int result = SifExecModuleBuffer((void *)drivers[i].start, drivers[i].end - drivers[i].start,
                                         0, NULL, &status);
        if (result < 0 || status < 0 || status == 1) /* MODULE_NO_RESIDENT_END */
            return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    jit_inline_scratchpad = 1;
    init_scr();
    draw_report("EE3START");
    puts("EE3START");
    sceSifInitRpc(0);

#if GAME_OSD
    launch_args_init(&launch_cfg);
    launch_args_parse(&launch_cfg, argc, argv, active_storage_device());
    apply_launch_overrides();
#else
    (void)argc;
    (void)argv;
    GTE_SetWidescreen(GAME_WIDESCREEN);
#endif

    int mount_ready = GAME_HOST;
    if (!GAME_HOST && (!GAME_CLEAN_IOP || start_clean_iop() == 0)) {
        draw_report("EE3MOUNT");
#if GAME_EXFAT
        mount_ready = fileXioInit() >= 0;
#else
        mount_ready = mount_game_hdd(GAME_PARTITION, GAME_WRITABLE_PFS ? FIO_MT_RDWR : FIO_MT_RDONLY) == 0;
#endif
    }

#if GAME_OSD
    if (mount_ready) {
        int watchdog_started = 0;
#if GAME_DISC_PICKER
        int need_picker = (launch_cfg.disc_path[0] == '\0');
#endif
        strcpy(launch_target_path, launch_cfg.disc_path[0] ? launch_cfg.disc_path : first_disc_path);
        if (launch_cfg.disc_path[0])
            next_disc_path[0] = '\0';
        if (GAME_PAD || GAME_DISC_PICKER)
            Joystick_Init();

        for (;;) {
#if GAME_DISC_PICKER
            if (need_picker) {
                init_scr();
                int pick_rc = ((int)pad_open_result > 0)
                    ? pick_discs(GAME_PATH, "PS1", launch_target_path, next_disc_path)
                    : PICK_ERROR;
                if (pick_rc == PICK_EXIT_OPL)
                    exit_to_return_elf(launch_cfg.return_elf);
                if (pick_rc != PICK_OK)
                    break;
                launch_cfg.disc_index = 1;
                need_picker = 0;
            }
#endif
            int fd = open(launch_target_path, O_RDONLY);
#if GAME_EXFAT
            /* BDM enumerates partitions asynchronously after ata_bd starts. */
            for (unsigned i = 0; fd < 0 && i < 50; ++i) {
                usleep(100000);
                fd = open(launch_target_path, O_RDONLY);
            }
#endif
            if (fd < 0)
                break;
            close(fd);

            memset(&active_playlist, 0, sizeof active_playlist);
            active_playlist_index = -1;
            const char *vmc_anchor_disc = launch_target_path;
            if (launch_args_is_m3u(launch_target_path)) {
                const char *dev = GAME_EXFAT ? "mass0:" : "pfs0:";
                if (launch_args_load_m3u(launch_target_path, dev, &active_playlist) != 0 ||
                    active_playlist.count <= 0)
                    break;
                int idx = launch_cfg.disc_index - 1;
                if (idx < 0) idx = 0;
                if (idx >= active_playlist.count) idx = active_playlist.count - 1;
                active_playlist_index = idx;
                strcpy(first_disc_path, active_playlist.paths[idx]);
                vmc_anchor_disc = active_playlist.paths[0];
                if (active_playlist.count > 1)
                    strcpy(next_disc_path, active_playlist.paths[(idx + 1) % active_playlist.count]);
            } else {
                strcpy(first_disc_path, launch_target_path);
                vmc_anchor_disc = first_disc_path;
            }
            strcpy(active_disc_path, first_disc_path);
            strcpy(psx_exe_filename_buf, first_disc_path);

#if GAME_USB_TRACE
            if (!trace_connected) {
                trace_connected = usb_trace_start();
                draw_report(trace_connected ? "EE3USBON" : "EE3USBOFF");
                usb_trace_text(0, "HDD mounted; starting guest");
            }
#if GAME_DISC_PICKER
            usb_trace_text(0, first_disc_path);
            if (next_disc_path[0]) usb_trace_text(0, next_disc_path);
#endif
#endif
            draw_report("EE3HDD");
            puts("EE3HDD");
            psx_config.audio_enabled = GAME_AUDIO;
            phase = RUN_AUDIO_INIT;
            if (GAME_FIELDS > 0 && !watchdog_started) {
                if (start_watchdog() < 0)
                    break;
                watchdog_started = 1;
            }
            draw_report("EE3AUDIOINIT");
            SPU_Init();
            audio_ready = SPU_IsInitialized();
            setup_auto_vmc(vmc_anchor_disc);
            load_per_game_cfg();
#if GAME_USB_TRACE
            trace_virtual_cards(0);
#endif
#if GAME_PHYSICAL_CARDS
            if (!physical_cards_ready && (physical_cards_ready = ps2_card_start() == 0)) {
                const unsigned modes[] = {GAME_CARD1_MODE, GAME_CARD2_MODE};
                for (unsigned slot = 0; slot < 2; ++slot)
                    if (modes[slot])
                        MCD_SetBackend(slot, modes[slot] == 2 ? &ps2_card_writable : &ps2_card_read_only);
            }
#endif
            runner_action = RUNNER_ACTION_NONE;
            emu_exit_requested = 0;
            swap_close_at = 0;
            swap_requested = 0;
            alternate_disc = 0;
            osd_requested = 0;
            fields = 0;
            last_ticks = cpu_ticks();
            phase = RUN_GUEST;
            draw_report("EE3GUESTINIT");
            if (scanout_sync_start() < 0) {
                draw_report("EE3FAIL");
                SleepThread();
            }
            Emotion_Init();

            scanout_sync_stop();
            Joystick_SilenceRumble();
            if (audio_ready)
                SPU_SetHostMute(1);
            ISO_Close();
            jit_store_window_close();
            Shutdown_Dynarec();

            if (runner_action == RUNNER_ACTION_EXIT_OPL)
                exit_to_return_elf(launch_cfg.return_elf);
            if (runner_action == RUNNER_ACTION_RESET)
                continue;
#if GAME_DISC_PICKER
            if (runner_action == RUNNER_ACTION_PICKER) {
                need_picker = 1;
                launch_cfg.disc_path[0] = '\0';
                continue;
            }
#endif
            break;
        }
    }
#else
#if GAME_DISC_PICKER
    if (mount_ready) {
        Joystick_Init();
        mount_ready = (int)pad_open_result > 0 &&
                      pick_discs(GAME_PATH, "PS1", first_disc_path, next_disc_path) == PICK_OK;
        if (mount_ready) strcpy(psx_exe_filename_buf, first_disc_path);
    }
#endif
    if (mount_ready) {
        int fd = open(first_disc_path, O_RDONLY);
#if GAME_EXFAT
        /* BDM enumerates partitions asynchronously after ata_bd starts. */
        for (unsigned i = 0; fd < 0 && i < 50; ++i) {
            usleep(100000);
            fd = open(first_disc_path, O_RDONLY);
        }
#endif
        if (fd >= 0) {
            close(fd);
#if GAME_USB_TRACE
            trace_connected = usb_trace_start();
            draw_report(trace_connected ? "EE3USBON" : "EE3USBOFF");
            usb_trace_text(0, "HDD mounted; starting guest");
#if GAME_DISC_PICKER
            usb_trace_text(0, first_disc_path);
            if (next_disc_path[0]) usb_trace_text(0, next_disc_path);
#endif
#endif
            draw_report("EE3HDD");
            puts("EE3HDD");
            psx_config.audio_enabled = GAME_AUDIO;
            phase = RUN_AUDIO_INIT;
            if (start_watchdog() >= 0) {
                draw_report("EE3AUDIOINIT");
                SPU_Init();
                audio_ready = SPU_IsInitialized();
                phase = RUN_PAD_INIT;
                if (GAME_PAD && !GAME_DISC_PICKER) {
                    draw_report("EE3PADINIT");
                    Joystick_Init();
                }
                strcpy(psx_config.mcd1_path, GAME_CARD1_PATH);
                strcpy(psx_config.mcd2_path, GAME_CARD2_PATH);
#if GAME_USB_TRACE
                trace_virtual_cards(0);
#endif
#if GAME_PHYSICAL_CARDS
                if ((physical_cards_ready = ps2_card_start() == 0)) {
                    const unsigned modes[] = {GAME_CARD1_MODE, GAME_CARD2_MODE};
                    for (unsigned slot = 0; slot < 2; ++slot)
                        if (modes[slot])
                            MCD_SetBackend(slot, modes[slot] == 2 ? &ps2_card_writable : &ps2_card_read_only);
                }
#endif
                phase = RUN_GUEST;
                draw_report("EE3GUESTINIT");
                if (scanout_sync_start() < 0) {
                    draw_report("EE3FAIL");
                    SleepThread();
                }
                Emotion_Init();
            }
        }
    }
#endif
    init_scr();
    jit_store_window_close();
#if GAME_DISC_PICKER
    scr_printf("EmotionPSX could not start the disc library.\n");
#endif
    draw_report("EE3FAIL");
    puts("EE3FAIL");
    SleepThread();
    return 1;
}
