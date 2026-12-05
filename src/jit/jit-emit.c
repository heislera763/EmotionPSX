/*
 * jit-emit.c - Clean-room R5900 machine-code backend for EmotionPSX Loop/Trace JIT
 */
#include "jit.h"
#include "ee-counter-wait.h"
#include "ee-profile.h"
#include "fastmem.h"
#include "gpu.h"
#include "jit-publish.h"
#include "psx_timers.h"
#include "store-window.h"
#include <string.h>

#ifdef EE_GAME_RUNNER
#include "ee-cd-trace.h"
#include "launch-config.h"
#endif

/* ================================================================
 *  Clean-Room Exact EE GTE Assembly Leaves (src/core/gte-*.S)
 * ================================================================ */
#ifdef PLATFORM_PS2
extern void jit_gte_nclip(void);
extern void jit_gte_rtpt_sf1(void);
extern void jit_gte_rtps_sf1(void);
extern void jit_gte_avsz3(void);
extern void jit_gte_avsz4(void);
extern void jit_gte_mvmva_sf1(void);
extern void jit_gte_gpf_sf1(void);
extern void jit_gte_gpf_sf0(void);
extern void jit_gte_sqr(void);
extern void jit_gte_op(void);
extern void jit_gte_nc_sf1(void);
extern void jit_gte_intpl_00(void), jit_gte_intpl_01(void),
            jit_gte_intpl_10(void), jit_gte_intpl_11(void);
extern void jit_gte_dpcs_00(void), jit_gte_dpcs_01(void),
            jit_gte_dpcs_10(void), jit_gte_dpcs_11(void);
#endif

extern uint8_t scratchpad_buf[];

/* ================================================================
 *  Low-Level Emitter Helpers
 * ================================================================ */
static inline void emit(uint32_t w)
{
    *code_ptr++ = w;
}

static void emit_imm32(int reg, uint32_t val)
{
    if (val == 0) {
        emit(ee_move(reg, EE_ZERO));
    } else if ((int32_t)val >= -32768 && (int32_t)val <= 32767) {
        emit(ee_addiu(reg, EE_ZERO, (int16_t)val));
    } else if ((val & 0xFFFF0000u) == 0) {
        emit(ee_ori(reg, EE_ZERO, (uint16_t)val));
    } else {
        emit(ee_lui(reg, (uint16_t)(val >> 16)));
        if (val & 0xFFFFu)
            emit(ee_ori(reg, reg, (uint16_t)(val & 0xFFFFu)));
    }
}

/* ================================================================
 *  Deferred Cold Stubs (Memory, Overflow, CU2, Loop Cycle Exit)
 * ================================================================ */
enum {
    MAX_COLD_MEM   = 160,
    MAX_COLD_OVF   = 64,
    MAX_COLD_EXIT  = 32,
    MAX_COLD_DEOPT = 12
};

typedef struct {
    uint32_t *branches[JIT_MAX_BASE_SLOTS];
    uint8_t   num_branches;
    uint8_t   is_preheader;
    uint32_t  resume_pc;
    uint16_t  cycle_offset;
} ColdDeoptEntry;

typedef struct {
    uint32_t *branches[3];
    uint32_t *spad_branch;     /* br_range when align & IsC already passed -> try scratchpad! */
    uint32_t *window_insn;     /* non-NULL when using hardware TLB read window */
    uint32_t *return_point;
    uintptr_t func_addr;
    uint32_t  psx_pc;
    uint16_t  cycle_offset;
    int16_t   simm;
    uint8_t   num_branches;
    uint8_t   kind;            /* 0=load, 1=store, 2=lwx, 3=swx, 4=lwc2, 5=swc2 */
    uint8_t   size;
    uint8_t   is_signed;
    uint8_t   has_abort;
    uint8_t   load_defer;
    uint8_t   rs_psx;
    uint8_t   rt_psx;          /* dest for load/lwx/lwc2, src for store/swx/swc2 */
    uint8_t   addr_in_t8;      /* 1 = T8 already holds effective guest address */
    uint8_t   val_in_t9;       /* 1 = T9 already holds store data (SWL/SWR) */
    uint8_t   lwx_pending;     /* 1 = LWL/LWR merges into CPU_LOAD_DELAY_VAL */
} ColdMemEntry;

typedef struct {
    uint32_t *branch;
    uint32_t  psx_pc;
    uint16_t  cycle_offset;
    uint8_t   pending_load_reg;
} ColdOvfEntry;

typedef struct {
    uint32_t *branches[4];
    uint8_t   num_branches;
    uint32_t  target_pc;
    uint16_t  cycles;
    uint8_t   check_irq;
    uint8_t   is_abort_only;   /* 1 = jump directly to abort_trampoline (loop expired) */
    uint8_t   exit_load_reg;   /* non-zero = delay-slot load pending on this exit */
    uint8_t   is_jr;
    uint8_t   jr_has_pred;
    uint32_t  jr_pred_pc;
} ColdExitEntry;

typedef struct {
    JitRegionIR *ir;
    uint32_t    *block_labels[JIT_MAX_REGION_BLKS];
    uint32_t    *loop_body_label;
    uint32_t    *fwd_br_patch[JIT_MAX_REGION_BLKS]; /* forward branch to internal block */
    int8_t       fwd_br_target[JIT_MAX_REGION_BLKS];
    unsigned     num_fwd_br;

    ColdMemEntry  cold_mem[MAX_COLD_MEM];
    unsigned      num_cold_mem;
    ColdOvfEntry  cold_ovf[MAX_COLD_OVF];
    unsigned      num_cold_ovf;
    ColdExitEntry  cold_exits[MAX_COLD_EXIT];
    unsigned       num_cold_exits;
    ColdDeoptEntry cold_deopts[MAX_COLD_DEOPT];
    unsigned       num_cold_deopts;

    uint16_t cur_blk_accum_cycles;
    uint8_t  base_filled[JIT_MAX_BASE_SLOTS];
    uint8_t  cu2_checked;
    uint8_t  has_runtime_calls;
} EmitCtx;

/* ================================================================
 *  Guest Register Access Helpers (respects borrowed region mapping!)
 * ================================================================ */
static inline int reg_ee(const EmitCtx *ctx, unsigned r)
{
    if (r == 0) return EE_ZERO;
    return ctx->ir->psx_ee_map[r];
}

static int use_reg(const EmitCtx *ctx, unsigned r, int scratch)
{
    if (r == 0) return EE_ZERO;
    int ee = ctx->ir->psx_ee_map[r];
    if (ee) return ee;
    emit(ee_lw(scratch, CPU_REG(r), JIT_REG_CPU));
    return scratch;
}

static void load_reg_into(const EmitCtx *ctx, int hwreg, unsigned r)
{
    if (r == 0) {
        emit(ee_move(hwreg, EE_ZERO));
        return;
    }
    int ee = ctx->ir->psx_ee_map[r];
    if (ee) {
        if (ee != hwreg)
            emit(ee_move(hwreg, ee));
    } else {
        emit(ee_lw(hwreg, CPU_REG(r), JIT_REG_CPU));
    }
}

static int dst_reg(const EmitCtx *ctx, unsigned r, int scratch)
{
    if (r == 0) return EE_ZERO;
    int ee = ctx->ir->psx_ee_map[r];
    return ee ? ee : scratch;
}

static void store_reg(const EmitCtx *ctx, unsigned r, int hwreg)
{
    if (r == 0) return;
    int ee = ctx->ir->psx_ee_map[r];
    if (ee) {
        if (ee != hwreg)
            emit(ee_move(ee, hwreg));
    } else {
        emit(ee_sw(hwreg, CPU_REG(r), JIT_REG_CPU));
    }
}

/* ================================================================
 *  Borrow Prologue / Epilogue Helpers
 * ================================================================ */
static void emit_restore_borrows(const EmitCtx *ctx, bool flush_locals)
{
    const JitRegionIR *ir = ctx->ir;
    for (unsigned i = 0; i < ir->num_borrows; ++i) {
        const JitBorrow *b = &ir->borrows[i];
        if (flush_locals && b->kind == 1 && b->written)
            emit(ee_sw(b->ee_reg, CPU_REG(b->local_psx), JIT_REG_CPU));
        emit(ee_lw(b->ee_reg, CPU_REG(b->orig_psx), JIT_REG_CPU));
    }
}

static void emit_flush_partial_cycles(uint16_t cyc)
{
    uint32_t addr = (uint32_t)(uintptr_t)&partial_block_cycles;
    uint32_t hi = (addr + 0x8000u) >> 16;
    int16_t lo = (int16_t)(addr & 0xFFFFu);
    emit(ee_lui(EE_AT, (uint16_t)hi));
    emit(ee_addiu(EE_V1, EE_ZERO, (int16_t)cyc));
    emit(ee_sw(EE_V1, lo, EE_AT));
}

static void emit_call_c_full(EmitCtx *ctx, uintptr_t fn)
{
    ctx->has_runtime_calls = 1;
    emit_restore_borrows(ctx, true);
    emit_imm32(EE_T8, (uint32_t)fn);
    emit(ee_jal((uintptr_t)jit_call_c_trampoline_addr));
    emit(ee_nop());
}

static void emit_call_c_lite(EmitCtx *ctx, uintptr_t fn)
{
    ctx->has_runtime_calls = 1;
    emit_imm32(EE_T8, (uint32_t)fn);
    emit(ee_jal((uintptr_t)jit_call_c_lite_trampoline_addr));
    emit(ee_nop());
}

/* ================================================================
 *  Base Slot Validation Emitter (RAM + All 4 Mirrors + Scratchpad!)
 *
 *  Validates [base + min_off .. base + max_end) as aligned RAM or Scratchpad.
 *  Result in s->ee_reg: valid host pointer (base_host + min_off), or 0 on miss.
 *  Clobbers ONLY AT, V0, V1, A0 (never clobbers any pinned/borrowed reg!).
 * ================================================================ */
static void emit_validate_base_slot(EmitCtx *ctx, unsigned slot_idx)
{
    const JitBaseSlot *s = &ctx->ir->bases[slot_idx];
    if (!s->active) return;

    if (s->is_const_addr) {
        uintptr_t host;
        if (s->in_scratchpad)
            host = (uintptr_t)scratchpad_buf + (s->const_phys & 0x3FFu);
        else if (s->is_store)
            host = (uintptr_t)store_window_base | (s->const_phys & (PSX_RAM_SIZE - 1u));
        else if (jit_load_window_active)
            host = (uintptr_t)LOAD_WINDOW_BASE | (s->const_phys & (PSX_RAM_SIZE - 1u));
        else
            host = (uintptr_t)psx_ram + (s->const_phys & (PSX_RAM_SIZE - 1u));
        emit_imm32(s->ee_reg, (uint32_t)host);
        return;
    }

    int base = use_reg(ctx, s->psx_base, EE_AT);
    if (s->min_off != 0) {
        emit(ee_addiu(EE_AT, base, (int16_t)s->min_off));
    } else if (base != EE_AT) {
        emit(ee_move(EE_AT, base));
    }

    uint32_t *br_align = NULL;
    if (s->align_req > 1) {
        emit(ee_andi(EE_V0, EE_AT, (uint16_t)(s->align_req - 1)));
        br_align = code_ptr;
        emit(ee_bne(EE_V0, EE_ZERO, 0));
        emit(ee_and(EE_AT, EE_AT, JIT_REG_MASK)); /* delay: phys = addr & 0x1FFFFFFF */
    } else {
        emit(ee_and(EE_AT, EE_AT, JIT_REG_MASK));
    }

    int32_t span = s->max_end - s->min_off;
    bool use_win = s->is_store ? (jit_store_window_active != 0)
                               : (jit_load_window_active != 0);
    /* Check RAM (all 4 mirrors when using window, else 2 MiB) & no 2 MiB wrap */
    emit(ee_addiu(EE_A0, EE_AT, (int16_t)(span - 1)));
    emit(ee_xor(EE_A0, EE_A0, EE_AT));
    emit(ee_srl(EE_A0, EE_A0, 21));
    emit(ee_srl(EE_V0, EE_AT, use_win ? 23 : 21));
    emit(ee_or(EE_A0, EE_A0, EE_V0));
    uint32_t *br_not_ram = code_ptr;
    emit(ee_bne(EE_A0, EE_ZERO, 0));
    uint32_t *br_done_ram;
    if (s->is_store) {
        emit(ee_lui(EE_V0, (uint16_t)(store_window_base >> 16))); /* delay */
        br_done_ram = code_ptr;
        emit(ee_beq(EE_ZERO, EE_ZERO, 0));
        emit(ee_or(s->ee_reg, EE_AT, EE_V0));                     /* delay: FREE! */
    } else if (jit_load_window_active) {
        emit(ee_lui(EE_V0, (uint16_t)(LOAD_WINDOW_BASE >> 16)));  /* delay */
        br_done_ram = code_ptr;
        emit(ee_beq(EE_ZERO, EE_ZERO, 0));
        emit(ee_or(s->ee_reg, EE_AT, EE_V0));                     /* delay: FREE! */
    } else {
        emit(ee_addu(s->ee_reg, EE_AT, JIT_REG_RAM));             /* delay */
        br_done_ram = code_ptr;
        emit(ee_beq(EE_ZERO, EE_ZERO, 0));
        emit(ee_nop());
    }

    /* Not RAM: check Scratchpad (0x1F800000..0x1F8003FF) only when span <= 0x400 */
    ee_patch_branch(br_not_ram, code_ptr);
    uint32_t *br_not_spad = NULL, *br_done_spad = NULL;
    if (span <= 0x400) {
        uint32_t sp_addr = (uint32_t)(uintptr_t)scratchpad_buf;
        emit(ee_lui(EE_V0, 0x1F80u));
        emit(ee_subu(EE_V0, EE_AT, EE_V0));
        emit(ee_sltiu(EE_V1, EE_V0, (int16_t)(0x401 - span)));
        br_not_spad = code_ptr;
        emit(ee_beq(EE_V1, EE_ZERO, 0));
        emit(ee_lui(EE_V1, (uint16_t)(sp_addr >> 16)));           /* delay: FREE! */
        if (sp_addr & 0xFFFFu)
            emit(ee_ori(EE_V1, EE_V1, (uint16_t)(sp_addr & 0xFFFFu)));
        br_done_spad = code_ptr;
        emit(ee_beq(EE_ZERO, EE_ZERO, 0));
        emit(ee_addu(s->ee_reg, EE_V0, EE_V1));                   /* delay: FREE! */
    }

    /* Validation failed: mark slot 0 so accesses cleanly hit cold slow path */
    if (br_align) ee_patch_branch(br_align, code_ptr);
    if (br_not_spad) ee_patch_branch(br_not_spad, code_ptr);
    emit(ee_move(s->ee_reg, EE_ZERO));

    ee_patch_branch(br_done_ram, code_ptr);
    if (br_done_spad) ee_patch_branch(br_done_spad, code_ptr);
}

static void queue_deopt_branch(EmitCtx *ctx, uint32_t *br, bool is_preheader,
                               uint32_t resume_pc, uint16_t cycle_offset)
{
    if (is_preheader && ctx->num_cold_deopts > 0 && ctx->cold_deopts[0].is_preheader) {
        ColdDeoptEntry *de = &ctx->cold_deopts[0];
        if (de->num_branches < JIT_MAX_BASE_SLOTS)
            de->branches[de->num_branches++] = br;
        return;
    }
    if (ctx->num_cold_deopts < MAX_COLD_DEOPT) {
        ColdDeoptEntry *de = &ctx->cold_deopts[ctx->num_cold_deopts++];
        memset(de, 0, sizeof *de);
        de->branches[0] = br;
        de->num_branches = 1;
        de->is_preheader = is_preheader ? 1 : 0;
        de->resume_pc = resume_pc;
        de->cycle_offset = cycle_offset;
    }
}

/* ================================================================
 *  COP2 Data Write Helper (shared by MTC2 and LWC2)
 * ================================================================ */
static void emit_gte_write_data_val(EmitCtx *ctx, unsigned rt5, int val_reg)
{
    switch (rt5) {
    case 15: /* SXYP FIFO push */
        emit(ee_lw(EE_AT, CPU_CP2_DATA(13), JIT_REG_CPU));
        emit(ee_sw(EE_AT, CPU_CP2_DATA(12), JIT_REG_CPU));
        emit(ee_lw(EE_AT, CPU_CP2_DATA(14), JIT_REG_CPU));
        emit(ee_sw(EE_AT, CPU_CP2_DATA(13), JIT_REG_CPU));
        emit(ee_sw(val_reg, CPU_CP2_DATA(14), JIT_REG_CPU));
        emit(ee_sw(val_reg, CPU_CP2_DATA(15), JIT_REG_CPU));
        break;
    case 28: /* IRGB -> IR1/2/3 */
        emit(ee_andi(EE_AT, val_reg, 0x1Fu));
        emit(ee_sll(EE_AT, EE_AT, 7));
        emit(ee_sw(EE_AT, CPU_CP2_DATA(9), JIT_REG_CPU));
        emit(ee_srl(EE_AT, val_reg, 5));
        emit(ee_andi(EE_AT, EE_AT, 0x1Fu));
        emit(ee_sll(EE_AT, EE_AT, 7));
        emit(ee_sw(EE_AT, CPU_CP2_DATA(10), JIT_REG_CPU));
        emit(ee_srl(EE_AT, val_reg, 10));
        emit(ee_andi(EE_AT, EE_AT, 0x1Fu));
        emit(ee_sll(EE_AT, EE_AT, 7));
        emit(ee_sw(EE_AT, CPU_CP2_DATA(11), JIT_REG_CPU));
        break;
    case 30: /* LZCS -> LZCR = PLZCW(val) + 1 */
        emit(ee_sw(val_reg, CPU_CP2_DATA(30), JIT_REG_CPU));
        emit(ee_plzcw(EE_AT, val_reg));
        emit(ee_addiu(EE_AT, EE_AT, 1));
        emit(ee_sw(EE_AT, CPU_CP2_DATA(31), JIT_REG_CPU));
        break;
    case 29:
    case 31: /* read-only */
        break;
    case 1: case 3: case 5: case 8: case 9: case 10: case 11:
        emit(ee_sll(EE_AT, val_reg, 16));
        emit(ee_sra(EE_AT, EE_AT, 16));
        emit(ee_sw(EE_AT, CPU_CP2_DATA(rt5), JIT_REG_CPU));
        break;
    case 7: case 16: case 17: case 18: case 19:
        emit(ee_andi(EE_AT, val_reg, 0xFFFFu));
        emit(ee_sw(EE_AT, CPU_CP2_DATA(rt5), JIT_REG_CPU));
        break;
    default:
        emit(ee_sw(val_reg, CPU_CP2_DATA(rt5), JIT_REG_CPU));
        break;
    }
    (void)ctx;
}

/* ================================================================
 *  COP Usable Check (CU0/CU1/CU2/CU3)
 * ================================================================ */
static void emit_cu_check(EmitCtx *ctx, unsigned cop_num, uint32_t psx_pc, uint16_t cyc)
{
    if (cop_num == 2 && ctx->cu2_checked)
        return;

    uint32_t *skip = NULL;
    if (cop_num == 2) {
        emit(ee_lw(EE_AT, CPU_COP0(PSX_COP0_SR), JIT_REG_CPU));
        emit(ee_srl(EE_AT, EE_AT, 30));
        emit(ee_andi(EE_AT, EE_AT, 1u));
        skip = code_ptr;
        emit(ee_bne(EE_AT, EE_ZERO, 0));
        emit(ee_nop());
    } else if (cop_num == 0) {
        emit(ee_lw(EE_AT, CPU_COP0(PSX_COP0_SR), JIT_REG_CPU));
        emit(ee_srl(EE_AT, EE_AT, 28));
        emit(ee_andi(EE_AT, EE_AT, 1u));
        skip = code_ptr;
        emit(ee_bne(EE_AT, EE_ZERO, 0));
        emit(ee_nop());
    }

    emit_imm32(EE_A0, psx_pc);
    emit(ee_addiu(EE_A1, EE_ZERO, (int16_t)cop_num));
    emit_call_c_full(ctx, (uintptr_t)Helper_CU_Exception);
    emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)cyc));
    emit(ee_j((uintptr_t)jit_abort_trampoline_addr));
    emit(ee_nop());

    if (skip)
        ee_patch_branch(skip, code_ptr);
    if (cop_num == 2)
        ctx->cu2_checked = 1;
}

/* ================================================================
 *  Memory Read / Write / LWL / LWR / SWL / SWR Emitters
 * ================================================================ */
static void emit_load_op(int dst, int16_t off, int base, int size, bool is_signed)
{
    if (size == 4) emit(ee_lw(dst, off, base));
    else if (size == 2) emit(is_signed ? ee_lh(dst, off, base) : ee_lhu(dst, off, base));
    else emit(is_signed ? ee_lb(dst, off, base) : ee_lbu(dst, off, base));
}

static void emit_store_op(int src, int16_t off, int base, int size)
{
    if (size == 4) emit(ee_sw(src, off, base));
    else if (size == 2) emit(ee_sh(src, off, base));
    else emit(ee_sb(src, off, base));
}

static void emit_inline_gpustat(int dst)
{
    emit_imm32(EE_T8, (uint32_t)(uintptr_t)&gpu_stat);
    emit(ee_lw(dst, 0, EE_T8));
    emit(ee_srl(EE_T9, dst, 29));
    emit(ee_andi(EE_T9, EE_T9, 3u));
    emit(ee_srl(EE_T8, dst, 24));
    emit(ee_andi(EE_T8, EE_T8, 8u));
    emit(ee_ori(EE_T8, EE_T8, 6u));
    emit(ee_srlv(EE_T9, EE_T8, EE_T9));
    emit(ee_andi(EE_T9, EE_T9, 1u));
    emit(ee_sll(EE_T9, EE_T9, 25));
    emit(ee_lui(EE_T8, 0x1400u));
    emit(ee_ori(EE_T8, EE_T8, 0x2000u));
    emit(ee_or(EE_T8, EE_T8, EE_T9));
    emit(ee_or(dst, dst, EE_T8));
}

static void emit_mem_load(EmitCtx *ctx, const IrInsn *in, int size, bool is_signed, bool is_lwc2)
{
    unsigned rs = psx_rs(in->word);
    unsigned rt = psx_rt(in->word);
    int16_t simm = psx_simm(in->word);
    bool defer = (!is_lwc2 && in->load_out_reg != 0);
    int dst = (is_lwc2 || defer) ? EE_V0 : dst_reg(ctx, rt, EE_V0);
    uintptr_t slow_fn = (size == 4) ? (uintptr_t)ReadWord
                      : (size == 2) ? (uintptr_t)ReadHalf : (uintptr_t)ReadByte;

    /* 1. Hoisted / Cached Base Slot Path! */
    if (in->base_slot != 0xFF && ctx->ir->bases[in->base_slot].active) {
        const JitBaseSlot *s = &ctx->ir->bases[in->base_slot];
        if (s->is_const_addr) {
            emit_load_op(dst, 0, s->ee_reg, size, is_signed);
            if (is_lwc2) emit_gte_write_data_val(ctx, rt & 31u, EE_V0);
            else if (defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
            else if (rt != 0) store_reg(ctx, rt, dst);
            return;
        }
        if (!s->hoisted_preheader && !ctx->base_filled[in->base_slot]) {
            emit_validate_base_slot(ctx, in->base_slot);
            ctx->base_filled[in->base_slot] = 1;
            if (s->speculative) {
                uint32_t *br_deopt = code_ptr;
                emit(ee_beq(s->ee_reg, EE_ZERO, 0));
                emit(ee_nop());
                queue_deopt_branch(ctx, br_deopt, false, in->pc,
                                   (uint16_t)(ctx->cur_blk_accum_cycles + in->cycle_before));
            }
        }
        int16_t rel = (int16_t)((int32_t)simm - s->min_off);
        if (s->speculative) {
            /* GUARANTEED VALID RAM/SCRATCHPAD BASE -> 1 SINGLE R5900 INSTRUCTION! */
            if (!is_lwc2 && !defer && in->fwd_src_reg >= 0) {
                int src_ee = use_reg(ctx, (unsigned)in->fwd_src_reg, EE_V0);
                if (rt != 0) store_reg(ctx, rt, src_ee);
            } else {
                emit_load_op(dst, rel, s->ee_reg, size, is_signed);
                if (is_lwc2) emit_gte_write_data_val(ctx, rt & 31u, EE_V0);
                else if (defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
                else if (rt != 0) store_reg(ctx, rt, dst);
            }
            return;
        }
        uint32_t *br_miss = code_ptr;
        emit(ee_beq(s->ee_reg, EE_ZERO, 0));
        emit(ee_nop());

        if (!is_lwc2 && !defer && in->fwd_src_reg >= 0) {
            /* Store-to-load forward hit! */
            int src_ee = use_reg(ctx, (unsigned)in->fwd_src_reg, EE_V0);
            if (rt != 0) store_reg(ctx, rt, src_ee);
        } else {
            emit_load_op(dst, rel, s->ee_reg, size, is_signed);
            if (is_lwc2) emit_gte_write_data_val(ctx, rt & 31u, EE_V0);
            else if (defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
            else if (rt != 0) store_reg(ctx, rt, dst);
        }

        ctx->has_runtime_calls = 1;
        ColdMemEntry *e = &ctx->cold_mem[ctx->num_cold_mem++];
        *e = (ColdMemEntry){
            .branches = { br_miss }, .num_branches = 1, .return_point = code_ptr,
            .func_addr = slow_fn, .psx_pc = in->pc, .cycle_offset = in->cycle_before,
            .simm = simm, .kind = is_lwc2 ? 4 : 0, .size = (uint8_t)size,
            .is_signed = is_signed ? 1 : 0, .has_abort = (size >= 2) ? 1 : 0,
            .load_defer = defer ? 1 : 0, .rs_psx = (uint8_t)rs, .rt_psx = (uint8_t)rt,
            .addr_in_t8 = 0
        };
        return;
    }

    /* 2. Compile-Time Constant Address Path */
    if (in->flags & IR_INSN_RS_CONST) {
        uint32_t addr = in->const_rs + (uint32_t)(int32_t)simm;
        uint32_t phys = addr & 0x1FFFFFFFu;
        if (phys < 4u * PSX_RAM_SIZE && (phys & (uint32_t)(size - 1)) == 0) {
            emit_imm32(EE_T9, (uint32_t)((uintptr_t)psx_ram + (phys & (PSX_RAM_SIZE - 1u))));
            emit_load_op(dst, 0, EE_T9, size, is_signed);
            if (is_lwc2) emit_gte_write_data_val(ctx, rt & 31u, EE_V0);
            else if (defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
            else if (rt != 0) store_reg(ctx, rt, dst);
            return;
        }
        if (phys >= 0x1F800000u && phys + (uint32_t)size <= 0x1F800400u &&
            (phys & (uint32_t)(size - 1)) == 0) {
            emit_imm32(EE_T9, (uint32_t)((uintptr_t)scratchpad_buf + (phys & 0x3FFu)));
            emit_load_op(dst, 0, EE_T9, size, is_signed);
            if (is_lwc2) emit_gte_write_data_val(ctx, rt & 31u, EE_V0);
            else if (defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
            else if (rt != 0) store_reg(ctx, rt, dst);
            return;
        }
        if ((phys == 0x1F801070u || phys == 0x1F801074u) && (size == 4 || size == 2)) {
            int16_t off = (phys == 0x1F801070u) ? CPU_I_STAT : CPU_I_MASK;
            emit_load_op(dst, off, JIT_REG_CPU, size, is_signed);
            if (is_lwc2) emit_gte_write_data_val(ctx, rt & 31u, EE_V0);
            else if (defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
            else if (rt != 0) store_reg(ctx, rt, dst);
            return;
        }
        if (phys == 0x1F801814u && size == 4) {
            emit_inline_gpustat(dst);
            if (is_lwc2) emit_gte_write_data_val(ctx, rt & 31u, EE_V0);
            else if (defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
            else if (rt != 0) store_reg(ctx, rt, dst);
            return;
        }
        /* Constant MMIO / BIOS / unaligned: call C memory helper directly */
        ctx->has_runtime_calls = 1;
        emit_imm32(EE_A0, addr);
        emit_imm32(EE_AT, in->pc);
        emit(ee_addiu(EE_T9, EE_ZERO, (int16_t)in->cycle_before));
        emit_imm32(EE_T8, (uint32_t)slow_fn);
        emit(ee_jal((uintptr_t)jit_memory_entry_addr));
        emit(ee_nop());
        if (size >= 2) {
            emit(ee_lw(EE_AT, CPU_BLOCK_ABORTED, JIT_REG_CPU));
            uint32_t *ok = code_ptr;
            emit(ee_beq(EE_AT, EE_ZERO, 0));
            emit(ee_nop());
            emit_restore_borrows(ctx, true);
            emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)in->cycle_before));
            emit(ee_j((uintptr_t)jit_abort_trampoline_addr));
            emit(ee_nop());
            ee_patch_branch(ok, code_ptr);
        }
        if (size == 2 && is_signed) { emit(ee_sll(EE_V0, EE_V0, 16)); emit(ee_sra(EE_V0, EE_V0, 16)); }
        else if (size == 1 && is_signed) { emit(ee_sll(EE_V0, EE_V0, 24)); emit(ee_sra(EE_V0, EE_V0, 24)); }
        if (is_lwc2) emit_gte_write_data_val(ctx, rt & 31u, EE_V0);
        else if (defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
        else if (rt != 0) store_reg(ctx, rt, EE_V0);
        return;
    }

    /* 3. General Variable Load (Hardware TLB Read Window or Fast RAM Path) */
    int base = use_reg(ctx, rs, EE_T8);
    if (simm != 0) emit(ee_addiu(EE_T8, base, simm));
    else if (base != EE_T8) emit(ee_move(EE_T8, base));

    const bool mapped = jit_load_window_active && (in->cycle_before < TIMER_FAST_MARGIN);
    uint32_t *br_align = NULL;
    uint32_t *br_range = NULL;
    uint32_t *win_insn = NULL;

    if (size > 1 && !(in->flags & IR_INSN_SKIP_ALIGN)) {
        emit(ee_andi(EE_AT, EE_T8, (uint16_t)(size - 1)));
        br_align = code_ptr;
        emit(ee_bne(EE_AT, EE_ZERO, 0));
        emit(ee_and(EE_T9, EE_T8, JIT_REG_MASK)); /* delay */
    } else {
        emit(ee_and(EE_T9, EE_T8, JIT_REG_MASK));
    }

    if (mapped) {
        /* EXACT 2-word pattern required by jit_load_window_refill in store-window.S! */
        emit(ee_lui(EE_A0, (uint16_t)(LOAD_WINDOW_BASE >> 16)));
        emit(ee_or(EE_T9, EE_T9, EE_A0));
        win_insn = code_ptr;
        emit_load_op(dst, 0, EE_T9, size, is_signed);
    } else {
        emit(ee_srl(EE_AT, EE_T9, 21));
        br_range = code_ptr;
        emit(ee_bne(EE_AT, EE_ZERO, 0));
        emit(ee_addu(EE_T9, EE_T9, JIT_REG_RAM)); /* delay */
        emit_load_op(dst, 0, EE_T9, size, is_signed);
    }

    if (is_lwc2) emit_gte_write_data_val(ctx, rt & 31u, EE_V0);
    else if (defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
    else if (rt != 0) store_reg(ctx, rt, dst);

    ctx->has_runtime_calls = 1;
    ColdMemEntry *e = &ctx->cold_mem[ctx->num_cold_mem++];
    memset(e, 0, sizeof *e);
    if (br_align) e->branches[e->num_branches++] = br_align;
    if (br_range) e->spad_branch = br_range;
    e->window_insn = win_insn;
    e->return_point = code_ptr;
    e->func_addr = slow_fn;
    e->psx_pc = in->pc;
    e->cycle_offset = in->cycle_before;
    e->simm = simm;
    e->kind = is_lwc2 ? 4 : 0;
    e->size = (uint8_t)size;
    e->is_signed = is_signed ? 1 : 0;
    e->has_abort = (size >= 2) ? 1 : 0;
    e->load_defer = defer ? 1 : 0;
    e->rs_psx = (uint8_t)rs;
    e->rt_psx = (uint8_t)rt;
    e->addr_in_t8 = 1;
}

static void emit_mem_store(EmitCtx *ctx, const IrInsn *in, int size, bool is_swc2)
{
    unsigned rs = psx_rs(in->word);
    unsigned rt = psx_rt(in->word);
    int16_t simm = psx_simm(in->word);
    uintptr_t slow_fn = (size == 4) ? (uintptr_t)WriteWord
                      : (size == 2) ? (uintptr_t)WriteHalf : (uintptr_t)WriteByte;

    /* Prepare source register (for SWC2 28/29 call GTE_ReadData) */
    int src = EE_V0;
    bool swc2_direct = false;
    if (is_swc2) {
        unsigned rt5 = rt & 31u;
        if (rt5 == 28 || rt5 == 29) {
            emit(ee_move(EE_A0, JIT_REG_CPU));
            emit(ee_addiu(EE_A1, EE_ZERO, (int16_t)rt5));
            emit_call_c_lite(ctx, (uintptr_t)GTE_ReadData);
            emit(ee_move(EE_T9, EE_V0));
            src = EE_T9;
        } else {
            swc2_direct = true;
            src = EE_V0;
        }
    } else {
        src = reg_ee(ctx, rt);
    }

    /* 1. Hoisted / Cached Base Slot Path! (DIRECT ANY-REG STORE — ZERO move $t9!) */
    if (in->base_slot != 0xFF && ctx->ir->bases[in->base_slot].active) {
        const JitBaseSlot *s = &ctx->ir->bases[in->base_slot];
        if (s->is_const_addr) {
            int sval = swc2_direct ? EE_V0 : (src ? src : EE_V0);
            if (swc2_direct) emit(ee_lw(EE_V0, CPU_CP2_DATA((rt & 31u) == 15 ? 14 : (rt & 31u)), JIT_REG_CPU));
            else if (!is_swc2 && rt != 0 && !src) emit(ee_lw(EE_V0, CPU_REG(rt), JIT_REG_CPU));
            else if (!is_swc2 && rt == 0) sval = EE_ZERO;
            emit_store_op(sval, 0, s->ee_reg, size);
            return;
        }
        if (!s->hoisted_preheader && !ctx->base_filled[in->base_slot]) {
            emit_validate_base_slot(ctx, in->base_slot);
            ctx->base_filled[in->base_slot] = 1;
            if (s->speculative) {
                uint32_t *br_deopt = code_ptr;
                emit(ee_beq(s->ee_reg, EE_ZERO, 0));
                emit(ee_nop());
                queue_deopt_branch(ctx, br_deopt, false, in->pc,
                                   (uint16_t)(ctx->cur_blk_accum_cycles + in->cycle_before));
            }
        }
        int16_t rel = (int16_t)((int32_t)simm - s->min_off);
        if (s->speculative) {
            /* GUARANTEED VALID RAM/SCRATCHPAD STORE BASE -> 1 SINGLE R5900 STORE! */
            int sval;
            if (swc2_direct) {
                emit(ee_lw(EE_V0, CPU_CP2_DATA((rt & 31u) == 15 ? 14 : (rt & 31u)), JIT_REG_CPU));
                sval = EE_V0;
            } else if (!is_swc2 && rt == 0) {
                sval = EE_ZERO;
            } else if (!is_swc2 && !src) {
                emit(ee_lw(EE_V0, CPU_REG(rt), JIT_REG_CPU));
                sval = EE_V0;
            } else {
                sval = src;
            }
            emit_store_op(sval, rel, s->ee_reg, size);
            return;
        }
        uint32_t *br_miss = code_ptr;
        emit(ee_beq(s->ee_reg, EE_ZERO, 0));
        int sval;
        if (swc2_direct) {
            /* Fold GTE data load right into the beq delay slot! */
            emit(ee_lw(EE_V0, CPU_CP2_DATA((rt & 31u) == 15 ? 14 : (rt & 31u)), JIT_REG_CPU));
            sval = EE_V0;
        } else if (!is_swc2 && rt == 0) {
            emit(ee_nop());
            sval = EE_ZERO;
        } else if (!is_swc2 && !src) {
            /* Fold unmapped GPR load right into the beq delay slot! */
            emit(ee_lw(EE_V0, CPU_REG(rt), JIT_REG_CPU));
            sval = EE_V0;
        } else {
            emit(ee_nop());
            sval = src;
        }
        emit_store_op(sval, rel, s->ee_reg, size);

        ctx->has_runtime_calls = 1;
        ColdMemEntry *e = &ctx->cold_mem[ctx->num_cold_mem++];
        *e = (ColdMemEntry){
            .branches = { br_miss }, .num_branches = 1, .return_point = code_ptr,
            .func_addr = slow_fn, .psx_pc = in->pc, .cycle_offset = in->cycle_before,
            .simm = simm, .kind = is_swc2 ? 5 : 1, .size = (uint8_t)size,
            .has_abort = (size >= 2) ? 1 : 0, .rs_psx = (uint8_t)rs, .rt_psx = (uint8_t)rt,
            .addr_in_t8 = 0,
            .val_in_t9 = (is_swc2 && ((rt & 31u) == 28 || (rt & 31u) == 29)) ? 1 : 0
        };
        return;
    }

    /* Load source value if needed */
    int sval;
    if (swc2_direct) {
        emit(ee_lw(EE_V0, CPU_CP2_DATA((rt & 31u) == 15 ? 14 : (rt & 31u)), JIT_REG_CPU));
        sval = EE_V0;
    } else if (is_swc2) {
        sval = EE_T9;
    } else if (rt == 0) {
        sval = EE_ZERO;
    } else if (src) {
        sval = src;
    } else {
        emit(ee_lw(EE_V0, CPU_REG(rt), JIT_REG_CPU));
        sval = EE_V0;
    }

    /* 2. Compile-Time Constant Address Store */
    if ((in->flags & IR_INSN_RS_CONST) && ctx->ir->isc_skip) {
        uint32_t addr = in->const_rs + (uint32_t)(int32_t)simm;
        uint32_t phys = addr & 0x1FFFFFFFu;
        if (phys >= 0x1F800000u && phys + (uint32_t)size <= 0x1F800400u &&
            (phys & (uint32_t)(size - 1)) == 0) {
            emit_imm32(EE_T8, (uint32_t)((uintptr_t)scratchpad_buf + (phys & 0x3FFu)));
            emit_store_op(sval, 0, EE_T8, size);
            return;
        }
        if (jit_store_window_active && phys < 4u * PSX_RAM_SIZE &&
            (phys & (uint32_t)(size - 1)) == 0) {
            emit_imm32(EE_T8, store_window_base | (phys & (PSX_RAM_SIZE - 1u)));
            emit_store_op(sval, 0, EE_T8, size);
            return;
        }
    }

    /* 3. General Variable Store */
    int base = use_reg(ctx, rs, EE_T8);
    if (simm != 0) emit(ee_addiu(EE_T8, base, simm));
    else if (base != EE_T8) emit(ee_move(EE_T8, base));

    uint32_t *br_isc = NULL, *br_align = NULL, *br_range = NULL;
    if (!ctx->ir->isc_skip) {
        emit(ee_lw(EE_AT, CPU_COP0(PSX_COP0_SR), JIT_REG_CPU));
        emit(ee_srl(EE_AT, EE_AT, 16));
        emit(ee_andi(EE_AT, EE_AT, 1u));
        br_isc = code_ptr;
        emit(ee_bne(EE_AT, EE_ZERO, 0));
        emit(ee_nop());
    }
    if (size > 1 && !(in->flags & IR_INSN_SKIP_ALIGN)) {
        emit(ee_andi(EE_AT, EE_T8, (uint16_t)(size - 1)));
        br_align = code_ptr;
        emit(ee_bne(EE_AT, EE_ZERO, 0));
        emit(ee_and(EE_AT, EE_T8, JIT_REG_MASK)); /* delay: phys */
    } else {
        emit(ee_and(EE_AT, EE_T8, JIT_REG_MASK));
    }

    if (jit_store_window_active) {
        emit(ee_srl(EE_V1, EE_AT, 23));
        br_range = code_ptr;
        emit(ee_bne(EE_V1, EE_ZERO, 0));
        emit(ee_lui(EE_A0, (uint16_t)(store_window_base >> 16))); /* delay */
        emit(ee_or(EE_A0, EE_AT, EE_A0));
        emit_store_op(sval, 0, EE_A0, size);
    } else {
        /* Fallback when store_window not open (e.g. isolated verify.c): check RAM + SMC watch */
        emit(ee_srl(EE_V1, EE_AT, 21));
        br_range = code_ptr;
        emit(ee_bne(EE_V1, EE_ZERO, 0));
        emit(ee_addu(EE_A0, EE_AT, JIT_REG_RAM)); /* delay */
        emit_store_op(sval, 0, EE_A0, size);
        /* Software SMC watch check */
        emit(ee_srl(EE_V1, EE_AT, 2));
        emit_imm32(EE_A0, (uint32_t)(uintptr_t)jit_ram_code_words);
        emit(ee_addu(EE_A0, EE_A0, EE_V1));
        emit(ee_lbu(EE_V1, 0, EE_A0));
        uint32_t *smc_skip = code_ptr;
        emit(ee_beq(EE_V1, EE_ZERO, 0));
        emit(ee_nop());
        emit(ee_srl(EE_A0, EE_AT, 2));
        emit(ee_sll(EE_A0, EE_A0, 2));
        emit_call_c_lite(ctx, (uintptr_t)jit_smc_handler);
        ee_patch_branch(smc_skip, code_ptr);
    }

    ctx->has_runtime_calls = 1;
    ColdMemEntry *e = &ctx->cold_mem[ctx->num_cold_mem++];
    memset(e, 0, sizeof *e);
    if (br_isc) e->branches[e->num_branches++] = br_isc;
    if (br_align) e->branches[e->num_branches++] = br_align;
    if (br_range) e->spad_branch = br_range;
    e->return_point = code_ptr;
    e->func_addr = slow_fn;
    e->psx_pc = in->pc;
    e->cycle_offset = in->cycle_before;
    e->simm = simm;
    e->kind = is_swc2 ? 5 : 1;
    e->size = (uint8_t)size;
    e->has_abort = (size >= 2) ? 1 : 0;
    e->rs_psx = (uint8_t)rs;
    e->rt_psx = (uint8_t)rt;
    e->addr_in_t8 = 1;
    if (is_swc2 && ((rt & 31u) == 28 || (rt & 31u) == 29))
        e->val_in_t9 = 1;
}

static void emit_mem_lwx(EmitCtx *ctx, const IrInsn *in, bool is_left, bool lwx_merge)
{
    unsigned rs = psx_rs(in->word);
    unsigned rt = psx_rt(in->word);
    int16_t simm = psx_simm(in->word);
    bool defer = (in->load_out_reg != 0);

    int base = use_reg(ctx, rs, EE_T8);
    if (simm != 0) emit(ee_addiu(EE_T8, base, simm));
    else if (base != EE_T8) emit(ee_move(EE_T8, base));

    emit(ee_and(EE_AT, EE_T8, JIT_REG_MASK));
    emit(ee_srl(EE_A0, EE_AT, 21));
    uint32_t *br_range = code_ptr;
    emit(ee_bne(EE_A0, EE_ZERO, 0));
    emit(ee_addu(EE_AT, EE_AT, JIT_REG_RAM)); /* delay */

    /* Load merge base into V0 */
    if (lwx_merge)
        emit(ee_lw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
    else
        load_reg_into(ctx, EE_V0, rt);

    emit(is_left ? ee_lwl(EE_V0, 0, EE_AT) : ee_lwr(EE_V0, 0, EE_AT));
    if (defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
    else if (rt != 0) store_reg(ctx, rt, EE_V0);

    ctx->has_runtime_calls = 1;
    ColdMemEntry *e = &ctx->cold_mem[ctx->num_cold_mem++];
    *e = (ColdMemEntry){
        .branches = { br_range }, .num_branches = 1, .return_point = code_ptr,
        .func_addr = is_left ? (uintptr_t)Helper_LWL : (uintptr_t)Helper_LWR,
        .psx_pc = in->pc, .cycle_offset = in->cycle_before, .simm = simm,
        .kind = 2, .size = 4, .load_defer = defer ? 1 : 0,
        .rs_psx = (uint8_t)rs, .rt_psx = (uint8_t)rt, .addr_in_t8 = 1,
        .lwx_pending = lwx_merge ? 1 : 0
    };
}

static void emit_mem_swx(EmitCtx *ctx, const IrInsn *in, bool is_left)
{
    unsigned rs = psx_rs(in->word);
    unsigned rt = psx_rt(in->word);
    int16_t simm = psx_simm(in->word);

    int base = use_reg(ctx, rs, EE_T8);
    if (simm != 0) emit(ee_addiu(EE_T8, base, simm));
    else if (base != EE_T8) emit(ee_move(EE_T8, base));
    load_reg_into(ctx, EE_T9, rt);

    uint32_t *br_isc = NULL, *br_range = NULL;
    if (!ctx->ir->isc_skip) {
        emit(ee_lw(EE_AT, CPU_COP0(PSX_COP0_SR), JIT_REG_CPU));
        emit(ee_srl(EE_AT, EE_AT, 16));
        emit(ee_andi(EE_AT, EE_AT, 1u));
        br_isc = code_ptr;
        emit(ee_bne(EE_AT, EE_ZERO, 0));
        emit(ee_nop());
    }

    emit(ee_and(EE_AT, EE_T8, JIT_REG_MASK));
    emit(ee_srl(EE_A0, EE_AT, 21));
    br_range = code_ptr;
    emit(ee_bne(EE_A0, EE_ZERO, 0));
    emit(ee_addu(EE_A0, EE_AT, JIT_REG_RAM)); /* delay */

    emit(is_left ? ee_swl(EE_T9, 0, EE_A0) : ee_swr(EE_T9, 0, EE_A0));
    /* Check SMC watch for the word touched by SWL/SWR */
    emit(ee_srl(EE_V1, EE_AT, 2));
    emit_imm32(EE_A0, (uint32_t)(uintptr_t)jit_ram_code_words);
    emit(ee_addu(EE_A0, EE_A0, EE_V1));
    emit(ee_lbu(EE_V1, 0, EE_A0));
    uint32_t *smc_skip = code_ptr;
    emit(ee_beq(EE_V1, EE_ZERO, 0));
    emit(ee_nop());
    emit(ee_srl(EE_A0, EE_AT, 2));
    emit(ee_sll(EE_A0, EE_A0, 2));
    emit_call_c_lite(ctx, (uintptr_t)jit_smc_handler);
    ee_patch_branch(smc_skip, code_ptr);

    ctx->has_runtime_calls = 1;
    ColdMemEntry *e = &ctx->cold_mem[ctx->num_cold_mem++];
    memset(e, 0, sizeof *e);
    if (br_isc) e->branches[e->num_branches++] = br_isc;
    e->branches[e->num_branches++] = br_range;
    e->return_point = code_ptr;
    e->func_addr = is_left ? (uintptr_t)Helper_SWL : (uintptr_t)Helper_SWR;
    e->psx_pc = in->pc;
    e->cycle_offset = in->cycle_before;
    e->simm = simm;
    e->kind = 3;
    e->size = 4;
    e->rs_psx = (uint8_t)rs;
    e->rt_psx = (uint8_t)rt;
    e->addr_in_t8 = 1;
    e->val_in_t9 = 1;
}

/* ================================================================
 *  GTE (COP2) Emitter — Direct Wiring to Clean-Room gte-*.S Leaves
 * ================================================================ */
static void emit_gte_c_sf_lm(EmitCtx *ctx, void (*fn)(R3000CPU *, int, int), int sf, int lm, uint16_t cyc)
{
    emit(ee_move(EE_A0, JIT_REG_CPU));
    emit(ee_addiu(EE_A1, EE_ZERO, (int16_t)sf));
    emit(ee_addiu(EE_A2, EE_ZERO, (int16_t)lm));
    emit_flush_partial_cycles(cyc);
    emit_call_c_lite(ctx, (uintptr_t)fn);
}

static void emit_gte(EmitCtx *ctx, const IrInsn *in)
{
    uint32_t w = in->word;
    unsigned rs = psx_rs(w), rt = psx_rt(w), rd = psx_rd(w);
    bool defer = (in->load_out_reg != 0);

    if ((w & 0x02000000u) == 0) {
        unsigned rd5 = rd & 31u;
        if (rs == 0x00) { /* MFC2 */
            if (rd5 == 28 || rd5 == 29) {
                emit(ee_move(EE_A0, JIT_REG_CPU));
                emit(ee_addiu(EE_A1, EE_ZERO, (int16_t)rd5));
                emit_flush_partial_cycles(in->cycle_before);
                emit_call_c_lite(ctx, (uintptr_t)GTE_ReadData);
                if (defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
                else if (rt != 0) store_reg(ctx, rt, EE_V0);
            } else {
                int dst = defer ? EE_V0 : dst_reg(ctx, rt, EE_V0);
                unsigned slot = (rd5 == 15) ? 14 : rd5;
                emit(ee_lw(dst, CPU_CP2_DATA(slot), JIT_REG_CPU));
                if (defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
                else if (rt != 0) store_reg(ctx, rt, dst);
            }
        } else if (rs == 0x02) { /* CFC2 */
            int dst = defer ? EE_V0 : dst_reg(ctx, rt, EE_V0);
            emit(ee_lw(dst, CPU_CP2_CTRL(rd5), JIT_REG_CPU));
            if (defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
            else if (rt != 0) store_reg(ctx, rt, dst);
        } else if (rs == 0x04) { /* MTC2 */
            int src = use_reg(ctx, rt, EE_T8);
            emit_gte_write_data_val(ctx, rd5, src);
        } else if (rs == 0x06) { /* CTC2 */
            switch (rd5) {
            case 31:
                if (rt == 0) {
                    emit(ee_sw(EE_ZERO, CPU_CP2_CTRL(31), JIT_REG_CPU));
                } else {
                    int src = use_reg(ctx, rt, EE_T8);
                    emit(ee_lui(EE_AT, 0x7FFFu));
                    emit(ee_ori(EE_AT, EE_AT, 0xF000u));
                    emit(ee_and(EE_V0, src, EE_AT));
                    emit(ee_lui(EE_AT, 0x7F87u));
                    emit(ee_ori(EE_AT, EE_AT, 0xE000u));
                    emit(ee_and(EE_AT, EE_V0, EE_AT));
                    emit(ee_lui(EE_V1, 0x8000u));
                    emit(ee_or(EE_V1, EE_V0, EE_V1));
                    emit(ee_movn(EE_V0, EE_V1, EE_AT));
                    emit(ee_sw(EE_V0, CPU_CP2_CTRL(31), JIT_REG_CPU));
                }
                break;
            case 4: case 12: case 20: case 26: case 27: case 29: case 30: {
                int src = use_reg(ctx, rt, EE_T8);
                emit(ee_sll(EE_AT, src, 16));
                emit(ee_sra(EE_AT, EE_AT, 16));
                emit(ee_sw(EE_AT, CPU_CP2_CTRL(rd5), JIT_REG_CPU));
                break;
            }
            default: {
                int src = use_reg(ctx, rt, EE_T8);
                emit(ee_sw(src, CPU_CP2_CTRL(rd5), JIT_REG_CPU));
                break;
            }
            }
        }
        return;
    }

    /* GTE Compute Commands */
    uint32_t fn = w & 0x3Fu;
    int sf = (int)((w >> 19) & 1u);
    int lm = (int)((w >> 10) & 1u);

    switch (fn) {
    case 0x01: /* RTPS */
#ifdef PLATFORM_PS2
        if (sf) {
            emit(ee_addiu(EE_A1, EE_ZERO, lm ? 0 : -32768));
            emit(ee_jal((uintptr_t)jit_gte_rtps_sf1));
            emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
            return;
        }
#endif
        emit_gte_c_sf_lm(ctx, GTE_Inline_RTPS, sf, lm, in->cycle_before);
        return;
    case 0x06: /* NCLIP */
#ifdef PLATFORM_PS2
        emit(ee_jal((uintptr_t)jit_gte_nclip));
        emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(12)));
        return;
#else
        emit(ee_move(EE_A0, JIT_REG_CPU));
        emit_flush_partial_cycles(in->cycle_before);
        emit_call_c_lite(ctx, (uintptr_t)GTE_Inline_NCLIP);
        return;
#endif
    case 0x0C: /* OP */
#ifdef PLATFORM_PS2
        emit(ee_ori(EE_A1, EE_ZERO, (uint16_t)((sf & 1) | ((lm & 1) << 1))));
        emit(ee_jal((uintptr_t)jit_gte_op));
        emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
        return;
#else
        emit_gte_c_sf_lm(ctx, GTE_Inline_OP, sf, lm, in->cycle_before);
        return;
#endif
    case 0x10: /* DPCS */
#ifdef PLATFORM_PS2
    {
        static void (*const leaves[4])(void) = {
            jit_gte_dpcs_00, jit_gte_dpcs_01, jit_gte_dpcs_10, jit_gte_dpcs_11
        };
        emit(ee_jal((uintptr_t)leaves[(sf << 1) | lm]));
        emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
        return;
    }
#else
        emit_gte_c_sf_lm(ctx, GTE_Inline_DPCS, sf, lm, in->cycle_before);
        return;
#endif
    case 0x11: /* INTPL */
#ifdef PLATFORM_PS2
    {
        static void (*const leaves[4])(void) = {
            jit_gte_intpl_00, jit_gte_intpl_01, jit_gte_intpl_10, jit_gte_intpl_11
        };
        emit(ee_jal((uintptr_t)leaves[(sf << 1) | lm]));
        emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
        return;
    }
#else
        emit_gte_c_sf_lm(ctx, GTE_Inline_INTPL, sf, lm, in->cycle_before);
        return;
#endif
    case 0x12: /* MVMVA */
    {
        uint32_t mx = (w >> 17) & 3u, v = (w >> 15) & 3u, cv = (w >> 13) & 3u;
        uint32_t packed = (uint32_t)sf | ((uint32_t)lm << 1) | (mx << 2) | (v << 4) | (cv << 6);
#ifdef PLATFORM_PS2
        if (mx < 3 && cv != 2) {
            emit(ee_ori(EE_A1, EE_ZERO, (uint16_t)packed));
            emit(ee_jal((uintptr_t)jit_gte_mvmva_sf1));
            emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
            return;
        }
#endif
        emit(ee_move(EE_A0, JIT_REG_CPU));
        emit(ee_ori(EE_A1, EE_ZERO, (uint16_t)packed));
        emit_flush_partial_cycles(in->cycle_before);
        emit_call_c_lite(ctx, (uintptr_t)GTE_Inline_MVMVA);
        return;
    }
    case 0x13: /* NCDS */
#ifdef PLATFORM_PS2
        if (sf) {
            emit(ee_ori(EE_A1, EE_ZERO, (uint16_t)(lm | (0 << 1) | (2 << 2))));
            emit(ee_jal((uintptr_t)jit_gte_nc_sf1));
            emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
            return;
        }
#endif
        emit_gte_c_sf_lm(ctx, GTE_Inline_NCDS, sf, lm, in->cycle_before);
        return;
    case 0x14: emit_gte_c_sf_lm(ctx, GTE_Inline_CDP, sf, lm, in->cycle_before); return;
    case 0x16: /* NCDT */
#ifdef PLATFORM_PS2
        if (sf) {
            emit(ee_ori(EE_A1, EE_ZERO, (uint16_t)(lm | (1 << 1) | (2 << 2))));
            emit(ee_jal((uintptr_t)jit_gte_nc_sf1));
            emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
            return;
        }
#endif
        emit_gte_c_sf_lm(ctx, GTE_Inline_NCDT, sf, lm, in->cycle_before);
        return;
    case 0x1B: /* NCCS */
#ifdef PLATFORM_PS2
        if (sf) {
            emit(ee_ori(EE_A1, EE_ZERO, (uint16_t)(lm | (0 << 1) | (1 << 2))));
            emit(ee_jal((uintptr_t)jit_gte_nc_sf1));
            emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
            return;
        }
#endif
        emit_gte_c_sf_lm(ctx, GTE_Inline_NCCS, sf, lm, in->cycle_before);
        return;
    case 0x1C: emit_gte_c_sf_lm(ctx, GTE_Inline_CC, sf, lm, in->cycle_before); return;
    case 0x1E: /* NCS */
#ifdef PLATFORM_PS2
        if (sf) {
            emit(ee_ori(EE_A1, EE_ZERO, (uint16_t)(lm | (0 << 1) | (0 << 2))));
            emit(ee_jal((uintptr_t)jit_gte_nc_sf1));
            emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
            return;
        }
#endif
        emit_gte_c_sf_lm(ctx, GTE_Inline_NCS, sf, lm, in->cycle_before);
        return;
    case 0x20: /* NCT */
#ifdef PLATFORM_PS2
        if (sf) {
            emit(ee_ori(EE_A1, EE_ZERO, (uint16_t)(lm | (1 << 1) | (0 << 2))));
            emit(ee_jal((uintptr_t)jit_gte_nc_sf1));
            emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
            return;
        }
#endif
        emit_gte_c_sf_lm(ctx, GTE_Inline_NCT, sf, lm, in->cycle_before);
        return;
    case 0x28: /* SQR */
#ifdef PLATFORM_PS2
        emit(ee_ori(EE_A1, EE_ZERO, (uint16_t)((sf & 1) | ((lm & 1) << 1))));
        emit(ee_jal((uintptr_t)jit_gte_sqr));
        emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
        return;
#else
        emit_gte_c_sf_lm(ctx, GTE_Inline_SQR, sf, lm, in->cycle_before);
        return;
#endif
    case 0x29: emit_gte_c_sf_lm(ctx, GTE_Inline_DCPL, sf, lm, in->cycle_before); return;
    case 0x2A: emit_gte_c_sf_lm(ctx, GTE_Inline_DPCT, sf, lm, in->cycle_before); return;
    case 0x2D: /* AVSZ3 */
#ifdef PLATFORM_PS2
        emit(ee_jal((uintptr_t)jit_gte_avsz3));
        emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
        return;
#else
        emit(ee_move(EE_A0, JIT_REG_CPU));
        emit_flush_partial_cycles(in->cycle_before);
        emit_call_c_lite(ctx, (uintptr_t)GTE_Inline_AVSZ3);
        return;
#endif
    case 0x2E: /* AVSZ4 */
#ifdef PLATFORM_PS2
        emit(ee_jal((uintptr_t)jit_gte_avsz4));
        emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
        return;
#else
        emit(ee_move(EE_A0, JIT_REG_CPU));
        emit_flush_partial_cycles(in->cycle_before);
        emit_call_c_lite(ctx, (uintptr_t)GTE_Inline_AVSZ4);
        return;
#endif
    case 0x30: /* RTPT */
#ifdef PLATFORM_PS2
        if (sf) {
            emit(ee_addiu(EE_A1, EE_ZERO, lm ? 0 : -32768));
            emit(ee_jal((uintptr_t)jit_gte_rtpt_sf1));
            emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
            return;
        }
#endif
        emit_gte_c_sf_lm(ctx, GTE_Inline_RTPT, sf, lm, in->cycle_before);
        return;
    case 0x3D: /* GPF */
#ifdef PLATFORM_PS2
        emit(ee_addiu(EE_A1, EE_ZERO, lm ? 0 : -32768));
        emit(ee_jal((uintptr_t)(sf ? jit_gte_gpf_sf1 : jit_gte_gpf_sf0)));
        emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
        return;
#else
        emit_gte_c_sf_lm(ctx, GTE_Inline_GPF, sf, lm, in->cycle_before);
        return;
#endif
    case 0x3E: emit_gte_c_sf_lm(ctx, GTE_Inline_GPL, sf, lm, in->cycle_before); return;
    case 0x3F: /* NCCT */
#ifdef PLATFORM_PS2
        if (sf) {
            emit(ee_ori(EE_A1, EE_ZERO, (uint16_t)(lm | (1 << 1) | (1 << 2))));
            emit(ee_jal((uintptr_t)jit_gte_nc_sf1));
            emit(ee_addiu(EE_A0, JIT_REG_CPU, CPU_CP2_DATA(0)));
            return;
        }
#endif
        emit_gte_c_sf_lm(ctx, GTE_Inline_NCCT, sf, lm, in->cycle_before);
        return;
    default:
        emit_imm32(EE_A0, w);
        emit(ee_move(EE_A1, JIT_REG_CPU));
        emit_flush_partial_cycles(in->cycle_before);
        emit_call_c_lite(ctx, (uintptr_t)GTE_Execute);
        return;
    }
}

/* ================================================================
 *  Single Guest Instruction Emitter
 * ================================================================ */
static void emit_alu_insn(EmitCtx *ctx, const IrInsn *in, bool lwx_merge)
{
    uint32_t w = in->word;
    if (w == 0 || (in->flags & IR_INSN_DEAD))
        return;

    uint32_t op = psx_op(w);
    unsigned rs = psx_rs(w), rt = psx_rt(w), rd = psx_rd(w), sa = psx_sa(w);
    uint32_t fn = psx_fn(w);
    int16_t simm = psx_simm(w);
    uint16_t uimm = psx_uimm(w);

    /* Constant-folded pure ALU instruction! */
    if ((in->flags & IR_INSN_FOLDED) && !(op == 0x00 && (fn == 0x08 || fn == 0x09))) {
        unsigned dst = (op == 0x00) ? rd : rt;
        if (dst != 0) {
            int d = dst_reg(ctx, dst, EE_T8);
            emit_imm32(d, in->const_res);
            store_reg(ctx, dst, d);
        }
        return;
    }

    switch (op) {
    case 0x00: /* SPECIAL */
        switch (fn) {
        case 0x00: /* SLL */
        case 0x02: /* SRL */
        case 0x03: /* SRA */
            if (rd != 0) {
                int s = use_reg(ctx, rt, EE_T8);
                int d = dst_reg(ctx, rd, EE_T8);
                if (fn == 0x00) emit(ee_sll(d, s, (int)sa));
                else if (fn == 0x02) emit(ee_srl(d, s, (int)sa));
                else emit(ee_sra(d, s, (int)sa));
                store_reg(ctx, rd, d);
            }
            return;
        case 0x04: /* SLLV */
        case 0x06: /* SRLV */
        case 0x07: /* SRAV */
            if (rd != 0) {
                int s1 = use_reg(ctx, rt, EE_T8);
                int s2 = use_reg(ctx, rs, EE_T9);
                int d = dst_reg(ctx, rd, EE_T8);
                if (fn == 0x04) emit(ee_sllv(d, s1, s2));
                else if (fn == 0x06) emit(ee_srlv(d, s1, s2));
                else emit(ee_srav(d, s1, s2));
                store_reg(ctx, rd, d);
            }
            return;
        case 0x0C: /* SYSCALL */
            if (in->load_commit_reg != 0) {
                int d = dst_reg(ctx, in->load_commit_reg, EE_V0);
                emit(ee_lw(d, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
                store_reg(ctx, in->load_commit_reg, d);
            }
            emit_imm32(EE_A0, in->pc);
            emit_call_c_full(ctx, (uintptr_t)Helper_Syscall_Exception);
            return;
        case 0x0D: /* BREAK */
            if (in->load_commit_reg != 0) {
                int d = dst_reg(ctx, in->load_commit_reg, EE_V0);
                emit(ee_lw(d, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
                store_reg(ctx, in->load_commit_reg, d);
            }
            emit_imm32(EE_A0, in->pc);
            emit_call_c_full(ctx, (uintptr_t)Helper_Break_Exception);
            return;
        case 0x10: /* MFHI */
            if (rd != 0) {
                int d = dst_reg(ctx, rd, EE_T8);
                emit(ee_lw(d, CPU_HI, JIT_REG_CPU));
                store_reg(ctx, rd, d);
            }
            return;
        case 0x11: /* MTHI */
        {
            int s = use_reg(ctx, rs, EE_T8);
            emit(ee_sw(s, CPU_HI, JIT_REG_CPU));
            return;
        }
        case 0x12: /* MFLO */
            if (rd != 0) {
                int d = dst_reg(ctx, rd, EE_T8);
                emit(ee_lw(d, CPU_LO, JIT_REG_CPU));
                store_reg(ctx, rd, d);
            }
            return;
        case 0x13: /* MTLO */
        {
            int s = use_reg(ctx, rs, EE_T8);
            emit(ee_sw(s, CPU_LO, JIT_REG_CPU));
            return;
        }
        case 0x18: /* MULT */
        case 0x19: /* MULTU */
        {
            int s1 = use_reg(ctx, rs, EE_T8);
            int s2 = use_reg(ctx, rt, EE_T9);
            emit(fn == 0x18 ? ee_mult(s1, s2) : ee_multu(s1, s2));
            emit(ee_mflo(EE_AT));
            emit(ee_sw(EE_AT, CPU_LO, JIT_REG_CPU));
            emit(ee_mfhi(EE_AT));
            emit(ee_sw(EE_AT, CPU_HI, JIT_REG_CPU));
            return;
        }
        case 0x1A: /* DIV (exact PS1 divide-by-zero & INT_MIN/-1 semantics!) */
        {
            int s1 = use_reg(ctx, rs, EE_T8);
            int s2 = use_reg(ctx, rt, EE_T9);
            emit(ee_div(s1, s2));
            /* divz lo = (s1 >= 0) ? -1 : 1  ==  ~((s1 >> 31) << 1) */
            emit(ee_sra(EE_AT, s1, 31));
            emit(ee_sll(EE_AT, EE_AT, 1));
            emit(ee_nor(EE_AT, EE_AT, EE_ZERO));
            emit(ee_mflo(EE_V0));
            emit(ee_movz(EE_V0, EE_AT, s2));
            emit(ee_sw(EE_V0, CPU_LO, JIT_REG_CPU));
            emit(ee_mfhi(EE_V0));
            emit(ee_movz(EE_V0, s1, s2));
            emit(ee_sw(EE_V0, CPU_HI, JIT_REG_CPU));
            return;
        }
        case 0x1B: /* DIVU (exact PS1 divide-by-zero: lo = 0xFFFFFFFF, hi = rs) */
        {
            int s1 = use_reg(ctx, rs, EE_T8);
            int s2 = use_reg(ctx, rt, EE_T9);
            emit(ee_divu(s1, s2));
            emit(ee_addiu(EE_AT, EE_ZERO, -1));
            emit(ee_mflo(EE_V0));
            emit(ee_movz(EE_V0, EE_AT, s2));
            emit(ee_sw(EE_V0, CPU_LO, JIT_REG_CPU));
            emit(ee_mfhi(EE_V0));
            emit(ee_movz(EE_V0, s1, s2));
            emit(ee_sw(EE_V0, CPU_HI, JIT_REG_CPU));
            return;
        }
        case 0x20: /* ADD */
        case 0x22: /* SUB */
        {
            int s1 = use_reg(ctx, rs, EE_T8);
            int s2 = use_reg(ctx, rt, EE_T9);
            if (in->flags & IR_INSN_NO_OVF) {
                if (rd != 0) {
                    int d = dst_reg(ctx, rd, EE_T8);
                    emit(fn == 0x20 ? ee_addu(d, s1, s2) : ee_subu(d, s1, s2));
                    store_reg(ctx, rd, d);
                }
                return;
            }
            /* Zero-spill exact 64-bit signed overflow check! */
            emit(ee_sll(EE_V0, s1, 0));
            emit(ee_sll(EE_V1, s2, 0));
            emit(fn == 0x20 ? ee_daddu(EE_AT, EE_V0, EE_V1) : ee_dsubu(EE_AT, EE_V0, EE_V1));
            emit(ee_sll(EE_V0, EE_AT, 0));
            ColdOvfEntry *oe = &ctx->cold_ovf[ctx->num_cold_ovf++];
            oe->branch = code_ptr;
            oe->psx_pc = in->pc;
            oe->cycle_offset = in->cycle_before;
            oe->pending_load_reg = in->load_commit_reg;
            emit(ee_bne(EE_V0, EE_AT, 0));
            emit(ee_nop());
            if (rd != 0)
                store_reg(ctx, rd, EE_V0);
            return;
        }
        case 0x21: /* ADDU */
        case 0x23: /* SUBU */
        case 0x24: /* AND */
        case 0x25: /* OR */
        case 0x26: /* XOR */
        case 0x27: /* NOR */
        case 0x2A: /* SLT */
        case 0x2B: /* SLTU */
            if (rd != 0) {
                int s1 = use_reg(ctx, rs, EE_T8);
                int s2 = use_reg(ctx, rt, EE_T9);
                int d = dst_reg(ctx, rd, EE_T8);
                switch (fn) {
                case 0x21: emit(ee_addu(d, s1, s2)); break;
                case 0x23: emit(ee_subu(d, s1, s2)); break;
                case 0x24: emit(ee_and(d, s1, s2));  break;
                case 0x25: emit(ee_or(d, s1, s2));   break;
                case 0x26: emit(ee_xor(d, s1, s2));  break;
                case 0x27: emit(ee_nor(d, s1, s2));  break;
                case 0x2A: emit(ee_slt(d, s1, s2));  break;
                case 0x2B: emit(ee_sltu(d, s1, s2)); break;
                }
                store_reg(ctx, rd, d);
            }
            return;
        default:
            return;
        }

    case 0x03: /* Inlined JAL link write: $ra = pc + 8 */
    {
        int d = dst_reg(ctx, 31, EE_T8);
        emit_imm32(d, in->pc + 8u);
        store_reg(ctx, 31, d);
        return;
    }

    case 0x08: /* ADDI */
    {
        int s1 = use_reg(ctx, rs, EE_T8);
        if (in->flags & IR_INSN_NO_OVF) {
            if (rt != 0) {
                int d = dst_reg(ctx, rt, EE_T8);
                emit(ee_addiu(d, s1, simm));
                store_reg(ctx, rt, d);
            }
            return;
        }
        /* Zero-spill exact 64-bit signed overflow check! */
        emit(ee_sll(EE_V0, s1, 0));
        emit(ee_daddiu(EE_AT, EE_V0, simm));
        emit(ee_sll(EE_V0, EE_AT, 0));
        ColdOvfEntry *oe = &ctx->cold_ovf[ctx->num_cold_ovf++];
        oe->branch = code_ptr;
        oe->psx_pc = in->pc;
        oe->cycle_offset = in->cycle_before;
        oe->pending_load_reg = in->load_commit_reg;
        emit(ee_bne(EE_V0, EE_AT, 0));
        emit(ee_nop());
        if (rt != 0)
            store_reg(ctx, rt, EE_V0);
        return;
    }
    case 0x09: /* ADDIU */
    case 0x0A: /* SLTI */
    case 0x0B: /* SLTIU */
    case 0x0C: /* ANDI */
    case 0x0D: /* ORI */
    case 0x0E: /* XORI */
        if (rt != 0) {
            int s = use_reg(ctx, rs, EE_T8);
            int d = dst_reg(ctx, rt, EE_T8);
            switch (op) {
            case 0x09: emit(ee_addiu(d, s, simm)); break;
            case 0x0A: emit(ee_slti(d, s, simm));  break;
            case 0x0B: emit(ee_sltiu(d, s, simm)); break;
            case 0x0C: emit(ee_andi(d, s, uimm));  break;
            case 0x0D: emit(ee_ori(d, s, uimm));   break;
            case 0x0E: emit(ee_xori(d, s, uimm));  break;
            }
            store_reg(ctx, rt, d);
        }
        return;
    case 0x0F: /* LUI */
        if (rt != 0) {
            int d = dst_reg(ctx, rt, EE_T8);
            emit(ee_lui(d, uimm));
            store_reg(ctx, rt, d);
        }
        return;

    case 0x10: /* COP0 */
        if (rs == 0x00) { /* MFC0 */
            bool defer = (in->load_out_reg != 0);
            int d = defer ? EE_V0 : dst_reg(ctx, rt, EE_V0);
            emit(ee_lw(d, CPU_COP0(rd), JIT_REG_CPU));
            if (defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
            else if (rt != 0) store_reg(ctx, rt, d);
        } else if (rs == 0x04) { /* MTC0 */
            int s = use_reg(ctx, rt, EE_T8);
            if (rd == PSX_COP0_SR) {
                ctx->cu2_checked = 0;
                emit(ee_move(EE_A0, s));
                emit_call_c_lite(ctx, (uintptr_t)jit_mtc0_sr_helper);
                uint32_t *br_no_isc = code_ptr;
                emit(ee_beq(EE_V0, EE_ZERO, 0));
                emit(ee_nop());
                /* SR.IsC toggled: exit cleanly with exact cycles so C flushes code cache! */
                emit_restore_borrows(ctx, true);
                emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC,
                              (int16_t)-(int32_t)(in->cycle_before + in->cycle_cost)));
                emit_imm32(EE_T8, in->pc + 4u);
                emit(ee_sw(EE_T8, CPU_PC, JIT_REG_CPU));
                emit(ee_j((uintptr_t)jit_abort_trampoline_addr));
                emit(ee_nop());
                ee_patch_branch(br_no_isc, code_ptr);
            } else {
                emit(ee_sw(s, CPU_COP0(rd), JIT_REG_CPU));
            }
        } else if (rs == 0x10 && fn == 0x10) { /* RFE */
            emit(ee_lw(EE_T8, CPU_COP0(PSX_COP0_SR), JIT_REG_CPU));
            emit(ee_srl(EE_T9, EE_T8, 2));
            emit(ee_andi(EE_T9, EE_T9, 0x0Fu));
            emit(ee_srl(EE_T8, EE_T8, 4));
            emit(ee_sll(EE_T8, EE_T8, 4));
            emit(ee_or(EE_T8, EE_T8, EE_T9));
            emit(ee_sw(EE_T8, CPU_COP0(PSX_COP0_SR), JIT_REG_CPU));
            emit(ee_lw(EE_AT, CPU_IRQ_PENDING, JIT_REG_CPU));
            emit(ee_and(EE_AT, EE_AT, EE_T8));
            emit(ee_andi(EE_AT, EE_AT, 1u));
            emit(ee_sw(EE_AT, CPU_IRQ_PENDING_FAST, JIT_REG_CPU));
        }
        return;

    case 0x11: emit_cu_check(ctx, 1, in->pc, in->cycle_before); return;
    case 0x12: emit_cu_check(ctx, 2, in->pc, in->cycle_before); emit_gte(ctx, in); return;
    case 0x13: emit_cu_check(ctx, 3, in->pc, in->cycle_before); return;

    case 0x20: emit_mem_load(ctx, in, 1, true,  false); return;
    case 0x21: emit_mem_load(ctx, in, 2, true,  false); return;
    case 0x22: emit_mem_lwx(ctx, in, true,  lwx_merge); return;
    case 0x23: emit_mem_load(ctx, in, 4, true,  false); return;
    case 0x24: emit_mem_load(ctx, in, 1, false, false); return;
    case 0x25: emit_mem_load(ctx, in, 2, false, false); return;
    case 0x26: emit_mem_lwx(ctx, in, false, lwx_merge); return;
    case 0x28: emit_mem_store(ctx, in, 1, false); return;
    case 0x29: emit_mem_store(ctx, in, 2, false); return;
    case 0x2A: emit_mem_swx(ctx, in, true);  return;
    case 0x2B: emit_mem_store(ctx, in, 4, false); return;
    case 0x2E: emit_mem_swx(ctx, in, false); return;

    case 0x30: emit_cu_check(ctx, 0, in->pc, in->cycle_before); return;
    case 0x31: emit_cu_check(ctx, 1, in->pc, in->cycle_before); return;
    case 0x32: emit_cu_check(ctx, 2, in->pc, in->cycle_before); emit_mem_load(ctx, in, 4, true, true); return;
    case 0x33: emit_cu_check(ctx, 3, in->pc, in->cycle_before); return;
    case 0x38: emit_cu_check(ctx, 0, in->pc, in->cycle_before); return;
    case 0x39: emit_cu_check(ctx, 1, in->pc, in->cycle_before); return;
    case 0x3A: emit_cu_check(ctx, 2, in->pc, in->cycle_before); emit_mem_store(ctx, in, 4, true); return;
    case 0x3B: emit_cu_check(ctx, 3, in->pc, in->cycle_before); return;
    default: return;
    }
}

/* ================================================================
 *  Branch Condition Evaluation & Region Exit Emitters
 * ================================================================ */
static void emit_eval_branch_cond(EmitCtx *ctx, const IrBlock *blk, int cond_reg)
{
    int s1 = use_reg(ctx, blk->branch_rs, EE_T8);
    switch (blk->branch_op) {
    case 0x04: /* BEQ */
    {
        int s2 = use_reg(ctx, blk->branch_rt, EE_T9);
        emit(ee_xor(EE_AT, s1, s2));
        emit(ee_sltiu(cond_reg, EE_AT, 1));
        break;
    }
    case 0x05: /* BNE */
    {
        int s2 = use_reg(ctx, blk->branch_rt, EE_T9);
        emit(ee_xor(EE_AT, s1, s2));
        emit(ee_sltu(cond_reg, EE_ZERO, EE_AT));
        break;
    }
    case 0x06: /* BLEZ: s1 <= 0  <=>  !(0 < s1)  <=>  slt(0, s1) ^ 1 */
        emit(ee_slt(EE_AT, EE_ZERO, s1));
        emit(ee_xori(cond_reg, EE_AT, 1));
        break;
    case 0x07: /* BGTZ: s1 > 0  <=>  slt(0, s1) */
        emit(ee_slt(cond_reg, EE_ZERO, s1));
        break;
    case 0x01: /* REGIMM */
        if (blk->branch_rt == 0x00 || blk->branch_rt == 0x10) { /* BLTZ / BLTZAL */
            emit(ee_slt(cond_reg, s1, EE_ZERO));
        } else { /* BGEZ / BGEZAL */
            emit(ee_slt(EE_AT, s1, EE_ZERO));
            emit(ee_xori(cond_reg, EE_AT, 1));
        }
        break;
    default:
        emit(ee_move(cond_reg, EE_ZERO));
        break;
    }
}

/* Emit a direct native conditional branch (when delay slot did not modify rs/rt!) */
static uint32_t *emit_direct_branch(EmitCtx *ctx, const IrBlock *blk, bool invert, const uint32_t *target)
{
    int s1 = use_reg(ctx, blk->branch_rs, EE_T8);
    int16_t off = target ? (int16_t)(target - code_ptr - 1) : 0;
    uint32_t *bp = code_ptr;
    switch (blk->branch_op) {
    case 0x04: {
        int s2 = use_reg(ctx, blk->branch_rt, EE_T9);
        bp = code_ptr;
        off = target ? (int16_t)(target - bp - 1) : 0;
        emit(invert ? ee_bne(s1, s2, off) : ee_beq(s1, s2, off));
        break;
    }
    case 0x05: {
        int s2 = use_reg(ctx, blk->branch_rt, EE_T9);
        bp = code_ptr;
        off = target ? (int16_t)(target - bp - 1) : 0;
        emit(invert ? ee_beq(s1, s2, off) : ee_bne(s1, s2, off));
        break;
    }
    case 0x06:
        emit(invert ? ee_bgtz(s1, off) : ee_blez(s1, off));
        break;
    case 0x07:
        emit(invert ? ee_blez(s1, off) : ee_bgtz(s1, off));
        break;
    case 0x01:
        if (blk->branch_rt == 0x00 || blk->branch_rt == 0x10)
            emit(invert ? ee_bgez(s1, off) : ee_bltz(s1, off));
        else
            emit(invert ? ee_bltz(s1, off) : ee_bgez(s1, off));
        break;
    default:
        emit(ee_beq(EE_ZERO, EE_ZERO, off));
        break;
    }
    return bp;
}

static bool slot_clobbers_branch_cond(uint32_t dw, const IrBlock *blk)
{
    if (dw == 0) return false;
    uint32_t dop = psx_op(dw);
    /* If delay slot writes branch_rs or branch_rt (or is a link branch), cannot delay cond! */
    if (blk->branch_op == 0x01 && (blk->branch_rt == 0x10 || blk->branch_rt == 0x11))
        return true;
    unsigned dst = 0;
    if (dop == 0x00) {
        uint32_t fn = psx_fn(dw);
        if (fn == 0x0C || fn == 0x0D) return true;
        if (fn <= 0x07 || fn == 0x09 || fn == 0x10 || fn == 0x12 || (fn >= 0x20 && fn <= 0x2B))
            dst = psx_rd(dw);
    } else if ((dop >= 0x08 && dop <= 0x0F) || (dop >= 0x20 && dop <= 0x26)) {
        dst = psx_rt(dw);
    } else if (dop == 0x10 || dop == 0x12) {
        if (!(dw & 0x02000000u) && (psx_rs(dw) == 0 || psx_rs(dw) == 2))
            dst = psx_rt(dw);
    }
    if (dst == 0) return false;
    if (dst == blk->branch_rs) return true;
    if ((blk->branch_op == 0x04 || blk->branch_op == 0x05) && dst == blk->branch_rt)
        return true;
    return false;
}

static bool slot_safe_for_a2_cond(uint32_t dw)
{
    if (!jit_register_branch_condition) return false;
    if (dw == 0) return true;
    uint32_t dop = psx_op(dw);
    if (dop == 0x00) {
        uint32_t fn = psx_fn(dw);
        return fn != 0x0C && fn != 0x0D;
    }
    return (dop >= 0x08 && dop <= 0x0F);
}

static void emit_external_exit(EmitCtx *ctx, uint32_t target_pc, uint16_t cycles,
                               uint8_t exit_load_reg, bool is_jr,
                               bool jr_has_pred, uint32_t jr_pred_pc, bool abort_only)
{
    emit_restore_borrows(ctx, true);

    /* Unresolved load in branch/jump delay slot -> fast load-chain dispatch! */
    if (exit_load_reg != 0) {
        emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)cycles));
        if (is_jr) emit(ee_lw(EE_T8, CPU_PC, JIT_REG_CPU));
        else emit_imm32(EE_T8, target_pc);
        emit(ee_sw(EE_T8, CPU_PC, JIT_REG_CPU));
        emit(ee_lw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));

        uint32_t *br_cyc = code_ptr;
        emit(ee_blez(JIT_REG_CYC, 0));
        emit(ee_nop());

        emit_imm32(EE_A1, 1u << exit_load_reg);
        emit(ee_jal((uintptr_t)jit_load_chain_dispatch_addr));
        emit(ee_nop());

        uint32_t *br_miss = code_ptr;
        emit(ee_beq(EE_T9, EE_ZERO, 0));
        emit(ee_nop());

        /* Target block first insn is independent of exit_load_reg: commit & jump! */
        if (jit_pinned_ee[exit_load_reg])
            emit(ee_move(jit_pinned_ee[exit_load_reg], EE_V0));
        else
            emit(ee_sw(EE_V0, CPU_REG(exit_load_reg), JIT_REG_CPU));
        emit(ee_jr(EE_T9));
        emit(ee_nop());

        /* Fallback: save load_delay_reg/val and return to C */
        ee_patch_branch(br_cyc, code_ptr);
        ee_patch_branch(br_miss, code_ptr);
        emit(ee_addiu(EE_AT, EE_ZERO, (int16_t)exit_load_reg));
        emit(ee_sw(EE_AT, CPU_LOAD_DELAY_REG, JIT_REG_CPU));
        emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
        emit(ee_j((uintptr_t)jit_abort_trampoline_addr));
        emit(ee_nop());
        return;
    }

    if (is_jr) {
        emit(ee_lw(EE_T8, CPU_PC, JIT_REG_CPU));
        if (jr_has_pred) {
            emit_imm32(EE_AT, jr_pred_pc);
            uint32_t *br_mispred = code_ptr;
            emit(ee_bne(EE_T8, EE_AT, 0));
            emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)cycles)); /* delay: both paths */
            if (!ctx->has_runtime_calls) {
                emit(ee_blez(JIT_REG_CYC, 2));
                emit(ee_nop());
                jit_emit_direct_link(jr_pred_pc);
                emit(ee_j((uintptr_t)jit_abort_trampoline_addr));
                emit(ee_nop());
            } else {
                emit(ee_blez(JIT_REG_CYC, 3));
                emit(ee_lw(EE_AT, CPU_IRQ_PENDING_FAST, JIT_REG_CPU));
                emit(ee_beq(EE_AT, EE_ZERO, 3));
                emit(ee_nop());
                emit(ee_j((uintptr_t)jit_abort_trampoline_addr));
                emit(ee_nop());
                jit_emit_direct_link(jr_pred_pc);
            }
            ee_patch_branch(br_mispred, code_ptr);
            emit(ee_j((uintptr_t)jit_jr_dispatch_addr));
            emit(ee_nop());
        } else {
            emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)cycles));
            emit(ee_j((uintptr_t)jit_jr_dispatch_addr));
            emit(ee_nop());
        }
        return;
    }

    if (abort_only) {
        emit_imm32(EE_T8, target_pc);
        emit(ee_sw(EE_T8, CPU_PC, JIT_REG_CPU));
        emit(ee_j((uintptr_t)jit_abort_trampoline_addr));
        emit(ee_nop());
        return;
    }

    emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)cycles));
    emit_imm32(EE_T8, target_pc);
    if (!ctx->has_runtime_calls) {
        emit(ee_blez(JIT_REG_CYC, 3));
        emit(ee_sw(EE_T8, CPU_PC, JIT_REG_CPU)); /* delay: always stores cpu.pc */
        jit_emit_direct_link(target_pc);
        emit(ee_j((uintptr_t)jit_abort_trampoline_addr));
        emit(ee_nop());
    } else {
        emit(ee_sw(EE_T8, CPU_PC, JIT_REG_CPU));
        emit(ee_blez(JIT_REG_CYC, 4));
        emit(ee_lw(EE_AT, CPU_IRQ_PENDING_FAST, JIT_REG_CPU)); /* delay: FREE! */
        emit(ee_bne(EE_AT, EE_ZERO, 2));
        emit(ee_nop());
        jit_emit_direct_link(target_pc);
        emit(ee_j((uintptr_t)jit_abort_trampoline_addr));
        emit(ee_nop());
    }

}

/* Queue a deferred cold exit stub (for taken branches & loop cycle exits!) */
static ColdExitEntry *queue_cold_exit(EmitCtx *ctx, uint32_t target_pc, uint16_t cycles,
                                      uint8_t exit_load_reg, bool abort_only)
{
    ColdExitEntry *ce = &ctx->cold_exits[ctx->num_cold_exits++];
    memset(ce, 0, sizeof *ce);
    ce->target_pc = target_pc;
    ce->cycles = cycles;
    ce->exit_load_reg = exit_load_reg;
    ce->is_abort_only = abort_only ? 1 : 0;
    return ce;
}

/* ================================================================
 *  Cold Slow-Path Emitters (at end of region to keep hot body dense)
 * ================================================================ */
static void emit_all_cold_stubs(EmitCtx *ctx)
{
    /* 1. Deferred branch & loop-expired exits */
    for (unsigned i = 0; i < ctx->num_cold_exits; ++i) {
        ColdExitEntry *ce = &ctx->cold_exits[i];
        for (unsigned b = 0; b < ce->num_branches; ++b)
            ee_patch_branch(ce->branches[b], code_ptr);
        emit_external_exit(ctx, ce->target_pc, ce->cycles, ce->exit_load_reg,
                           ce->is_jr != 0, ce->jr_has_pred != 0, ce->jr_pred_pc,
                           ce->is_abort_only != 0);
    }

    /* 2. Memory slow paths (inline Scratchpad fast path first, then MMIO C helper!) */
    for (unsigned i = 0; i < ctx->num_cold_mem; ++i) {
        ColdMemEntry *e = &ctx->cold_mem[i];

        /* Inline PS1 Scratchpad fast path (0x1F800000..0x1F8003FF) when align & IsC already passed!
         * Saves ~65 EE cycles per scratchpad store (MGS $sp stack, Tekken 3 3D buffers, street.bin)! */
        if (e->spad_branch) {
            ee_patch_branch(e->spad_branch, code_ptr);
            uint32_t sp_addr = (uint32_t)(uintptr_t)scratchpad_buf;
            int phys_reg = (e->kind == 1 || e->kind == 5) ? EE_AT : EE_T9;
            emit(ee_lui(EE_V1, 0x1F80u));
            emit(ee_subu(EE_V1, phys_reg, EE_V1));
            emit(ee_sltiu(EE_A0, EE_V1, 0x0400));
            uint32_t *br_not_spad = code_ptr;
            emit(ee_beq(EE_A0, EE_ZERO, 0));
            emit(ee_lui(EE_A0, (uint16_t)(sp_addr >> 16)));       /* delay: FREE! */
            if (sp_addr & 0xFFFFu)
                emit(ee_ori(EE_A0, EE_A0, (uint16_t)(sp_addr & 0xFFFFu)));
            emit(ee_addu(EE_A0, EE_V1, EE_A0));
            if (e->kind == 1) { /* GPR store: sval ALREADY live in reg_ee(rt) or EE_V0! */
                int sv = (e->rt_psx == 0) ? EE_ZERO : (reg_ee(ctx, e->rt_psx) ? reg_ee(ctx, e->rt_psx) : EE_V0);
                emit(ee_j((uintptr_t)e->return_point));
                emit_store_op(sv, 0, EE_A0, e->size);             /* delay: FREE! */
            } else if (e->kind == 5) { /* SWC2: sval ALREADY live in EE_T9 or EE_V0! */
                int sv = e->val_in_t9 ? EE_T9 : EE_V0;
                emit(ee_j((uintptr_t)e->return_point));
                emit_store_op(sv, 0, EE_A0, 4);                   /* delay: FREE! */
            } else { /* non-mapped load (kind == 0 or kind == 4) */
                int dst = (e->kind == 4 || e->load_defer) ? EE_V0 : dst_reg(ctx, e->rt_psx, EE_V0);
                emit_load_op(dst, 0, EE_A0, e->size, e->is_signed != 0);
                if (e->kind == 4) {
                    emit_gte_write_data_val(ctx, e->rt_psx & 31u, EE_V0);
                    emit(ee_j((uintptr_t)e->return_point));
                    emit(ee_nop());
                } else if (e->load_defer) {
                    emit(ee_j((uintptr_t)e->return_point));
                    emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU)); /* delay: FREE! */
                } else if (e->rt_psx != 0 && !reg_ee(ctx, e->rt_psx)) {
                    emit(ee_j((uintptr_t)e->return_point));
                    emit(ee_sw(dst, CPU_REG(e->rt_psx), JIT_REG_CPU));   /* delay: FREE! */
                } else {
                    emit(ee_j((uintptr_t)e->return_point));
                    emit(ee_nop());
                }
            }
            ee_patch_branch(br_not_spad, code_ptr);
        }

        for (unsigned b = 0; b < e->num_branches; ++b)
            ee_patch_branch(e->branches[b], code_ptr);

        if (e->window_insn && jit_load_window_fixups) {
            int32_t diff = (int32_t)(code_ptr - e->window_insn);
            uint32_t idx = (uint32_t)(e->window_insn - code_buffer);
            if (diff > 0 && diff <= 0xFFFF && idx < (CODE_BUFFER_SIZE / sizeof(uint32_t)))
                jit_load_window_fixups[idx] = (uint16_t)diff;
        }

        /* Compute guest address into A0 (from T8 or rs + simm) */
        if (e->addr_in_t8) {
            emit(ee_move(EE_A0, EE_T8));
        } else {
            int breg = use_reg(ctx, e->rs_psx, EE_A0);
            if (e->simm != 0) emit(ee_addiu(EE_A0, breg, e->simm));
            else if (breg != EE_A0) emit(ee_move(EE_A0, breg));
        }

        /* Load 2nd arg (A1) for stores / LWL / LWR / SWL / SWR */
        if (e->kind == 1) { /* store */
            load_reg_into(ctx, EE_A1, e->rt_psx);
        } else if (e->kind == 5) { /* SWC2 */
            if (e->val_in_t9) {
                emit(ee_move(EE_A1, EE_T9));
            } else {
                unsigned rt5 = e->rt_psx & 31u;
                emit(ee_lw(EE_A1, CPU_CP2_DATA(rt5 == 15 ? 14 : rt5), JIT_REG_CPU));
            }
        } else if (e->kind == 2) { /* LWL/LWR */
            if (e->lwx_pending)
                emit(ee_lw(EE_A1, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
            else
                load_reg_into(ctx, EE_A1, e->rt_psx);
        } else if (e->kind == 3) { /* SWL/SWR */
            emit(ee_move(EE_A1, EE_T9));
        }

        emit_imm32(EE_AT, e->psx_pc);
        emit(ee_addiu(EE_T9, EE_ZERO, (int16_t)e->cycle_offset));
        emit_imm32(EE_T8, (uint32_t)e->func_addr);
        emit(ee_jal((uintptr_t)jit_memory_entry_addr));
        emit(ee_nop());

        if (e->has_abort) {
            emit(ee_lw(EE_AT, CPU_BLOCK_ABORTED, JIT_REG_CPU));
            uint32_t *br_ok = code_ptr;
            emit(ee_beq(EE_AT, EE_ZERO, 0));
            emit(ee_nop());
            emit_restore_borrows(ctx, true);
            emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)e->cycle_offset));
            emit(ee_j((uintptr_t)jit_abort_trampoline_addr));
            emit(ee_nop());
            ee_patch_branch(br_ok, code_ptr);
        }

        if (e->kind == 0 || e->kind == 2 || e->kind == 4) {
            if (e->kind == 0) {
                if (e->size == 2 && e->is_signed) {
                    emit(ee_sll(EE_V0, EE_V0, 16));
                    emit(ee_sra(EE_V0, EE_V0, 16));
                } else if (e->size == 1 && e->is_signed) {
                    emit(ee_sll(EE_V0, EE_V0, 24));
                    emit(ee_sra(EE_V0, EE_V0, 24));
                }
            }
            if (e->kind == 4) emit_gte_write_data_val(ctx, e->rt_psx & 31u, EE_V0);
            else if (e->load_defer) emit(ee_sw(EE_V0, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
            else if (e->rt_psx != 0) store_reg(ctx, e->rt_psx, EE_V0);
        }

        emit(ee_j((uintptr_t)e->return_point));
        emit(ee_nop());
    }

    /* 3. Signed overflow exception stubs (ADD/SUB/ADDI) */
    for (unsigned i = 0; i < ctx->num_cold_ovf; ++i) {
        ColdOvfEntry *oe = &ctx->cold_ovf[i];
        ee_patch_branch(oe->branch, code_ptr);
        if (oe->pending_load_reg != 0) {
            emit(ee_addiu(EE_AT, EE_ZERO, (int16_t)oe->pending_load_reg));
            emit(ee_sw(EE_AT, CPU_LOAD_COMMIT_REG, JIT_REG_CPU));
            emit(ee_lw(EE_AT, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
            emit(ee_sw(EE_AT, CPU_LOAD_COMMIT_VAL, JIT_REG_CPU));
        }
        emit_imm32(EE_AT, oe->psx_pc);
        emit(ee_sw(EE_AT, CPU_CURRENT_PC, JIT_REG_CPU));
        emit_call_c_full(ctx, (uintptr_t)Helper_Overflow_Exception);
        emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)oe->cycle_offset));
        emit(ee_j((uintptr_t)jit_abort_trampoline_addr));
        emit(ee_nop());
    }

    /* 4. Speculative base-slot deoptimization stubs (triggered only if MMIO/unaligned hits base!) */
    for (unsigned i = 0; i < ctx->num_cold_deopts; ++i) {
        ColdDeoptEntry *de = &ctx->cold_deopts[i];
        for (unsigned b = 0; b < de->num_branches; ++b)
            ee_patch_branch(de->branches[b], code_ptr);
        emit_restore_borrows(ctx, !de->is_preheader);
        if (!de->is_preheader && de->cycle_offset > 0)
            emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)de->cycle_offset));
        emit_imm32(EE_T8, de->resume_pc);
        emit(ee_sw(EE_T8, CPU_PC, JIT_REG_CPU));
        emit_imm32(EE_T9, (uint32_t)(uintptr_t)&jit_deopt_pc);
        emit_imm32(EE_AT, ctx->ir->entry_pc);
        emit(ee_sw(EE_AT, 0, EE_T9));
        emit(ee_j((uintptr_t)jit_abort_trampoline_addr));
        emit(ee_nop());
    }
}

/* ================================================================
 *  Main Region Code Generator (Pre-Header + Blocks + Native Loops)
 * ================================================================ */
uint32_t *jit_emit_region(JitRegionIR *ir)
{
    static EmitCtx ctx;
    /* Zero only small header counters (avoids wiping ~10.6 KiB of cold_mem[] on EE D-cache!) */
    ctx.ir = ir;
    ctx.loop_body_label = NULL;
    ctx.num_fwd_br = 0;
    ctx.num_cold_mem = 0;
    ctx.num_cold_ovf = 0;
    ctx.num_cold_exits = 0;
    ctx.num_cold_deopts = 0;
    ctx.cur_blk_accum_cycles = 0;
    memset(ctx.base_filled, 0, sizeof ctx.base_filled);
    ctx.cu2_checked = 0;
    ctx.has_runtime_calls = 0;

    /* Emit 32-bit load-delay independence mask at native[-1] */
    emit(ir->indep_load_mask);
    uint32_t *region_entry = code_ptr;

    /* 1. BIOS HLE entry check (0xA0/0xB0/0xC0) — runs BEFORE borrow pre-header */
    if (ir->bios_hook) {
        ctx.has_runtime_calls = 1;
        emit(ee_addiu(EE_A0, EE_ZERO, (int16_t)ir->bios_hook));
        emit_imm32(EE_T8, (uint32_t)(uintptr_t)jit_bios_hle);
        emit(ee_jal((uintptr_t)jit_call_c_trampoline_addr));
        emit(ee_nop());
        emit(ee_beq(EE_V0, EE_ZERO, 3));
        emit(ee_nop());
        emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, -10));
        emit(ee_j((uintptr_t)jit_abort_trampoline_addr));
        emit(ee_nop());
    }

    /* 2. Region Pre-Header: spill borrowed global regs, load local regs, hoist bases! */
    for (unsigned i = 0; i < ir->num_borrows; ++i) {
        const JitBorrow *b = &ir->borrows[i];
        emit(ee_sw(b->ee_reg, CPU_REG(b->orig_psx), JIT_REG_CPU));
        if (b->kind == 1 && !b->wbr)
            emit(ee_lw(b->ee_reg, CPU_REG(b->local_psx), JIT_REG_CPU));
    }
    for (unsigned b = 0; b < ir->num_bases; ++b) {
        const JitBaseSlot *s = &ir->bases[b];
        if (!s->active) continue;
        if (s->hoisted_preheader) {
            emit_validate_base_slot(&ctx, b);
            ctx.base_filled[b] = 1;
            if (s->speculative && !s->is_const_addr) {
                uint32_t *br_deopt = code_ptr;
                emit(ee_beq(s->ee_reg, EE_ZERO, 0));
                emit(ee_nop());
                queue_deopt_branch(&ctx, br_deopt, true, ir->entry_pc, 0);
            }
        } else {
            emit(ee_move(s->ee_reg, EE_ZERO));
        }
    }

    /* Loop body starts right after pre-header! Back-edges jump directly here! */
    ctx.loop_body_label = code_ptr;

    /* 3. Emit each basic block in the region */
    const bool is_diamond = (ir->num_blocks >= 3 && ir->blocks[ir->num_blocks - 1].is_merge);
    uint16_t accum_cycles = 0;
    for (unsigned bi = 0; bi < ir->num_blocks; ++bi) {
        const IrBlock *blk = &ir->blocks[bi];
        ctx.block_labels[bi] = code_ptr;
        if (is_diamond) {
            /* In a multi-guard diamond loop, every guard/body block deducts its own
             * cycle_count before transferring to the next block or merge latch, so
             * every block starts with exactly 0 unpaid cycles on all paths! */
            if (blk->is_merge)
                ctx.cu2_checked = 0;
            accum_cycles = 0;
            ctx.cur_blk_accum_cycles = 0;
        } else {
            ctx.cur_blk_accum_cycles = (bi == 0 || ir->blocks[bi - 1].fall_blk == (int)bi ||
                                        ir->blocks[bi - 1].taken_blk == (int)bi)
                                     ? accum_cycles : 0;
        }

        /* Patch any forward branch targeting this block */
        for (unsigned f = 0; f < ctx.num_fwd_br; ++f) {
            if (ctx.fwd_br_target[f] == (int8_t)bi)
                ee_patch_branch(ctx.fwd_br_patch[f], code_ptr);
        }

        /* Reset non-hoisted per-span base fill state at every block entry */
        for (unsigned b = 0; b < ir->num_bases; ++b)
            if (!ir->bases[b].hoisted_preheader)
                ctx.base_filled[b] = 0;

        uint16_t first = blk->first_insn;
        uint16_t end = first + blk->insn_count;
        uint16_t body_end = end;
        bool has_term_branch = (blk->term_kind == IR_TERM_JUMP ||
                                blk->term_kind == IR_TERM_JR ||
                                blk->term_kind == IR_TERM_BRANCH);
        if (has_term_branch && blk->insn_count >= 2)
            body_end = (uint16_t)(end - 2);

        /* Emit non-branch body instructions */
        for (uint16_t i = first; i < body_end; ++i) {
            const IrInsn *in = &ir->insns[i];
            uint32_t op = psx_op(in->word);
            bool lwx_merge = (in->load_commit_reg != 0 &&
                              (op == 0x22 || op == 0x26) &&
                              psx_rt(in->word) == in->load_commit_reg);
            /* Note: if this instruction reads pending load_commit_reg, commit AFTER it runs!
             * If it writes load_commit_reg (cancelling it), don't commit unless it faults (handled in cold ovf). */
            unsigned pend = lwx_merge ? 0 : in->load_commit_reg;
            bool stash_pend = (pend != 0 && in->load_out_reg != 0 &&
                               !instruction_writes_gpr(in->word, (int)pend));
            if (stash_pend) {
                emit(ee_lw(EE_AT, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
                emit(ee_sw(EE_AT, 88, EE_SP));
            }
            emit_alu_insn(&ctx, in, lwx_merge);
            if (pend != 0 && !(op == 0x00 && (psx_fn(in->word) == 0x0C || psx_fn(in->word) == 0x0D))) {
                /* Commit pending load AFTER observer executes, unless observer overwrote pend! */
                if (!instruction_writes_gpr(in->word, (int)pend)) {
                    int d = dst_reg(&ctx, pend, EE_V0);
                    if (stash_pend) emit(ee_lw(d, 88, EE_SP));
                    else emit(ee_lw(d, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
                    store_reg(&ctx, pend, d);
                }
            }
        }

        /* Accumulate cycles along the trace */
        uint16_t blk_end_cycles = (uint16_t)(ctx.cur_blk_accum_cycles + blk->cycle_count);
        accum_cycles = blk_end_cycles;

        /* Emit block terminator (borrows already restored inside SYSCALL/BREAK emit_call_c_full!) */
        if (blk->term_kind == IR_TERM_TRAP) {
            emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)blk_end_cycles));
            emit(ee_j((uintptr_t)jit_abort_trampoline_addr));
            emit(ee_nop());
            continue;
        }

        if (blk->term_kind == IR_TERM_FALL || blk->term_kind == IR_TERM_STOP) {
            if (blk->fall_blk >= 0) {
                if (ir->blocks[blk->fall_blk].is_merge && blk->cycle_count > 0)
                    emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)blk->cycle_count));
                /* Falls straight into next block */
            } else {
                emit_external_exit(&ctx, blk->fall_pc, blk_end_cycles,
                                   blk->exit_load_reg, false, false, 0, false);
            }
            continue;
        }

        /* Branch / Jump + Delay Slot */
        const IrInsn *bin = &ir->insns[end - 2];
        const IrInsn *din = &ir->insns[end - 1];
        unsigned pre_br_load = bin->load_commit_reg;

        if (blk->term_kind == IR_TERM_JUMP) {
            /* JAL writes $ra = pc + 8 BEFORE delay slot */
            if (blk->branch_op == 0x03) {
                int d = dst_reg(&ctx, 31, EE_T8);
                emit_imm32(d, bin->pc + 8u);
                store_reg(&ctx, 31, d);
            }
            if (pre_br_load != 0 && !(blk->branch_op == 0x03 && pre_br_load == 31)) {
                int d = dst_reg(&ctx, pre_br_load, EE_V0);
                emit(ee_lw(d, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
                store_reg(&ctx, pre_br_load, d);
            }
            emit_alu_insn(&ctx, din, false);

            if (blk->is_back_edge && blk->taken_blk == 0) {
                /* NATIVE UNCONDITIONAL BACK-EDGE TO LOOP BODY! */
                ColdExitEntry *ce = queue_cold_exit(&ctx, ir->entry_pc, 0, 0, true);
                emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)blk_end_cycles));
                ce->branches[ce->num_branches++] = code_ptr;
                emit(ee_blez(JIT_REG_CYC, 0));
                emit(ee_lw(EE_AT, CPU_IRQ_PENDING_FAST, JIT_REG_CPU)); /* delay: FREE! */
                ce->branches[ce->num_branches++] = code_ptr;
                emit(ee_bne(EE_AT, EE_ZERO, 0));
                emit(ee_nop());
                emit(ee_j((uintptr_t)ctx.loop_body_label));
                emit(ee_nop());
            } else if (blk->taken_blk == (int)bi + 1) {
                /* Unconditional J into immediately following diamond merge latch */
                if (ir->blocks[blk->taken_blk].is_merge && blk->cycle_count > 0)
                    emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)blk->cycle_count));
            } else {
                emit_external_exit(&ctx, blk->target_pc, blk_end_cycles,
                                   blk->exit_load_reg, false, false, 0, false);
            }
            continue;
        }

        if (blk->term_kind == IR_TERM_JR) {
            /* Save JR target PC BEFORE delay slot runs */
            int jsrc = use_reg(&ctx, blk->jr_reg, EE_T8);
            emit(ee_sw(jsrc, CPU_PC, JIT_REG_CPU));
            if (psx_fn(bin->word) == 0x09) { /* JALR */
                unsigned lrd = psx_rd(bin->word);
                if (lrd != 0) {
                    int d = dst_reg(&ctx, lrd, EE_T8);
                    emit_imm32(d, bin->pc + 8u);
                    store_reg(&ctx, lrd, d);
                }
            }
            if (pre_br_load != 0 && !(psx_fn(bin->word) == 0x09 && pre_br_load == psx_rd(bin->word))) {
                int d = dst_reg(&ctx, pre_br_load, EE_V0);
                emit(ee_lw(d, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
                store_reg(&ctx, pre_br_load, d);
            }
            emit_alu_insn(&ctx, din, false);
            emit_external_exit(&ctx, 0, blk_end_cycles, blk->exit_load_reg,
                               true, blk->jr_has_pred != 0, blk->jr_pred_pc, false);
            continue;
        }

        /* IR_TERM_BRANCH (Conditional Branch) */
        bool direct_ok = (pre_br_load == 0 && !slot_clobbers_branch_cond(din->word, blk) &&
                          blk->exit_load_reg == 0);
        int cond_reg = EE_AT;
        bool cond_on_stack = false;

        if (!direct_ok) {
            bool use_a2 = slot_safe_for_a2_cond(din->word);
            cond_reg = use_a2 ? EE_A2 : EE_AT;
            cond_on_stack = !use_a2;
            emit_eval_branch_cond(&ctx, blk, cond_reg);
            if (cond_on_stack)
                emit(ee_sw(EE_AT, 84, EE_SP));
            /* BLTZAL / BGEZAL write $ra unconditionally BEFORE delay slot */
            if (blk->branch_op == 0x01 && (blk->branch_rt == 0x10 || blk->branch_rt == 0x11)) {
                int d = dst_reg(&ctx, 31, EE_T8);
                emit_imm32(d, bin->pc + 8u);
                store_reg(&ctx, 31, d);
            }
            if (pre_br_load != 0 &&
                !(blk->branch_op == 0x01 && (blk->branch_rt == 0x10 || blk->branch_rt == 0x11) && pre_br_load == 31)) {
                int d = dst_reg(&ctx, pre_br_load, EE_V0);
                emit(ee_lw(d, CPU_LOAD_DELAY_VAL, JIT_REG_CPU));
                store_reg(&ctx, pre_br_load, d);
            }
            emit_alu_insn(&ctx, din, false);
            if (cond_on_stack)
                emit(ee_lw(EE_AT, 84, EE_SP));
        } else {
            /* Delay slot does not touch branch operands: run delay slot first, then branch natively! */
            emit_alu_insn(&ctx, din, false);
        }

        /* Emit branch transfer! */
        if (blk->is_back_edge && blk->taken_blk == 0) {
            /* NATIVE CONDITIONAL BACK-EDGE TO LOOP BODY!
             * If NOT taken -> exit loop to fall_pc.
             * If taken -> deduct cycles, check cycle/IRQ, jump straight to loop_body_label! */
            ColdExitEntry *fall_ce = queue_cold_exit(&ctx, blk->fall_pc, blk_end_cycles,
                                                     blk->exit_load_reg, false);
            if (direct_ok) {
                fall_ce->branches[fall_ce->num_branches++] = emit_direct_branch(&ctx, blk, true, NULL);
                emit(ee_nop());
            } else {
                fall_ce->branches[fall_ce->num_branches++] = code_ptr;
                emit(ee_beq(cond_reg, EE_ZERO, 0));
                emit(ee_nop());
            }

            /* Taken back-edge path: deduct loop cycles, check expiry & IRQ, loop! */
            ColdExitEntry *exp_ce = queue_cold_exit(&ctx, ir->entry_pc, 0, 0, true);
            emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)blk_end_cycles));
            exp_ce->branches[exp_ce->num_branches++] = code_ptr;
            emit(ee_blez(JIT_REG_CYC, 0));
            emit(ee_lw(EE_AT, CPU_IRQ_PENDING_FAST, JIT_REG_CPU)); /* delay: FREE! */
            exp_ce->branches[exp_ce->num_branches++] = code_ptr;
            emit(ee_bne(EE_AT, EE_ZERO, 0));
            emit(ee_nop());
            emit(ee_j((uintptr_t)ctx.loop_body_label));
            emit(ee_nop());
        } else if (blk->taken_blk > (int)bi && blk->fall_blk == (int)bi + 1) {
            /* Multi-guard diamond forward branch: deduct this guard's cycles so both
             * taken (-> merge latch) and fall (-> next guard/body) arrive with 0 unpaid! */
            if (is_diamond && blk->cycle_count > 0)
                emit(ee_addiu(JIT_REG_CYC, JIT_REG_CYC, (int16_t)-(int32_t)blk->cycle_count));
            if (direct_ok) {
                ctx.fwd_br_patch[ctx.num_fwd_br] = emit_direct_branch(&ctx, blk, false, NULL);
                ctx.fwd_br_target[ctx.num_fwd_br++] = blk->taken_blk;
                emit(ee_nop());
            } else {
                ctx.fwd_br_patch[ctx.num_fwd_br] = code_ptr;
                ctx.fwd_br_target[ctx.num_fwd_br++] = blk->taken_blk;
                emit(ee_bne(cond_reg, EE_ZERO, 0));
                emit(ee_nop());
            }
        } else if (blk->taken_blk > (int)bi && blk->fall_blk < 0) {
            /* 2-block loop first half (e.g. Ridge Racer 8004E994 -> taken=8004E9E0, fall=exit)!
             * Invert branch: if NOT taken -> deferred cold fall exit; if taken -> fall into blk+1! */
            ColdExitEntry *fall_ce = queue_cold_exit(&ctx, blk->fall_pc, blk_end_cycles,
                                                     blk->exit_load_reg, false);
            if (direct_ok) {
                fall_ce->branches[fall_ce->num_branches++] = emit_direct_branch(&ctx, blk, true, NULL);
                emit(ee_nop());
            } else {
                fall_ce->branches[fall_ce->num_branches++] = code_ptr;
                emit(ee_beq(cond_reg, EE_ZERO, 0));
                emit(ee_nop());
            }
            if (blk->taken_blk != (int)bi + 1) {
                ctx.fwd_br_patch[ctx.num_fwd_br] = code_ptr;
                ctx.fwd_br_target[ctx.num_fwd_br++] = blk->taken_blk;
                emit(ee_beq(EE_ZERO, EE_ZERO, 0));
                emit(ee_nop());
            }
        } else if (blk->fall_blk == (int)bi + 1) {
            /* Straight-line continuation: taken -> deferred cold exit, fall -> next block! */
            ColdExitEntry *taken_ce = queue_cold_exit(&ctx, blk->target_pc, blk_end_cycles,
                                                      blk->exit_load_reg, false);
            if (direct_ok) {
                taken_ce->branches[taken_ce->num_branches++] = emit_direct_branch(&ctx, blk, false, NULL);
                emit(ee_nop());
            } else {
                taken_ce->branches[taken_ce->num_branches++] = code_ptr;
                emit(ee_bne(cond_reg, EE_ZERO, 0));
                emit(ee_nop());
            }
        } else {
            /* Two external exits: taken -> deferred cold exit, fall -> inline exit */
            ColdExitEntry *taken_ce = queue_cold_exit(&ctx, blk->target_pc, blk_end_cycles,
                                                      blk->exit_load_reg, false);
            if (direct_ok) {
                taken_ce->branches[taken_ce->num_branches++] = emit_direct_branch(&ctx, blk, false, NULL);
                emit(ee_nop());
            } else {
                taken_ce->branches[taken_ce->num_branches++] = code_ptr;
                emit(ee_bne(cond_reg, EE_ZERO, 0));
                emit(ee_nop());
            }
            emit_external_exit(&ctx, blk->fall_pc, blk_end_cycles,
                               blk->exit_load_reg, false, false, 0, false);
        }
    }

    /* 4. Emit all deferred cold stubs at the end of the region */
    emit_all_cold_stubs(&ctx);
    return region_entry;
}

/* ================================================================
 *  Top-Level Compilation Entry Point
 * ================================================================ */
static __attribute__((noinline)) uint32_t *compile_block_impl(uint32_t psx_pc)
{
    uint32_t used = (uint32_t)((const uint8_t *)code_ptr - (const uint8_t *)code_buffer);
    if (used > CODE_BUFFER_SIZE - 65536u || block_node_pool_idx + 16 >= BLOCK_NODE_POOL_SIZE)
        jit_flush_code_cache();

    static JitRegionIR ir;
    if (!jit_build_region(psx_pc, &ir))
        return NULL;

    jit_optimize_region(&ir);
    uint32_t *native = jit_emit_region(&ir);
    if (!native)
        return NULL;

    blocks_compiled++;

    BlockEntry *be = jit_cache_insert(psx_pc, native, ir.ranges, ir.range_count);
    if (be) {
        uint32_t tot_words = 0, tot_cycles = 0;
        for (unsigned r = 0; r < ir.range_count; ++r)
            tot_words += ir.ranges[r].words;
        for (unsigned b = 0; b < ir.num_blocks; ++b)
            tot_cycles += ir.blocks[b].cycle_count;

        be->instr_count = tot_words;
        be->native_count = (uint32_t)(code_ptr - native);
        be->cycle_count = tot_cycles ? tot_cycles : 1;
        be->is_idle = ir.is_idle;
        be->timeout_reg = ir.timeout_reg;
        be->block_pattern = 0;
        be->pure_idle_skip = 0;
        be->pure_idle_cost = 0;

        /* Detect generalized pure-idle candidates on entry block */
        if (!ir.is_idle && ir.range_count >= 1) {
            uint32_t *words = get_psx_code_ptr(psx_pc);
            if (words && ee_pure_idle_candidate(psx_pc, words, ir.ranges[0].words))
                be->block_pattern = EE_PURE_IDLE_PATTERN;
        }

        /* Hash all covered guest code words for SMC verification */
        uint32_t hash = 0;
        for (unsigned r = 0; r < ir.range_count; ++r) {
            uint32_t rpc = ir.ranges[r].psx_pc;
            uint32_t rwords = ir.ranges[r].words;
            uint32_t rphys = psx_backing_address(rpc);
            uint32_t *words = NULL;
            if (rphys < PSX_RAM_SIZE && rphys + rwords * 4u <= PSX_RAM_SIZE)
                words = (uint32_t *)(psx_ram + rphys);
            else if (rphys >= 0x1FC00000u && rphys - 0x1FC00000u + rwords * 4u <= PSX_BIOS_SIZE)
                words = (uint32_t *)(psx_bios + (rphys - 0x1FC00000u));
            else
                words = get_psx_code_ptr(rpc);
            if (words) {
                for (unsigned j = 0; j < rwords; ++j)
                    hash = (hash << 5) + hash + words[j];
            }
        }
        be->code_hash = hash;
    }

    return native;
}

uint32_t *compile_block(uint32_t psx_pc)
{
    enum cost scope = profile_switch(COST_COMPILE);
    uint32_t *block = compile_block_impl(psx_pc);
    profile_switch(scope);
    return block;
}
