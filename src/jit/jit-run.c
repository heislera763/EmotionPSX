/*
 * jit-run.c - Clean-room PS2 EE JIT trampolines, dispatch loop, and scheduler
 */
#include "jit.h"
#include "config.h"
#include "ee-counter-wait.h"
#include "ee-profile.h"
#include "gpu.h"
#include "interpreter.h"
#include "jit-publish.h"
#include "loader.h"
#include "psx_dma.h"
#include "psx_raster.h"
#include "psx_timing.h"
#include "spu.h"
#include "store-window.h"
#include <kernel.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>

enum { HBLANK_BATCH_SIZE = 32, RUN_RES_NORMAL = 0, RUN_RES_BREAK = 1 };

#ifdef EE_GAME_RUNNER
#include "launch-config.h"
#endif

/* ================================================================
 *  Global Pinning Table & Runtime State
 * ================================================================ */
const uint8_t jit_pinned_ee[32] = {
    [2]  = EE_T0,  /* $v0 -> $t0 */
    [3]  = EE_T1,  /* $v1 -> $t1 */
    [4]  = EE_T2,  /* $a0 -> $t2 */
    [5]  = EE_T3,  /* $a1 -> $t3 */
    [6]  = EE_T4,  /* $a2 -> $t4 */
    [7]  = EE_T5,  /* $a3 -> $t5 */
    [8]  = EE_T6,  /* $t0 -> $t6 */
    [9]  = EE_T7,  /* $t1 -> $t7 */
    [16] = EE_S7,  /* $s0 -> $s7 */
    [17] = EE_FP,  /* $s1 -> $fp */
    [18] = EE_GP,  /* $s2 -> $gp */
    [28] = EE_S6,  /* $gp -> $s6 */
    [29] = EE_S4,  /* $sp -> $s4 */
    [31] = EE_S5,  /* $ra -> $s5 */
};

const JitPinPair jit_pinned_list[JIT_PINNED_COUNT] = {
    {2, EE_T0}, {3, EE_T1}, {4, EE_T2}, {5, EE_T3},
    {6, EE_T4}, {7, EE_T5}, {8, EE_T6}, {9, EE_T7},
    {16, EE_S7}, {17, EE_FP}, {18, EE_GP},
    {28, EE_S6}, {29, EE_S4}, {31, EE_S5},
};

uint32_t *jit_enter_trampoline_addr;
uint32_t *jit_abort_trampoline_addr;
uint32_t *jit_call_c_trampoline_addr;
uint32_t *jit_call_c_lite_trampoline_addr;
uint32_t *jit_jr_dispatch_addr;
uint32_t *jit_load_chain_dispatch_addr;
uint32_t *jit_memory_entry_addr;

uint32_t jit_register_branch_condition = 1;
uint64_t hblank_frame_start_cycle;
uint64_t hblank_slip_cycles, max_hblank_slip;
uint32_t hblank_slips, jit_negative_cycle_deltas;
int binary_loaded;

static uint32_t hblank_scanline;
static uint32_t raster_field_lines;
static uint32_t raster_pal_mode, raster_interlace, raster_odd_field;
static PsxRasterClock raster_clock;
static uint64_t hblank_ideal_deadline;
static uint32_t idle_skip_pc;
static uint32_t idle_skip_count;

/* 4-entry hot block micro-cache for fast C-side dispatch */
enum { MICRO_CACHE_SIZE = 4, MICRO_CACHE_MASK = MICRO_CACHE_SIZE - 1 };
static struct {
    uint32_t pc;
    BlockEntry *be;
} micro_cache[MICRO_CACHE_SIZE];

void micro_cache_flush(void)
{
    for (unsigned i = 0; i < MICRO_CACHE_SIZE; ++i) {
        micro_cache[i].pc = UINT32_MAX;
        micro_cache[i].be = NULL;
    }
}

void dynarec_print_stats(void) {}

/* ================================================================
 *  Runtime C Helpers Invoked from Compiled Code
 * ================================================================ */
int jit_mtc0_sr_helper(uint32_t val)
{
    /* Toggling SR.IsC (bit 16) exits the compiled block cleanly so run_jit_chain
     * executes isolated-cache code (e.g. BIOS FlushCache) in the interpreter
     * while keeping the entire JIT code cache warm. */
    int isc_changed = ((val ^ cpu.cop0[PSX_COP0_SR]) & (1u << 16)) != 0;
    if (isc_changed)
        cpu.cycles_left = 0;
    cpu.cop0[PSX_COP0_SR] = val;
    cpu.irq_pending_fast = cpu.irq_pending & (val & 1u);
    return isc_changed;
}

int jit_bios_hle(uint32_t vec)
{
    uint32_t fn = cpu.regs[9];
    if (vec == 0xA0 && fn == 0x3C) {
        putchar((int)(cpu.regs[4] & 0xFFu));
        cpu.regs[2] = cpu.regs[4];
        cpu.pc = cpu.regs[31];
        return 1;
    }
    if (vec == 0xB0 && (fn == 0x3B || fn == 0x3D)) {
        putchar((int)(cpu.regs[4] & 0xFFu));
        cpu.regs[2] = (fn == 0x3B) ? cpu.regs[4] : 1u;
        cpu.pc = cpu.regs[31];
        return 1;
    }
    return 0;
}

/* ================================================================
 *  Shared Native R5900 Trampolines
 * ================================================================ */
static uint32_t *emit_imm32_buf(uint32_t *p, int reg, uint32_t val)
{
    *p++ = ee_lui(reg, (uint16_t)(val >> 16));
    if (val & 0xFFFFu)
        *p++ = ee_ori(reg, reg, (uint16_t)(val & 0xFFFFu));
    return p;
}

static void build_trampolines(void)
{
    uint32_t *p = code_buffer;

    /* 0. Null stub */
    *p++ = ee_jr(EE_RA);
    *p++ = ee_nop();

    /* 1. Entry trampoline: int32_t enter(R3000CPU *a0, uint8_t *a1, uint32_t *a2, int32_t a3) */
    jit_enter_trampoline_addr = p;
    *p++ = ee_addiu(EE_SP, EE_SP, -JIT_FRAME_BYTES);
    *p++ = ee_sw(EE_RA, 44, EE_SP);
    p = ee_emit_saved_regs(p, 0);
    *p++ = ee_move(JIT_REG_CPU, EE_A0);
    *p++ = ee_move(JIT_REG_RAM, EE_A1);
    *p++ = ee_move(JIT_REG_CYC, EE_A3);
    *p++ = ee_lui(JIT_REG_MASK, 0x1FFFu);
    *p++ = ee_ori(JIT_REG_MASK, JIT_REG_MASK, 0xFFFFu);
    for (unsigned i = 0; i < JIT_PINNED_COUNT; ++i)
        *p++ = ee_lw(jit_pinned_list[i].ee, CPU_REG(jit_pinned_list[i].psx), JIT_REG_CPU);
    *p++ = ee_jr(EE_A2);
    *p++ = ee_nop();

    /* 2. Abort / chain-exit trampoline */
    jit_abort_trampoline_addr = p;
    *p++ = ee_move(EE_V0, JIT_REG_CYC);
    for (unsigned i = 0; i < JIT_PINNED_COUNT; ++i)
        *p++ = ee_sw(jit_pinned_list[i].ee, CPU_REG(jit_pinned_list[i].psx), JIT_REG_CPU);
    p = ee_emit_saved_regs(p, 1);
    *p++ = ee_lw(EE_RA, 44, EE_SP);
    *p++ = ee_jr(EE_RA);
    *p++ = ee_addiu(EE_SP, EE_SP, JIT_FRAME_BYTES);

    /* 3. Full C-call trampoline (flushes and reloads all 14 pinned regs) */
    jit_call_c_trampoline_addr = p;
    for (unsigned i = 0; i < JIT_PINNED_COUNT; ++i)
        *p++ = ee_sw(jit_pinned_list[i].ee, CPU_REG(jit_pinned_list[i].psx), JIT_REG_CPU);
    *p++ = ee_addiu(EE_SP, EE_SP, -32);
    *p++ = ee_sw(EE_RA, 28, EE_SP);
    *p++ = ee_jalr(EE_T8);
    *p++ = ee_nop();
    *p++ = ee_lw(EE_RA, 28, EE_SP);
    *p++ = ee_addiu(EE_SP, EE_SP, 32);
    for (unsigned i = 0; i < JIT_PINNED_COUNT; ++i)
        *p++ = ee_lw(jit_pinned_list[i].ee, CPU_REG(jit_pinned_list[i].psx), JIT_REG_CPU);
    *p++ = ee_jr(EE_RA);
    *p++ = ee_nop();

    /* 4. Lite C-call trampoline (saves/restores caller-saved T0-T7 and A3 on stack) */
    jit_call_c_lite_trampoline_addr = p;
    for (unsigned i = 0; i < 7; ++i)
        *p++ = ee_sw(EE_T0 + i, (int16_t)(i * 4), EE_SP);
    *p++ = ee_sw(EE_T7, 76, EE_SP);
    *p++ = ee_sw(EE_A3, 80, EE_SP);
    *p++ = ee_addiu(EE_SP, EE_SP, -32);
    *p++ = ee_sw(EE_RA, 28, EE_SP);
    *p++ = ee_jalr(EE_T8);
    *p++ = ee_nop();
    *p++ = ee_lw(EE_RA, 28, EE_SP);
    *p++ = ee_addiu(EE_SP, EE_SP, 32);
    for (unsigned i = 0; i < 7; ++i)
        *p++ = ee_lw(EE_T0 + i, (int16_t)(i * 4), EE_SP);
    *p++ = ee_lw(EE_T7, 76, EE_SP);
    *p++ = ee_lw(EE_A3, 80, EE_SP);
    *p++ = ee_jr(EE_RA);
    *p++ = ee_nop();

    /* 5. JR/JALR 2-way hash dispatch trampoline (input: T8 = target PC, S2 already updated) */
    jit_jr_dispatch_addr = p;
    uint32_t *cyc_ok = p;
    *p++ = ee_bgtz(JIT_REG_CYC, 0);
    *p++ = ee_srl(EE_T9, EE_T8, 12); /* delay: precompute hash hi */
    *p++ = ee_j((uintptr_t)jit_abort_trampoline_addr);
    *p++ = ee_nop();

    ee_patch_branch(cyc_ok, p);
    *p++ = ee_srl(EE_AT, EE_T8, 2);
    *p++ = ee_xor(EE_T9, EE_T9, EE_AT);
    *p++ = ee_andi(EE_T9, EE_T9, JIT_HT_MASK);
    *p++ = ee_sll(EE_T9, EE_T9, 4);
    p = emit_imm32_buf(p, EE_AT, (uint32_t)(uintptr_t)&jit_ht[0]);
    *p++ = ee_addu(EE_T9, EE_T9, EE_AT);
    *p++ = ee_lw(EE_AT, 0, EE_T9);
    uint32_t *hit0 = p;
    *p++ = ee_beq(EE_AT, EE_T8, 0);
    *p++ = ee_lw(EE_AT, 8, EE_T9);   /* delay: way0.native */
    *p++ = ee_lw(EE_AT, 4, EE_T9);
    uint32_t *miss = p;
    *p++ = ee_bne(EE_AT, EE_T8, 0);
    *p++ = ee_lw(EE_AT, 12, EE_T9);  /* delay: way1.native */

    ee_patch_branch(hit0, p);
    *p++ = ee_jr(EE_AT);
    *p++ = ee_nop();

    ee_patch_branch(miss, p);
    *p++ = ee_j((uintptr_t)jit_abort_trampoline_addr);
    *p++ = ee_nop();

    /* 6. Load-delay chain dispatch trampoline
     * Inputs: T8=target_pc, A1=(1u<<reg), V0=load_delay_val (preserved).
     * Output: T9=native target (or 0 on miss/IRQ/stop/dependent). Clobbers T9, AT, A0. */
    jit_load_chain_dispatch_addr = p;
    *p++ = ee_lw(EE_AT, CPU_IRQ_PENDING_FAST, JIT_REG_CPU);
    uint32_t *lc_irq = p;
    *p++ = ee_bne(EE_AT, EE_ZERO, 0);
    *p++ = ee_move(EE_T9, EE_ZERO);
    p = emit_imm32_buf(p, EE_AT, (uint32_t)(uintptr_t)&replay_stop_pc);
    *p++ = ee_lw(EE_AT, 0, EE_AT);
    uint32_t *lc_stop = p;
    *p++ = ee_beq(EE_AT, EE_T8, 0);
    *p++ = ee_srl(EE_T9, EE_T8, 12);
    *p++ = ee_srl(EE_AT, EE_T8, 2);
    *p++ = ee_xor(EE_T9, EE_T9, EE_AT);
    *p++ = ee_andi(EE_T9, EE_T9, JIT_HT_MASK);
    *p++ = ee_sll(EE_T9, EE_T9, 4);
    p = emit_imm32_buf(p, EE_AT, (uint32_t)(uintptr_t)&jit_ht[0]);
    *p++ = ee_addu(EE_T9, EE_T9, EE_AT);
    *p++ = ee_lw(EE_AT, 0, EE_T9);
    uint32_t *lc_hit0 = p;
    *p++ = ee_beq(EE_AT, EE_T8, 0);
    *p++ = ee_lw(EE_A0, 8, EE_T9);
    *p++ = ee_lw(EE_AT, 4, EE_T9);
    uint32_t *lc_miss = p;
    *p++ = ee_bne(EE_AT, EE_T8, 0);
    *p++ = ee_lw(EE_A0, 12, EE_T9);

    ee_patch_branch(lc_hit0, p);
    uint32_t *lc_null = p;
    *p++ = ee_beq(EE_A0, EE_ZERO, 0);
    *p++ = ee_move(EE_T9, EE_ZERO);
    *p++ = ee_lw(EE_AT, -4, EE_A0);
    *p++ = ee_and(EE_AT, EE_AT, EE_A1);
    *p++ = ee_movn(EE_T9, EE_A0, EE_AT);
    *p++ = ee_jr(EE_RA);
    *p++ = ee_nop();

    ee_patch_branch(lc_stop, p);
    ee_patch_branch(lc_miss, p);
    ee_patch_branch(lc_null, p);
    *p++ = ee_move(EE_T9, EE_ZERO);
    ee_patch_branch(lc_irq, p);
    *p++ = ee_jr(EE_RA);
    *p++ = ee_nop();

    /* 7. Shared MMIO memory helper trampoline (saves/restores T0-T7, A3, RA) */
    jit_memory_entry_addr = p;
    {
        uint32_t pbc = (uint32_t)(uintptr_t)&partial_block_cycles;
        uint32_t hi = (pbc + 0x8000u) >> 16;
        int16_t lo = (int16_t)(pbc & 0xFFFFu);
        *p++ = ee_addiu(EE_SP, EE_SP, -80);
        *p++ = ee_sw(EE_RA, 64, EE_SP);
        *p++ = ee_sw(EE_A3, 68, EE_SP);
        *p++ = ee_sw(EE_AT, CPU_CURRENT_PC, JIT_REG_CPU);
        *p++ = ee_lui(EE_AT, (uint16_t)hi);
        *p++ = ee_sw(EE_T9, lo, EE_AT);
        for (unsigned i = 0; i < 8; ++i)
            *p++ = ee_sw(EE_T0 + i, (int16_t)(32 + 4 * i), EE_SP);
        *p++ = ee_jalr(EE_T8);
        *p++ = ee_sw(JIT_REG_CYC, CPU_CYCLES_LEFT, JIT_REG_CPU);
        *p++ = ee_lw(JIT_REG_CYC, CPU_CYCLES_LEFT, JIT_REG_CPU);
        *p++ = ee_lw(EE_A3, 68, EE_SP);
        *p++ = ee_lw(EE_RA, 64, EE_SP);
        for (unsigned i = 0; i < 8; ++i)
            *p++ = ee_lw(EE_T0 + i, (int16_t)(32 + 4 * i), EE_SP);
        *p++ = ee_jr(EE_RA);
        *p++ = ee_addiu(EE_SP, EE_SP, 80);
    }

    if (p > code_buffer + JIT_BLOCK_START)
        printf("FATAL: JIT trampolines overflowed JIT_BLOCK_START (%u > %u)\n",
               (unsigned)(p - code_buffer), (unsigned)JIT_BLOCK_START);
}

void Shutdown_Dynarec(void)
{
    Free_PageTable();
    free(code_buffer);
    code_buffer = NULL;
    free(block_node_pool);
    block_node_pool = NULL;
    jit_reset_pending_links();
}

void Init_Dynarec(void)
{
    jit_reset_pending_links();
    jit_clear_deopts();

    code_buffer = (uint32_t *)memalign(64, CODE_BUFFER_SIZE);
    block_node_pool = (BlockEntry *)memalign(64, BLOCK_NODE_POOL_SIZE * sizeof(BlockEntry));
    if (!code_buffer || !block_node_pool) {
        printf("ERROR: Failed to allocate JIT buffers\n");
        return;
    }

    jit_load_window_reset(code_buffer);
    memset(code_buffer, 0, CODE_BUFFER_SIZE);
    memset(block_node_pool, 0, BLOCK_NODE_POOL_SIZE * sizeof(BlockEntry));
    memset(jit_l1_ram, 0, sizeof jit_l1_ram);
    memset(jit_l1_bios, 0, sizeof jit_l1_bios);
    memset(jit_page_gen, 0, sizeof jit_page_gen);
    for (unsigned i = 0; i < JIT_HT_SIZE; ++i) {
        jit_ht[i].psx_pc[0] = jit_empty_tag(i);
        jit_ht[i].psx_pc[1] = jit_empty_tag(i);
        jit_ht[i].native[0] = NULL;
        jit_ht[i].native[1] = NULL;
    }
    micro_cache_flush();
    block_node_pool_idx = 0;
    blocks_compiled = 0;

    build_trampolines();
    code_ptr = code_buffer + JIT_BLOCK_START;
    jit_flush_pending = 1;
    jit_sync_code();
}

/* ================================================================
 *  Interrupts, BIOS Handoff, and HBlank Raster Scheduler
 * ================================================================ */
void sync_hardware_and_interrupts(void)
{
    if (CheckInterrupts()) {
        cpu.cop0[PSX_COP0_CAUSE] |= (1u << 10);
        uint32_t sr = cpu.cop0[PSX_COP0_SR];
        if ((sr & 1u) && (sr & (1u << 10))) {
            if ((sr & (1u << 30)) && !(cpu.pc & 3u)) {
                const uint8_t *page = mem_lut[cpu.pc >> 16];
                if (page) {
                    uint32_t opcode;
                    memcpy(&opcode, page + (cpu.pc & 0xFFFFu), sizeof opcode);
                    if ((opcode >> 25) == 0x25u)
                        GTE_Execute(opcode, &cpu);
                }
            }
            if (cpu.load_commit_reg && cpu.load_commit_reg != cpu.load_delay_reg)
                cpu.regs[cpu.load_commit_reg] = cpu.load_commit_val;
            cpu.load_commit_reg = 0;
            if (cpu.load_delay_reg)
                cpu.regs[cpu.load_delay_reg] = cpu.load_delay_val;
            cpu.load_delay_reg = 0;
            PSX_Exception(0);
        }
    } else {
        cpu.cop0[PSX_COP0_CAUSE] &= ~(1u << 10);
        cpu.irq_pending = 0;
        cpu.irq_pending_fast = 0;
    }
}

static bool handle_bios_boot_hook(uint32_t pc)
{
    if (__builtin_expect(pc == 0x80030000u || (pc >= 0x001A45A0u && pc <= 0x001A4620u), 0)) {
        int ok = 0;
        if (psx_boot_mode == BOOT_MODE_ISO)
            ok = (Load_PSX_EXE_FromISO(&cpu) == 0);
        else if (psx_exe_filename && psx_exe_filename[0])
            ok = (Load_PSX_EXE(psx_exe_filename, &cpu) == 0);
        if (ok) {
            if (psx_boot_mode == BOOT_MODE_ISO &&
                memcmp(psx_bios + 0x78, "OpenBIOS", 8) == 0)
                CDROM_SetInterruptMask(0x1f);
            binary_loaded = 1;
            FlushCache(0);
            FlushCache(2);
            return true;
        }
        binary_loaded = 1;
    }
    return false;
}

static void raster_start_field(void)
{
    const unsigned interlace = disp_interlace;
    raster_odd_field = interlace && raster_interlace && !raster_odd_field;
    raster_interlace = interlace;
    raster_pal_mode = disp_pal;
    raster_field_lines = PSX_RasterFieldLines(raster_pal_mode, raster_interlace, raster_odd_field);
    Raster_BeginField(raster_clock, raster_pal_mode, raster_field_lines);
}

static void Sched_HBlank_Callback(int ticks_late)
{
    (void)ticks_late;
    uint32_t rem = raster_field_lines - hblank_scanline;
    uint32_t batch = (rem < HBLANK_BATCH_SIZE) ? rem : HBLANK_BATCH_SIZE;

    hblank_scanline += batch;
    SPU_CatchUp();

    if (hblank_scanline == raster_field_lines) {
        hblank_scanline = 0;
        hblank_frame_start_cycle = hblank_ideal_deadline;
        raster_start_field();
        GPU_VBlank();
        gpu_pending_vblank_flush = 1;
        SignalInterrupt(0);
        Timer_ScheduleAll();
        SPU_GenerateSamples();
    }

    uint32_t next_rem = raster_field_lines - hblank_scanline;
    uint32_t next_batch = (next_rem < HBLANK_BATCH_SIZE) ? next_rem : HBLANK_BATCH_SIZE;
    hblank_ideal_deadline = PSX_RasterAdvance(&raster_clock, raster_pal_mode, next_batch);

#ifdef EE_GAME_RUNNER
    if (GAME_TIMING && hblank_ideal_deadline < global_cycles) {
        uint64_t slip = global_cycles - hblank_ideal_deadline;
        hblank_slip_cycles += slip;
        if (slip > max_hblank_slip)
            max_hblank_slip = slip;
        ++hblank_slips;
    }
#endif
    Sched_Add(SCHED_EVENT_HBLANK, hblank_ideal_deadline, Sched_HBlank_Callback);
}

/* ================================================================
 *  Block Lookup, Compilation, and Chain Execution
 * ================================================================ */
uint32_t *dynarec_ensure_block(uint32_t pc, BlockEntry **out_be)
{
    unsigned mc = (pc >> 2) & MICRO_CACHE_MASK;
    if (__builtin_expect(micro_cache[mc].pc == pc, 1)) {
        BlockEntry *be = micro_cache[mc].be;
        if (__builtin_expect(be && be->native, 1)) {
            uint32_t h = jit_ht_hash(pc);
            if (jit_ht[h].psx_pc[0] != pc)
                jit_ht_add(pc, be->native);
            if (out_be) *out_be = be;
            return be->native;
        }
    }

    BlockEntry *be = lookup_block(pc);
    uint32_t *block = be ? be->native : NULL;
    if (block) {
        uint32_t h = jit_ht_hash(pc);
        if (jit_ht[h].psx_pc[0] != pc)
            jit_ht_add(pc, block);
    } else {
        block = compile_block(pc);
        if (block) {
            be = lookup_block(pc);
            jit_mark_code(block, (unsigned)((const uint8_t *)code_ptr - (const uint8_t *)block));
            jit_apply_pending_patches(pc, block);
            jit_ht_add(pc, block);
        }
    }

    if (block && be) {
        micro_cache[mc].pc = pc;
        micro_cache[mc].be = be;
    }
    if (out_be)
        *out_be = be;
    return block;
}

static bool commit_unobserved_load(uint32_t pc)
{
    uint32_t phys = pc & 0x1FFFFFFFu;
    if (phys == 0xA0u || phys == 0xB0u || phys == 0xC0u)
        return false;
    const uint8_t *page = mem_lut[pc >> 16];
    if (!page)
        return false;
    uint32_t opcode;
    memcpy(&opcode, page + (pc & 0xFFFFu), sizeof opcode);
    if (!jit_load_observer_independent(opcode, cpu.load_delay_reg))
        return false;
    cpu.regs[cpu.load_delay_reg] = cpu.load_delay_val;
    cpu.load_delay_reg = 0;
    return true;
}

static bool block_pages_clean(BlockEntry *be)
{
    for (unsigned i = 0; i < be->range_count; ++i) {
        uint32_t phys = psx_backing_address(be->ranges[i].psx_pc);
        if (phys < PSX_RAM_SIZE && be->ranges[i].page_gen != jit_get_page_gen(phys))
            return false;
    }
    return true;
}

static uint32_t hash_block_ranges(const BlockEntry *be)
{
    uint32_t h = 0;
    for (unsigned i = 0; i < be->range_count; ++i) {
        uint32_t *words = get_psx_code_ptr(be->ranges[i].psx_pc);
        if (!words)
            return ~be->code_hash;
        for (unsigned j = 0; j < be->ranges[i].words; ++j)
            h = (h << 5) + h + words[j];
    }
    return h;
}

int32_t jit_handle_deopt(R3000CPU *c, uint8_t *ram, int32_t remaining)
{
    for (unsigned tries = 0; tries < 64 && jit_deopt_pc != 0; ++tries) {
        uint32_t dpc = jit_deopt_pc;
        jit_deopt_pc = 0;
        jit_mark_deopted(dpc);
        if (c->pc != dpc)
            jit_mark_deopted(c->pc);

        uint32_t *old_native = NULL;
        BlockEntry *old = lookup_block(dpc);
        if (old && old->native) {
            old_native = old->native;
            jit_retire_block(old);
        }
        if (c->pc != dpc) {
            BlockEntry *old_cur = lookup_block(c->pc);
            if (old_cur && old_cur->native)
                jit_retire_block(old_cur);
        }

        /* Recompile dpc non-speculatively and forward old_native -> new_dpc so
         * direct links and cached C block pointers seamlessly execute safely! */
        uint32_t before_compiled = blocks_compiled;
        uint32_t *recompiled_dpc = dynarec_ensure_block(dpc, NULL);
        if (old_native && recompiled_dpc && blocks_compiled > before_compiled) {
            old_native[0] = ee_j((uintptr_t)recompiled_dpc);
            old_native[1] = ee_nop();
            jit_mark_code(old_native, 8);
        }

        /* Never execute past replay_stop_pc or an already-aborted/IRQ state! */
        if (c->pc == replay_stop_pc || c->block_aborted)
            break;

        uint32_t *blk = (c->pc == dpc) ? recompiled_dpc : dynarec_ensure_block(c->pc, NULL);
        if (!blk)
            break;
        jit_sync_code();
        typedef int32_t (*jit_enter_fn)(R3000CPU *, uint8_t *, uint32_t *, int32_t);
        remaining = ((jit_enter_fn)(uintptr_t)jit_enter_trampoline_addr)(c, ram, blk, remaining);
    }
    jit_deopt_pc = 0;
    return remaining;
}

int run_jit_chain(uint64_t deadline)
{
    uint32_t pc = cpu.pc;

    if (__builtin_expect(pc & 3u, 0)) {
        cpu.cop0[PSX_COP0_BADVADDR] = pc;
        PSX_Exception(4);
        return RUN_RES_NORMAL;
    }

    if (__builtin_expect(cpu.cop0[PSX_COP0_SR] & (1u << 16), 0)) {
        enum cost scope = profile_switch(COST_EXEC);
        run_interpreter_isc(deadline);
        profile_switch(scope);
        if (cpu.load_commit_reg) {
            if (cpu.load_commit_reg != cpu.load_delay_reg)
                cpu.regs[cpu.load_commit_reg] = cpu.load_commit_val;
            cpu.load_commit_reg = 0;
        }
        return RUN_RES_NORMAL;
    }

    if (__builtin_expect(cpu.load_delay_reg, 0) && !commit_unobserved_load(pc)) {
        enum cost scope = profile_switch(COST_EXEC);
        run_interpreter_chain(global_cycles + 1);
        profile_switch(scope);
        if (cpu.load_commit_reg) {
            if (cpu.load_commit_reg != cpu.load_delay_reg)
                cpu.regs[cpu.load_commit_reg] = cpu.load_commit_val;
            cpu.load_commit_reg = 0;
        }
        return RUN_RES_NORMAL;
    }

    BlockEntry *be = NULL;
    uint32_t *block = dynarec_ensure_block(pc, &be);

    if (block && be && __builtin_expect(!block_pages_clean(be), 0)) {
        if (hash_block_ranges(be) != be->code_hash) {
            jit_retire_block(be);
            block = dynarec_ensure_block(pc, &be);
        } else {
            for (unsigned i = 0; i < be->range_count; ++i)
                be->ranges[i].page_gen = jit_get_page_gen(psx_backing_address(be->ranges[i].psx_pc));
            be->page_gen = be->ranges[0].page_gen;
        }
    }

    if (!block) {
        cpu.pc = pc;
        PSX_Exception(6);
        return RUN_RES_NORMAL;
    }

    uint64_t idle_chain_cap = deadline;
    if (be && be->block_pattern >= EE_PURE_IDLE_PATTERN) {
        if (be->pure_idle_skip > 0) {
            be->pure_idle_skip--;
        } else if (be->pure_idle_cost != 0 && deadline <= global_cycles + be->pure_idle_cost) {
            /* Too close to deadline for one full idle cycle */
        } else if (ee_batch_pure_idle_cycle(deadline, &idle_chain_cap)) {
            be->block_pattern = EE_PURE_IDLE_CONFIRMED;
            be->pure_idle_cost = (ee_pure_idle_last_cost <= 0xFFFFu)
                               ? (uint16_t)ee_pure_idle_last_cost : 0xFFFFu;
            be->pure_idle_skip = 0;
            if (deadline > sched_cached_earliest)
                deadline = sched_cached_earliest;
        } else if (idle_chain_cap == deadline && be->block_pattern == EE_PURE_IDLE_PATTERN) {
            be->pure_idle_skip = 255;
        }
        if (idle_chain_cap < deadline && idle_chain_cap > global_cycles)
            deadline = idle_chain_cap;
    }

    int32_t cycles_left = (int32_t)(deadline - global_cycles);
    if (cycles_left < 0)
        cycles_left = 0;

    cpu.initial_cycles_left = cycles_left;
    cpu.cycles_left = cycles_left;
    cpu.cycles_left_correction = 0;
    jit_sync_code();

#if defined(EE_GAME_RUNNER) && GAME_CHAIN_PROFILE
    int profile_chain = ee_profile_active;
    int event = sched_earliest_id;
#endif
    jit_chain_origin_cycle = global_cycles + (uint64_t)(uint32_t)cycles_left;
    psx_block_exception = 1;
    enum cost scope = profile_switch(COST_EXEC);
    int32_t remaining = jit_call_block(block, &cpu, psx_ram, psx_bios, cycles_left);
    profile_switch(scope);
    psx_block_exception = 0;
    jit_chain_origin_cycle = 0;

#if defined(EE_GAME_RUNNER) && GAME_CHAIN_PROFILE
    int aborted = cpu.block_aborted;
#endif
    if (__builtin_expect(cpu.block_aborted, 0)) {
        cpu.pc = psx_abort_pc;
        cpu.block_aborted = 0;
    }

#ifdef EE_GAME_RUNNER
    if (GAME_TIMING && remaining > cycles_left)
        ++jit_negative_cycle_deltas;
#endif

    uint32_t cycles_taken = (uint32_t)(cycles_left - remaining);
    if (cpu.cycles_left_correction > 0) {
        if ((uint32_t)cpu.cycles_left_correction < cycles_taken)
            cycles_taken -= (uint32_t)cpu.cycles_left_correction;
        else
            cycles_taken = 1;
    }
    if (cycles_taken == 0)
        cycles_taken = 8;

#if defined(EE_GAME_RUNNER) && GAME_CHAIN_PROFILE
    if (profile_chain) {
        ++ee_chains.chains;
        ee_chains.short_budget += cycles_left <= 64;
        ee_chains.charged_cycles += cycles_taken;
        if (aborted) ++ee_chains.aborted;
        else if (remaining <= 0) ++ee_chains.expired;
        else if (cpu.irq_pending_fast) ++ee_chains.irq;
        else ee_chains.early_cycles += cycles_taken;
        if (event == SCHED_EVENT_HBLANK) ++ee_chains.hblank;
        else if (event >= SCHED_EVENT_TIMER0 && event <= SCHED_EVENT_TIMER2) ++ee_chains.timers;
        else if (event >= SCHED_EVENT_CDROM && event <= SCHED_EVENT_CDROM_PENDING) ++ee_chains.cdrom;
        else ++ee_chains.other;
    }
#endif

    global_cycles += cycles_taken;
    partial_block_cycles = 0;

    if (__builtin_expect(cpu.load_delay_reg, 0))
        return RUN_RES_NORMAL;

    if (__builtin_expect(be && be->is_idle && cpu.pc == pc, 0)) {
        if (cpu.irq_pending_fast || DMA_IsPending()) {
            idle_skip_count = 0;
        } else if (be->is_idle == 3) {
            uint32_t counter = cpu.regs[be->timeout_reg];
            uint64_t stop = deadline < sched_cached_earliest ? deadline : sched_cached_earliest;
            if (stop > global_cycles && counter) {
                uint64_t avail = (stop - global_cycles) / be->cycle_count;
                uint32_t iters = avail < counter ? (uint32_t)avail : counter;
                cpu.regs[be->timeout_reg] = counter - iters;
                if (iters == counter)
                    cpu.pc = pc + be->instr_count * 4u;
                global_cycles += (uint64_t)iters * be->cycle_count;
            }
            idle_skip_count = 0;
            return RUN_RES_BREAK;
        } else {
            if (pc != idle_skip_pc) {
                idle_skip_pc = pc;
                idle_skip_count = 0;
            }
            uint32_t thresh = (be->is_idle == 1) ? 1u : 2u;
            if (++idle_skip_count >= thresh) {
                uint64_t stop = deadline < sched_cached_earliest ? deadline : sched_cached_earliest;
                if (stop > global_cycles)
                    global_cycles = stop;
                idle_skip_count = 0;
                return RUN_RES_BREAK;
            }
        }
    } else {
        idle_skip_count = 0;
    }

    return RUN_RES_NORMAL;
}

volatile int emu_exit_requested;

void Run_CPU(void)
{
    emu_exit_requested = 0;
    cpu.pc = 0xBFC00000u;
    cpu.cop0[PSX_COP0_SR] = 0x10400000u;
    cpu.cop0[PSX_COP0_PRID] = 0x00000002u;

    Sched_Init();
    Raster_Reset();

    hblank_scanline = 0;
    raster_clock = (PsxRasterClock){
        .cycle = global_cycles,
        .gpu_numerator = psx_config.region_pal ? PSX_GPU_PAL_NUMERATOR : PSX_GPU_NTSC_NUMERATOR,
    };
    raster_interlace = 0;
    raster_start_field();
    hblank_frame_start_cycle = global_cycles;
    hblank_ideal_deadline = PSX_RasterAdvance(&raster_clock, raster_pal_mode, HBLANK_BATCH_SIZE);
    Sched_Add(SCHED_EVENT_HBLANK, hblank_ideal_deadline, Sched_HBlank_Callback);
    Timer_ScheduleAll();

    binary_loaded = 0;
    while (!binary_loaded && !emu_exit_requested) {
        if (handle_bios_boot_hook(cpu.pc))
            continue;
        uint64_t deadline = sched_cached_earliest;
        if (deadline == UINT64_MAX || deadline <= global_cycles)
            deadline = global_cycles + 1024;
        if (psx_config.interpreter)
            run_interpreter_chain(deadline);
        else
            run_jit_chain(deadline);
        if (global_cycles >= sched_cached_earliest) {
            enum cost scope = profile_switch(COST_SCHED);
            Sched_Tick(global_cycles);
            profile_switch(scope);
        }
        sched_interrupt_chain = 0;
        sync_hardware_and_interrupts();
    }

    while (!emu_exit_requested) {
        uint64_t deadline = sched_cached_earliest;
        if (deadline == UINT64_MAX || deadline <= global_cycles)
            deadline = global_cycles + 1024;
        if (psx_config.interpreter)
            run_interpreter_chain(deadline);
        else
            run_jit_chain(deadline);
        if (global_cycles >= sched_cached_earliest) {
            enum cost scope = profile_switch(COST_SCHED);
            Sched_Tick(global_cycles);
            profile_switch(scope);
        }
        sched_interrupt_chain = 0;
        sync_hardware_and_interrupts();
    }
}

int BIOS_HLE_A(void) { return jit_bios_hle(0xA0); }
int BIOS_HLE_B(void) { return jit_bios_hle(0xB0); }
int BIOS_HLE_C(void) { return jit_bios_hle(0xC0); }
