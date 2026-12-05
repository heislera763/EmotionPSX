/*
 * jit-ir.c - Clean-room R3000A region/trace/loop frontend, dataflow optimizer,
 *            memory-base hoister, and region register allocator.
 */
#include "jit.h"
#include "ee-counter-wait.h"
#include "store-window.h"
#include <string.h>

/* ================================================================
 *  R3000A Cycle Timing & GTE Pipeline Model
 * ================================================================ */
uint32_t r3000a_cycle_cost(uint32_t opcode)
{
    uint32_t op = psx_op(opcode);
    /* Integer loads cost 2 cycles; MULT/DIV/GTE/LWC2 issue in 1 cycle and
     * pipeline asynchronously (stalling on MFHI/MFLO or GTE result reads). */
    if (op >= 0x20 && op <= 0x26)
        return 2;
    return 1;
}

static uint32_t mdu_compute_cycles(uint32_t opcode)
{
    if (psx_op(opcode) != 0x00)
        return 0;
    uint32_t fn = psx_fn(opcode);
    if (fn == 0x18 || fn == 0x19) return 7;  /* MULT / MULTU (~6-13 cycles) */
    if (fn == 0x1A || fn == 0x1B) return 35; /* DIV / DIVU (36 cycles total) */
    return 0;
}

static bool mdu_stalls_pipeline(uint32_t opcode)
{
    if (psx_op(opcode) != 0x00)
        return false;
    uint32_t fn = psx_fn(opcode);
    return fn == 0x10 || fn == 0x12 || /* MFHI / MFLO */
           fn == 0x11 || fn == 0x13 || /* MTHI / MTLO */
           (fn >= 0x18 && fn <= 0x1B); /* back-to-back MULT/DIV */
}

uint32_t jit_r3000a_cycle_cost(uint32_t opcode)
{
    return r3000a_cycle_cost(opcode);
}

static uint32_t gte_compute_cycles(uint32_t opcode)
{
    if (psx_op(opcode) != 0x12 || !(opcode & 0x02000000u))
        return 0;
    switch (psx_fn(opcode)) {
    case 0x01: return 15; /* RTPS */
    case 0x06: return 8;  /* NCLIP */
    case 0x0C: return 6;  /* OP */
    case 0x10: return 8;  /* DPCS */
    case 0x11: return 8;  /* INTPL */
    case 0x12: return 8;  /* MVMVA */
    case 0x13: return 19; /* NCDS */
    case 0x14: return 13; /* CDP */
    case 0x16: return 44; /* NCDT */
    case 0x1B: return 17; /* NCCS */
    case 0x1C: return 11; /* CC */
    case 0x1E: return 14; /* NCS */
    case 0x20: return 30; /* NCT */
    case 0x28: return 5;  /* SQR */
    case 0x29: return 8;  /* DCPL */
    case 0x2A: return 17; /* DPCT */
    case 0x2D: return 5;  /* AVSZ3 */
    case 0x2E: return 6;  /* AVSZ4 */
    case 0x30: return 23; /* RTPT */
    case 0x3D: return 5;  /* GPF */
    case 0x3E: return 5;  /* GPL */
    case 0x3F: return 39; /* NCCT */
    default:   return 5;
    }
}

static bool gte_reads_result(uint32_t opcode)
{
    uint32_t op = psx_op(opcode);
    if (op == 0x3A) return true; /* SWC2 */
    if (op == 0x12 && !(opcode & 0x02000000u)) {
        uint32_t rs = psx_rs(opcode);
        return rs == 0x00 || rs == 0x02; /* MFC2 / CFC2 */
    }
    return false;
}

/* ================================================================
 *  R3000A Instruction Classification & Register Masks
 * ================================================================ */
static unsigned gpr_load_target(uint32_t w)
{
    uint32_t op = psx_op(w);
    if (op >= 0x20 && op <= 0x26)
        return psx_rt(w);
    if ((op == 0x10 || op == 0x12) && !(w & 0x02000000u)) {
        uint32_t rs = psx_rs(w);
        if (rs == 0x00 || rs == 0x02)
            return psx_rt(w);
    }
    return 0;
}

static unsigned insn_dest_gpr(uint32_t w)
{
    if (w == 0) return 0;
    uint32_t op = psx_op(w);
    switch (op) {
    case 0x00: {
        uint32_t fn = psx_fn(w);
        switch (fn) {
        case 0x00: case 0x02: case 0x03: case 0x04: case 0x06: case 0x07:
        case 0x09: case 0x10: case 0x12:
        case 0x20: case 0x21: case 0x22: case 0x23:
        case 0x24: case 0x25: case 0x26: case 0x27:
        case 0x2A: case 0x2B:
            return psx_rd(w);
        default:
            return 0;
        }
    }
    case 0x01: {
        uint32_t rt = psx_rt(w);
        return (rt == 0x10 || rt == 0x11) ? 31u : 0u;
    }
    case 0x03:
        return 31u;
    case 0x08: case 0x09: case 0x0A: case 0x0B:
    case 0x0C: case 0x0D: case 0x0E: case 0x0F:
    case 0x20: case 0x21: case 0x22: case 0x23:
    case 0x24: case 0x25: case 0x26:
        return psx_rt(w);
    case 0x10: case 0x12:
        if (!(w & 0x02000000u)) {
            uint32_t rs = psx_rs(w);
            if (rs == 0x00 || rs == 0x02)
                return psx_rt(w);
        }
        return 0;
    default:
        return 0;
    }
}

int instruction_writes_gpr(uint32_t opcode, int reg)
{
    if (reg <= 0) return 0;
    return (int)insn_dest_gpr(opcode) == reg;
}

static uint32_t insn_read_mask(uint32_t w)
{
    if (w == 0) return 0;
    uint32_t op = psx_op(w);
    uint32_t rs = psx_rs(w), rt = psx_rt(w);
    uint32_t m = 0;
    switch (op) {
    case 0x00: {
        uint32_t fn = psx_fn(w);
        switch (fn) {
        case 0x00: case 0x02: case 0x03:
            m = 1u << rt; break;
        case 0x04: case 0x06: case 0x07:
        case 0x18: case 0x19: case 0x1A: case 0x1B:
        case 0x20: case 0x21: case 0x22: case 0x23:
        case 0x24: case 0x25: case 0x26: case 0x27:
        case 0x2A: case 0x2B:
            m = (1u << rs) | (1u << rt); break;
        case 0x08: case 0x09: case 0x11: case 0x13:
            m = 1u << rs; break;
        default:
            break;
        }
        break;
    }
    case 0x01: case 0x06: case 0x07:
    case 0x08: case 0x09: case 0x0A: case 0x0B:
    case 0x0C: case 0x0D: case 0x0E:
    case 0x20: case 0x21: case 0x23: case 0x24: case 0x25:
    case 0x32: case 0x3A:
        m = 1u << rs; break;
    case 0x04: case 0x05:
    case 0x22: case 0x26: /* LWL/LWR read rt to merge bytes! */
    case 0x28: case 0x29: case 0x2A: case 0x2B: case 0x2E:
        m = (1u << rs) | (1u << rt); break;
    case 0x10: case 0x12:
        if (!(w & 0x02000000u) && (rs == 0x04 || rs == 0x06))
            m = 1u << rt;
        break;
    default:
        break;
    }
    return m & ~1u;
}

static bool insn_is_branch_or_jump(uint32_t w)
{
    uint32_t op = psx_op(w);
    if (op >= 0x01 && op <= 0x07) return true;
    if (op == 0x00) {
        uint32_t fn = psx_fn(w);
        return fn == 0x08 || fn == 0x09;
    }
    return false;
}

static bool insn_is_pure_alu(uint32_t w, bool no_ovf)
{
    if (w == 0) return true;
    uint32_t op = psx_op(w);
    if (op == 0x00) {
        uint32_t fn = psx_fn(w);
        switch (fn) {
        case 0x00: case 0x02: case 0x03: case 0x04: case 0x06: case 0x07:
        case 0x10: case 0x12:
        case 0x21: case 0x23: case 0x24: case 0x25: case 0x26: case 0x27:
        case 0x2A: case 0x2B:
            return true;
        case 0x20: case 0x22:
            return no_ovf;
        default:
            return false;
        }
    }
    if (op == 0x08) return no_ovf;
    return op >= 0x09 && op <= 0x0F;
}

uint32_t jit_independent_load_regs(uint32_t opcode)
{
    uint32_t op = psx_op(opcode);
    uint32_t forbidden = insn_read_mask(opcode);
    if (op == 0x00) {
        switch (psx_fn(opcode)) {
        case 0x00: case 0x02: case 0x03:
        case 0x04: case 0x06: case 0x07:
        case 0x08: case 0x09:
        case 0x10: case 0x11: case 0x12: case 0x13:
        case 0x18: case 0x19: case 0x1A: case 0x1B:
        case 0x20: case 0x21: case 0x22: case 0x23:
        case 0x24: case 0x25: case 0x26: case 0x27:
        case 0x2A: case 0x2B:
            return ~forbidden;
        default:
            return 0;
        }
    }
    if ((op >= 0x01 && op <= 0x07) || (op >= 0x08 && op <= 0x0F))
        return ~forbidden;
    if (op >= 0x20 && op <= 0x26) {
        unsigned rt = psx_rt(opcode);
        if (rt) forbidden |= (1u << rt);
        return ~forbidden;
    }
    if (op >= 0x28 && op <= 0x2E)
        return ~forbidden;
    if (op == 0x32 || op == 0x3A) {
        unsigned rs = psx_rs(opcode);
        return rs ? ~(1u << rs) : ~0u;
    }
    if (op == 0x12) {
        if (opcode & 0x02000000u)
            return ~0u;
        unsigned rs = psx_rs(opcode);
        if (rs == 0x00 || rs == 0x02 || rs == 0x04 || rs == 0x06) {
            unsigned rt = psx_rt(opcode);
            return rt ? ~(1u << rt) : ~0u;
        }
        return 0;
    }
    return 0;
}

bool jit_load_observer_independent(uint32_t opcode, unsigned reg)
{
    if (reg == 0 || reg >= 32)
        return false;
    return (jit_independent_load_regs(opcode) & (1u << reg)) != 0;
}

/* ================================================================
 *  Leading Sign-Bits Helper (for sound ADD/SUB/ADDI overflow proof)
 * ================================================================ */
static uint8_t count_sign_bits32(uint32_t v)
{
    int32_t sv = (int32_t)v;
    uint32_t x = (sv < 0) ? ~v : v;
    if (x == 0) return 32;
    return (uint8_t)__builtin_clz(x);
}

/* ================================================================
 *  Leaf JAL Inlining Candidate Check
 * ================================================================ */
static int check_inline_leaf_jal(uint32_t callee_pc, uint32_t *out_words, int max_words)
{
    if (callee_pc == replay_stop_pc)
        return 0;
    uint32_t phys = psx_backing_address(callee_pc);
    if (phys >= PSX_RAM_SIZE)
        return 0;
    if (phys == 0xA0u || phys == 0xB0u || phys == 0xC0u)
        return 0;

    static uint32_t fetch_buf[JIT_FETCH_WORDS];
    uint32_t *code = jit_fetch_code(callee_pc, fetch_buf);
    if (!code)
        return 0;

    for (int i = 0; i < max_words - 1; ++i) {
        uint32_t pc = callee_pc + (uint32_t)i * 4u;
        if (pc == replay_stop_pc)
            return 0;
        uint32_t w = code[i];
        uint32_t op = psx_op(w);

        /* Reject COP0, traps, branches/jumps except final JR $ra */
        if (op == 0x10 || op == 0x11 || op == 0x13 ||
            op == 0x30 || op == 0x31 || op == 0x33 ||
            op == 0x38 || op == 0x39 || op == 0x3B)
            return 0;
        if (op == 0x00) {
            uint32_t fn = psx_fn(w);
            if (fn == 0x0C || fn == 0x0D) return 0; /* SYSCALL/BREAK */
            if (fn == 0x09) return 0;               /* JALR */
            if (fn == 0x08) {
                /* Must be JR $ra with a clean non-load, non-branch delay slot */
                if (psx_rs(w) != 31u) return 0;
                uint32_t dpc = pc + 4u;
                if (dpc == replay_stop_pc) return 0;
                uint32_t dw = code[i + 1];
                if (insn_is_branch_or_jump(dw) || gpr_load_target(dw) != 0)
                    return 0;
                uint32_t dop = psx_op(dw);
                if (dop == 0x10 || (dop == 0x00 && (psx_fn(dw) == 0x0C || psx_fn(dw) == 0x0D)))
                    return 0;
                if (insn_dest_gpr(dw) == 31u)
                    return 0;
                if (i == 0 && dw == 0) return 0;
                out_words[i] = w;
                out_words[i + 1] = dw;
                return i + 2;
            }
        } else if (op >= 0x01 && op <= 0x07) {
            return 0;
        }
        /* Reject modifying $ra inside leaf */
        if (insn_dest_gpr(w) == 31u)
            return 0;
        out_words[i] = w;
    }
    return 0;
}

/* ================================================================
 *  2-Block Loop Lookahead Helper
 *
 *  Checks if target_pc is a short RAM basic block (<= 32 words) that
 *  terminates with a branch or jump BACK to loop_header_pc!
 *  Captures patterns like Ridge Racer's 8004E994 <-> 8004E9E0 loop.
 * ================================================================ */
static bool target_loops_back_to(uint32_t target_pc, uint32_t header_pc)
{
    if (target_pc == header_pc || target_pc == replay_stop_pc)
        return false;
    int32_t dist = (int32_t)(target_pc - header_pc);
    if (dist < -4096 || dist > 4096)
        return false;
    uint32_t phys = psx_backing_address(target_pc);
    if (phys >= PSX_RAM_SIZE)
        return false;

    static uint32_t peek_buf[JIT_FETCH_WORDS];
    uint32_t *code = jit_fetch_code(target_pc, peek_buf);
    if (!code)
        return false;

    for (unsigned i = 0; i < 32; ++i) {
        uint32_t pc = target_pc + i * 4u;
        if (pc == replay_stop_pc)
            return false;
        uint32_t w = code[i];
        uint32_t op = psx_op(w);
        if (op == 0x10 && psx_rs(w) == 0x04 && psx_rd(w) == PSX_COP0_SR)
            return false;
        if (op == 0x00 && (psx_fn(w) == 0x0C || psx_fn(w) == 0x0D || psx_fn(w) == 0x08 || psx_fn(w) == 0x09))
            return false;
        if (op == 0x02) { /* J */
            return psx_jtgt(pc, w) == header_pc && (pc + 4u != replay_stop_pc);
        }
        if (op == 0x03) /* JAL */
            return false;
        if (op >= 0x04 && op <= 0x07) {
            uint32_t bt = pc + 4u + (uint32_t)((int32_t)psx_simm(w) << 2);
            return bt == header_pc && (pc + 4u != replay_stop_pc);
        }
        if (op == 0x01) {
            uint32_t rt = psx_rt(w);
            if (rt == 0x10 || rt == 0x11) return false;
            uint32_t bt = pc + 4u + (uint32_t)((int32_t)psx_simm(w) << 2);
            return bt == header_pc && (pc + 4u != replay_stop_pc);
        }
    }
    return false;
}

/* ================================================================
 *  Basic Block Decoder into Region IR
 * ================================================================ */
static void add_code_range(JitRegionIR *ir, uint32_t start_pc, uint16_t words)
{
    if (!words) return;
    /* Merge with previous range if immediately contiguous */
    if (ir->range_count > 0) {
        JitCodeRange *prev = &ir->ranges[ir->range_count - 1];
        if (prev->psx_pc + (uint32_t)prev->words * 4u == start_pc &&
            (uint32_t)prev->words + words <= 65535u) {
            prev->words = (uint16_t)(prev->words + words);
            return;
        }
    }
    if (ir->range_count < JIT_MAX_RANGES) {
        JitCodeRange *r = &ir->ranges[ir->range_count++];
        r->psx_pc = start_pc;
        r->words = words;
        r->page_gen = jit_get_page_gen(psx_backing_address(start_pc));
        r->reserved = 0;
    }
}

/* Check if body_pc reaches latch_pc in one straight-line block (either by
 * falling directly into latch_pc or via unconditional J latch_pc) with no
 * MTC0 SR, traps, branches, or pending load delay at entry to latch_pc. */
/* Check if body_pc reaches latch_pc in 1..4 guard/body blocks where every
 * intermediate conditional branch skips directly to latch_pc and the final
 * block falls into latch_pc or executes J latch_pc. Captures multi-guard PS1
 * 3D culling loops (e.g. Z-clip -> NCLIP -> OTZ -> emit_poly -> latch). */
static bool fall_reaches_latch(uint32_t body_pc, uint32_t latch_pc, uint32_t header_pc)
{
    uint32_t cur_pc = body_pc;
    unsigned total_words = 0;
    for (int seg = 0; seg < 4 && total_words < 72; ++seg) {
        if (cur_pc == latch_pc || cur_pc == header_pc || cur_pc == replay_stop_pc)
            return false;
        int32_t dist = (int32_t)(cur_pc - header_pc);
        if (dist < -4096 || dist > 4096)
            return false;
        uint32_t phys = psx_backing_address(cur_pc);
        if (phys >= PSX_RAM_SIZE)
            return false;

        static uint32_t peek_buf[JIT_FETCH_WORDS];
        uint32_t *code = jit_fetch_code(cur_pc, peek_buf);
        if (!code)
            return false;

        unsigned pending_load = 0;
        bool next_seg = false;
        for (unsigned i = 0; i < 64 && total_words < 72; ++i, ++total_words) {
            uint32_t pc = cur_pc + i * 4u;
            if (pc == latch_pc)
                return i > 0 && pending_load == 0;
            if (pc == replay_stop_pc)
                return false;
            uint32_t w = code[i];
            uint32_t op = psx_op(w);
            if (op == 0x10 && psx_rs(w) == 0x04 && psx_rd(w) == PSX_COP0_SR)
                return false;
            if (op == 0x00 && (psx_fn(w) == 0x0C || psx_fn(w) == 0x0D ||
                               psx_fn(w) == 0x08 || psx_fn(w) == 0x09))
                return false;
            if (op == 0x03) /* JAL */
                return false;
            if (op == 0x02) { /* J */
                if (psx_jtgt(pc, w) != latch_pc || pc + 4u == replay_stop_pc)
                    return false;
                uint32_t dw = code[i + 1];
                if (insn_is_branch_or_jump(dw) || gpr_load_target(dw) != 0)
                    return false;
                uint32_t dop = psx_op(dw);
                if (dop == 0x10 && psx_rs(dw) == 0x04 && psx_rd(dw) == PSX_COP0_SR)
                    return false;
                if (dop == 0x00 && (psx_fn(dw) == 0x0C || psx_fn(dw) == 0x0D))
                    return false;
                return true;
            }
            if ((op >= 0x04 && op <= 0x07) || op == 0x01) {
                if (op == 0x01 && psx_rt(w) >= 0x10)
                    return false;
                uint32_t bt = pc + 4u + (uint32_t)((int32_t)psx_simm(w) << 2);
                if (bt != latch_pc || pc + 4u == replay_stop_pc)
                    return false;
                uint32_t dw = code[i + 1];
                if (insn_is_branch_or_jump(dw) || gpr_load_target(dw) != 0)
                    return false;
                uint32_t dop = psx_op(dw);
                if (dop == 0x10 && psx_rs(dw) == 0x04 && psx_rd(dw) == PSX_COP0_SR)
                    return false;
                if (dop == 0x00 && (psx_fn(dw) == 0x0C || psx_fn(dw) == 0x0D))
                    return false;
                cur_pc = pc + 8u;
                total_words += 2;
                next_seg = true;
                break;
            }
            pending_load = gpr_load_target(w);
        }
        if (!next_seg)
            return false;
    }
    return false;
}

/* Zero-allocation read-only lookahead: returns true only if following up to 4
 * fall-through blocks from start_pc closes a loop back to entry_pc. Avoids
 * speculatively decoding & rolling back 4 blocks on ~85% of cold blocks! */
static bool fall_closes_loop(uint32_t start_pc, uint32_t entry_pc)
{
    uint32_t cur_pc = start_pc;
    unsigned total_words = 0;
    for (int step = 0; step < 4 && total_words < 96; ++step) {
        if (cur_pc == entry_pc || cur_pc == replay_stop_pc)
            return false;
        int32_t dist = (int32_t)(cur_pc - entry_pc);
        if (dist < -4096 || dist > 4096)
            return false;
        uint32_t phys = psx_backing_address(cur_pc);
        if (phys >= PSX_RAM_SIZE)
            return false;

        static uint32_t peek_buf[JIT_FETCH_WORDS];
        uint32_t *code = jit_fetch_code(cur_pc, peek_buf);
        if (!code)
            return false;

        bool advanced = false;
        for (unsigned i = 0; i < 64 && total_words < 96; ++i, ++total_words) {
            uint32_t pc = cur_pc + i * 4u;
            if (pc == replay_stop_pc)
                return false;
            uint32_t w = code[i];
            uint32_t op = psx_op(w);
            if (op == 0x10 && psx_rs(w) == 0x04 && psx_rd(w) == PSX_COP0_SR)
                return false;
            if (op == 0x00 && (psx_fn(w) == 0x0C || psx_fn(w) == 0x0D ||
                               psx_fn(w) == 0x08 || psx_fn(w) == 0x09))
                return false;
            if (op == 0x02) { /* J */
                return psx_jtgt(pc, w) == entry_pc && (pc + 4u != replay_stop_pc);
            }
            if (op == 0x03) { /* JAL: leaf inlining could continue, allow conservatively? Skip if non-loop */
                return false;
            }
            if ((op >= 0x04 && op <= 0x07) || op == 0x01) {
                if (op == 0x01 && psx_rt(w) >= 0x10)
                    return false;
                uint32_t bt = pc + 4u + (uint32_t)((int32_t)psx_simm(w) << 2);
                if (bt == entry_pc && (pc + 4u != replay_stop_pc))
                    return true;
                if (target_loops_back_to(bt, entry_pc))
                    return true;
                cur_pc = pc + 8u;
                advanced = true;
                break;
            }
        }
        if (!advanced)
            return false;
    }
    return false;
}

static bool decode_single_block(JitRegionIR *ir, uint32_t start_pc, int blk_idx,
                                bool allow_inline_jal, uint32_t stop_before_pc)
{
    static uint32_t edge_words[JIT_FETCH_WORDS];
    uint32_t *code = jit_fetch_code(start_pc, edge_words);
    if (!code)
        return false;

    IrBlock *blk = &ir->blocks[blk_idx];
    memset(blk, 0, sizeof *blk);
    blk->start_pc = start_pc;
    blk->first_insn = ir->num_insns;
    blk->taken_blk = -1;
    blk->fall_blk = -1;

    uint32_t cur_pc = start_pc;
    uint32_t idx = 0;
    uint32_t range_start = start_pc;
    uint16_t range_words = 0;
    uint32_t cycles = 0;
    uint32_t gte_stall = 0;
    uint32_t mdu_stall = 0;
    unsigned pending_load = 0;
    bool done = false;

    while (!done) {
        if (ir->num_insns + 4 >= JIT_MAX_REGION_INSNS || idx >= 96) {
            blk->term_kind = IR_TERM_FALL;
            blk->fall_pc = cur_pc;
            break;
        }
        if (stop_before_pc != 0 && cur_pc == stop_before_pc) {
            blk->term_kind = IR_TERM_FALL;
            blk->fall_pc = cur_pc;
            blk->exit_load_reg = (uint8_t)pending_load;
            break;
        }
        if (cur_pc == replay_stop_pc && cur_pc != ir->entry_pc) {
            blk->term_kind = IR_TERM_STOP;
            blk->fall_pc = cur_pc;
            break;
        }

        uint32_t w = code[idx++];
        range_words++;
        uint32_t op = psx_op(w);

        /* Account async GTE and MDU pipeline stalls accurately */
        uint32_t cost = r3000a_cycle_cost(w);
        if (gte_stall > 0 && gte_reads_result(w)) {
            cost += gte_stall + 1;
            gte_stall = 0;
        }
        if (mdu_stall > 0 && mdu_stalls_pipeline(w)) {
            cost += mdu_stall;
            mdu_stall = 0;
        }
        uint32_t gte_c = gte_compute_cycles(w);
        if (gte_c > 0) {
            gte_stall = gte_c;
            ir->has_gte_calls = 1;
        } else if (gte_stall > 0) {
            gte_stall = (gte_stall > cost) ? (gte_stall - cost) : 0;
        }
        uint32_t mdu_c = mdu_compute_cycles(w);
        if (mdu_c > 0) {
            mdu_stall = mdu_c;
        } else if (mdu_stall > 0) {
            mdu_stall = (mdu_stall > cost) ? (mdu_stall - cost) : 0;
        }

        /* Handle COP0 SR write flag */
        if (op == 0x10) {
            if (psx_rs(w) == 0x04 && psx_rd(w) == PSX_COP0_SR) {
                ir->has_mtc0_sr = 1;
                ir->has_isc_write = 1;
                ir->has_c_calls = 1;
            } else if (psx_rs(w) == 0x10 && psx_fn(w) == 0x10) {
                ir->has_mtc0_sr = 1;
            }
        }

        /* SYSCALL / BREAK terminate immediately (no delay slot) */
        if (op == 0x00 && (psx_fn(w) == 0x0C || psx_fn(w) == 0x0D)) {
            IrInsn *in = &ir->insns[ir->num_insns++];
            memset(in, 0, sizeof *in);
            in->pc = cur_pc;
            in->word = w;
            in->blk_id = (uint8_t)blk_idx;
            in->cycle_before = (uint16_t)cycles;
            in->cycle_cost = (uint16_t)cost;
            in->base_slot = 0xFF;
            in->fwd_src_reg = -1;
            in->load_commit_reg = (uint8_t)pending_load;
            pending_load = 0;
            cycles += cost;
            cur_pc += 4u;
            ir->has_c_calls = 1;
            blk->term_kind = IR_TERM_TRAP;
            blk->fall_pc = cur_pc;
            break;
        }

        /* Check if branch or jump */
        if (insn_is_branch_or_jump(w)) {
            /* Fetch delay slot instruction */
            uint32_t delay_pc = cur_pc + 4u;
            uint32_t dw = code[idx++];
            range_words++;

            /* Small leaf JAL inlining! (Only when no pending load & clean leaf) */
            if (allow_inline_jal && op == 0x03 && pending_load == 0 &&
                !insn_is_branch_or_jump(dw) && gpr_load_target(dw) == 0 &&
                insn_dest_gpr(dw) != 31u &&
                ir->range_count + 2 <= JIT_MAX_RANGES &&
                ir->num_insns + 20 < JIT_MAX_REGION_INSNS) {
                uint32_t callee_pc = psx_jtgt(cur_pc, w);
                uint32_t leaf_words[24];
                int nleaf = check_inline_leaf_jal(callee_pc, leaf_words, 20);
                if (nleaf >= 2 && ir->num_insns + (unsigned)nleaf + 2 < JIT_MAX_REGION_INSNS) {
                    /* Record caller range so far and add callee range for SMC */
                    add_code_range(ir, range_start, range_words);
                    add_code_range(ir, callee_pc, (uint16_t)nleaf);
                    range_start = cur_pc + 8u;
                    range_words = 0;

                    /* Emit JAL link ($ra = cur_pc + 8) as synthetic insn carrying JAL word */
                    IrInsn *jin = &ir->insns[ir->num_insns++];
                    memset(jin, 0, sizeof *jin);
                    jin->pc = cur_pc;
                    jin->word = w;
                    jin->blk_id = (uint8_t)blk_idx;
                    jin->cycle_before = (uint16_t)cycles;
                    jin->cycle_cost = (uint16_t)cost;
                    jin->flags = IR_INSN_INLINED;
                    jin->base_slot = 0xFF;
                    jin->fwd_src_reg = -1;
                    cycles += cost;

                    /* Emit caller delay slot */
                    uint32_t dcost = r3000a_cycle_cost(dw);
                    if (gte_stall > 0 && gte_reads_result(dw)) { dcost += gte_stall + 1; gte_stall = 0; }
                    uint32_t dgc = gte_compute_cycles(dw);
                    if (dgc > 0) { gte_stall = dgc; ir->has_gte_calls = 1; }
                    if (gte_stall > 0) gte_stall--;
                    IrInsn *din = &ir->insns[ir->num_insns++];
                    memset(din, 0, sizeof *din);
                    din->pc = delay_pc;
                    din->word = dw;
                    din->blk_id = (uint8_t)blk_idx;
                    din->cycle_before = (uint16_t)cycles;
                    din->cycle_cost = (uint16_t)dcost;
                    din->flags = IR_INSN_DELAY_SLOT | IR_INSN_INLINED;
                    din->base_slot = 0xFF;
                    din->fwd_src_reg = -1;
                    cycles += dcost;

                    /* Emit leaf callee instructions (skipping JR $ra itself, keeping its delay slot!) */
                    unsigned leaf_pend = 0;
                    for (int li = 0; li < nleaf; ++li) {
                        uint32_t lw = leaf_words[li];
                        uint32_t lpc = callee_pc + (uint32_t)li * 4u;
                        uint32_t lcost = r3000a_cycle_cost(lw);
                        if (gte_stall > 0 && gte_reads_result(lw)) { lcost += gte_stall + 1; gte_stall = 0; }
                        uint32_t lgc = gte_compute_cycles(lw);
                        if (lgc > 0) { gte_stall = lgc; ir->has_gte_calls = 1; }
                        if (gte_stall > 0) gte_stall--;

                        if (li == nleaf - 2) {
                            /* JR $ra is a clean non-faulting load delay slot: commit directly! */
                            cycles += lcost;
                            if (leaf_pend) {
                                ir->insns[ir->num_insns - 1].load_out_reg = 0;
                                leaf_pend = 0;
                            }
                            continue;
                        }
                        IrInsn *lin = &ir->insns[ir->num_insns++];
                        memset(lin, 0, sizeof *lin);
                        lin->pc = lpc;
                        lin->word = lw;
                        lin->blk_id = (uint8_t)blk_idx;
                        lin->cycle_before = (uint16_t)cycles;
                        lin->cycle_cost = (uint16_t)lcost;
                        lin->flags = IR_INSN_INLINED;
                        lin->base_slot = 0xFF;
                        lin->fwd_src_reg = -1;
                        lin->load_commit_reg = (uint8_t)leaf_pend;
                        leaf_pend = gpr_load_target(lw);
                        lin->load_out_reg = (uint8_t)leaf_pend;
                        cycles += lcost;
                    }
                    pending_load = 0;
                    cur_pc += 8u;
                    continue;
                }
            }

            /* Normal block-terminating branch/jump */
            IrInsn *bin = &ir->insns[ir->num_insns++];
            memset(bin, 0, sizeof *bin);
            bin->pc = cur_pc;
            bin->word = w;
            bin->blk_id = (uint8_t)blk_idx;
            bin->cycle_before = (uint16_t)cycles;
            bin->cycle_cost = (uint16_t)cost;
            bin->base_slot = 0xFF;
            bin->fwd_src_reg = -1;
            /* Pending load from before branch commits AFTER branch evaluates, BEFORE delay slot */
            bin->load_commit_reg = (uint8_t)pending_load;
            pending_load = 0;
            cycles += cost;

            /* Delay slot instruction */
            uint32_t dcost = r3000a_cycle_cost(dw);
            if (gte_stall > 0 && gte_reads_result(dw)) { dcost += gte_stall + 1; gte_stall = 0; }
            uint32_t dgc = gte_compute_cycles(dw);
            if (dgc > 0) { gte_stall = dgc; ir->has_gte_calls = 1; }
            if (gte_stall > 0) gte_stall--;
            if (psx_op(dw) == 0x10) {
                if (psx_rs(dw) == 0x04 && psx_rd(dw) == PSX_COP0_SR) {
                    ir->has_mtc0_sr = 1;
                    ir->has_isc_write = 1;
                    ir->has_c_calls = 1;
                } else if (psx_rs(dw) == 0x10 && psx_fn(dw) == 0x10) {
                    ir->has_mtc0_sr = 1;
                }
            }

            IrInsn *din = &ir->insns[ir->num_insns++];
            memset(din, 0, sizeof *din);
            din->pc = delay_pc;
            din->word = dw;
            din->blk_id = (uint8_t)blk_idx;
            din->cycle_before = (uint16_t)cycles;
            din->cycle_cost = (uint16_t)dcost;
            din->flags = IR_INSN_DELAY_SLOT;
            din->base_slot = 0xFF;
            din->fwd_src_reg = -1;
            unsigned slot_load = gpr_load_target(dw);
            din->load_out_reg = (uint8_t)slot_load;
            cycles += dcost;

            blk->branch_op = (uint8_t)op;
            blk->branch_rs = (uint8_t)psx_rs(w);
            blk->branch_rt = (uint8_t)psx_rt(w);
            blk->fall_pc = cur_pc + 8u;
            blk->exit_load_reg = (uint8_t)slot_load;

            if (op == 0x02 || op == 0x03) {
                blk->term_kind = IR_TERM_JUMP;
                blk->target_pc = psx_jtgt(cur_pc, w);
            } else if (op == 0x00) {
                blk->term_kind = IR_TERM_JR;
                blk->jr_reg = (uint8_t)psx_rs(w);
            } else {
                blk->term_kind = IR_TERM_BRANCH;
                blk->target_pc = cur_pc + 4u + (uint32_t)((int32_t)psx_simm(w) << 2);
            }

            cur_pc += 8u;
            done = true;
            break;
        }

        /* Regular non-branch instruction */
        IrInsn *in = &ir->insns[ir->num_insns++];
        memset(in, 0, sizeof *in);
        in->pc = cur_pc;
        in->word = w;
        in->blk_id = (uint8_t)blk_idx;
        in->cycle_before = (uint16_t)cycles;
        in->cycle_cost = (uint16_t)cost;
        in->base_slot = 0xFF;
        in->fwd_src_reg = -1;
        in->load_commit_reg = (uint8_t)pending_load;
        unsigned ld_dst = gpr_load_target(w);
        in->load_out_reg = (uint8_t)ld_dst;
        pending_load = ld_dst;
        cycles += cost;
        cur_pc += 4u;

    }

    /* Resolve intra-block immediate loads: if instruction i loads reg R,
     * and instruction i+1 (not a branch!) does NOT read R, does NOT overwrite R,
     * and cannot fault while R is pending -> store directly into R (zero spill!). */
    uint16_t last = ir->num_insns;
    for (uint16_t i = blk->first_insn; i + 1 < last; ++i) {
        IrInsn *cur = &ir->insns[i];
        if (!cur->load_out_reg)
            continue;
        unsigned r = cur->load_out_reg;
        IrInsn *nxt = &ir->insns[i + 1];
        /* Never fold across a branch or if nxt is delay slot of a branch before cur */
        if (insn_is_branch_or_jump(nxt->word))
            continue;
        uint32_t rmask = insn_read_mask(nxt->word);
        unsigned ndst = insn_dest_gpr(nxt->word);
        /* LWL/LWR to same reg merges into pending load: keep deferred! */
        uint32_t nop = psx_op(nxt->word);
        if ((nop == 0x22 || nop == 0x26) && psx_rt(nxt->word) == r)
            continue;
        /* Keep load deferred across any instruction that could fault/trap */
        bool nxt_faults = (nop >= 0x20 && nop <= 0x2E) ||
                          (nop >= 0x10 && nop <= 0x13) ||
                          (nop >= 0x30 && nop <= 0x3B) ||
                          nop == 0x08 ||
                          (nop == 0x00 && (psx_fn(nxt->word) == 0x0C || psx_fn(nxt->word) == 0x0D ||
                                           psx_fn(nxt->word) == 0x20 || psx_fn(nxt->word) == 0x22));
        if (!nxt_faults && !(rmask & (1u << r)) && ndst != r) {
            /* Safe to commit load directly into register r! */
            cur->load_out_reg = 0;
            nxt->load_commit_reg = 0;
        }
    }

    /* If block ended with pending_load (no branch delay slot), commit on exit */
    if (pending_load != 0 && blk->exit_load_reg == 0)
        blk->exit_load_reg = (uint8_t)pending_load;

    add_code_range(ir, range_start, range_words);
    blk->end_pc = cur_pc;
    blk->insn_count = (uint16_t)(ir->num_insns - blk->first_insn);
    blk->cycle_count = (uint16_t)(cycles > 0 ? cycles : 1);
    return true;
}

/* ================================================================
 *  Idle / Polling Pattern Detector (preserves ee-counter-wait & P-IDLE)
 * ================================================================ */
static void detect_idle_patterns(JitRegionIR *ir)
{
    if (ir->num_blocks != 1 || ir->range_count != 1)
        return;
    const IrBlock *b0 = &ir->blocks[0];
    if (b0->target_pc != ir->entry_pc)
        return;
    if (b0->term_kind != IR_TERM_JUMP && b0->term_kind != IR_TERM_BRANCH)
        return;
    unsigned words = (b0->end_pc - b0->start_pc) / 4u;
    if (words == 2 && b0->insn_count == 2 && ir->insns[1].word == 0) {
        uint32_t op = psx_op(ir->insns[0].word);
        if (op == 0x02) ir->is_idle = 1;
        else if (op >= 0x04 && op <= 0x07) ir->is_idle = 2;
    } else if (words == 3 && b0->insn_count == 3 && ir->insns[2].word == 0) {
        uint32_t dec = ir->insns[0].word;
        uint32_t br = ir->insns[1].word;
        unsigned reg = psx_rt(dec);
        if (psx_op(dec) == 0x09 && reg != 0 && psx_rs(dec) == reg &&
            psx_simm(dec) == -1 && psx_op(br) == 0x05 &&
            psx_rs(br) == reg && psx_rt(br) == 0) {
            ir->is_idle = 3;
            ir->timeout_reg = (uint8_t)reg;
        }
    }
}

/* ================================================================
 *  Multi-Block Trace & Inner-Loop Builder
 * ================================================================ */
bool jit_build_region(uint32_t entry_pc, JitRegionIR *ir)
{
    /* Zero only scalar header fields (avoids wiping ~8.5 KiB of insns[] on EE D-cache!) */
    ir->entry_pc = entry_pc;
    ir->num_blocks = 0;
    ir->num_insns = 0;
    ir->range_count = 0;
    ir->is_loop = 0;
    ir->has_mtc0_sr = 0;
    ir->has_isc_write = 0;
    ir->has_c_calls = 0;
    ir->has_gte_calls = 0;
    ir->isc_skip = 0;
    ir->bios_hook = 0;
    ir->is_idle = 0;
    ir->timeout_reg = 0;
    ir->regs_read = 0;
    ir->regs_written = 0;
    ir->regs_wbr = 0;
    ir->indep_load_mask = 0;
    ir->num_bases = 0;
    ir->num_borrows = 0;
    ir->borrowed_local_mask = 0;
    ir->borrowed_orig_mask = 0;

    uint32_t phys = entry_pc & 0x1FFFFFFFu;
    if (phys == 0xA0u || phys == 0xB0u || phys == 0xC0u)
        ir->bios_hook = (uint8_t)phys;

    /* Decode entry block 0 */
    if (!decode_single_block(ir, entry_pc, 0, ir->bios_hook == 0, 0))
        return false;
    ir->num_blocks = 1;

    ir->indep_load_mask = ir->bios_hook ? 0u : jit_independent_load_regs(ir->insns[0].word);

    /* Never form multi-block traces/loops on BIOS HLE hooks or right at replay_stop_pc */
    if (ir->bios_hook || ir->has_mtc0_sr) {
        ir->isc_skip = (!ir->has_mtc0_sr && !(cpu.cop0[PSX_COP0_SR] & (1u << 16))) ? 1 : 0;
        return true;
    }

    /* Check if block 0 is a direct self-loop */
    IrBlock *b0 = &ir->blocks[0];
    if (b0->exit_load_reg == 0 && b0->target_pc == entry_pc &&
        entry_pc != replay_stop_pc &&
        ((b0->term_kind == IR_TERM_BRANCH && b0->branch_op != 0x01) ||
         (b0->term_kind == IR_TERM_BRANCH && b0->branch_op == 0x01 && b0->branch_rt < 0x10) ||
         (b0->term_kind == IR_TERM_JUMP && b0->branch_op == 0x02))) {
        detect_idle_patterns(ir);
        /* Do NOT wrap trivial 2-3 insn idle loops in native back-edge so run_jit_chain
         * idle-skip / timeout math still triggers cleanly on first exit! */
        if (ir->is_idle == 0) {
            b0->taken_blk = 0;
            b0->is_back_edge = 1;
            b0->is_loop_header = 1;
            ir->is_loop = 1;
        }
        ir->isc_skip = (!ir->has_mtc0_sr && !(cpu.cop0[PSX_COP0_SR] & (1u << 16))) ? 1 : 0;
        return true;
    }

    /* Snapshot block 0 so any failed extension rolls back cleanly with zero bloat. */
    const uint16_t snap_insns = ir->num_insns;
    const uint8_t  snap_ranges = ir->range_count;
    const JitCodeRange snap_range0 = ir->ranges[0];
    const uint8_t  snap_gte = ir->has_gte_calls;
    const uint8_t  snap_cc = ir->has_c_calls;

    /* Case A0: Multi-guard diamond inner loop (b0 -> b1 -> ... -> b_{k-1} -> b_latch -> b0)!
     * Every early-skip guard branches directly to b_latch while the visible-body chain falls
     * straight through into b_latch — keeping ALL culled & visible paths inside one compiled loop! */
    if (b0->exit_load_reg == 0 &&
        b0->term_kind == IR_TERM_BRANCH &&
        !(b0->branch_op == 0x01 && b0->branch_rt >= 0x10) &&
        entry_pc != replay_stop_pc &&
        ir->num_insns < 96 &&
        ir->range_count + 2 <= JIT_MAX_RANGES &&
        target_loops_back_to(b0->target_pc, entry_pc) &&
        fall_reaches_latch(b0->fall_pc, b0->target_pc, entry_pc)) {
        uint32_t latch_pc = b0->target_pc;
        uint32_t next_pc = b0->fall_pc;
        int idx = 1;
        bool reached_latch = false;

        while (idx <= 4 && ir->num_insns < 120) {
            if (!decode_single_block(ir, next_pc, idx, false, latch_pc))
                break;
            IrBlock *bi = &ir->blocks[idx];
            if (ir->has_mtc0_sr || bi->exit_load_reg != 0)
                break;
            if ((bi->term_kind == IR_TERM_FALL && bi->fall_pc == latch_pc) ||
                (bi->term_kind == IR_TERM_JUMP && bi->branch_op == 0x02 &&
                 bi->target_pc == latch_pc)) {
                reached_latch = true;
                ++idx;
                break;
            }
            if (bi->term_kind == IR_TERM_BRANCH &&
                !(bi->branch_op == 0x01 && bi->branch_rt >= 0x10) &&
                bi->target_pc == latch_pc &&
                bi->fall_pc != latch_pc && bi->fall_pc != entry_pc &&
                bi->fall_pc != replay_stop_pc) {
                next_pc = bi->fall_pc;
                ++idx;
                continue;
            }
            break;
        }

        if (reached_latch && idx < JIT_MAX_REGION_BLKS &&
            decode_single_block(ir, latch_pc, idx, false, 0)) {
            IrBlock *bl = &ir->blocks[idx];
            if (!ir->has_mtc0_sr && bl->exit_load_reg == 0 && bl->target_pc == entry_pc &&
                ((bl->term_kind == IR_TERM_BRANCH && !(bl->branch_op == 0x01 && bl->branch_rt >= 0x10)) ||
                 (bl->term_kind == IR_TERM_JUMP && bl->branch_op == 0x02))) {
                ir->num_blocks = (uint16_t)(idx + 1);
                for (int g = 0; g < idx - 1; ++g) {
                    ir->blocks[g].fall_blk = (int8_t)(g + 1);
                    ir->blocks[g].taken_blk = (int8_t)idx;
                }
                IrBlock *body = &ir->blocks[idx - 1];
                if (body->term_kind == IR_TERM_FALL) body->fall_blk = (int8_t)idx;
                else body->taken_blk = (int8_t)idx;
                bl->is_merge = 1;
                bl->taken_blk = 0;
                bl->is_back_edge = 1;
                b0->is_loop_header = 1;
                ir->is_loop = 1;
                ir->isc_skip = (!ir->has_mtc0_sr && !(cpu.cop0[PSX_COP0_SR] & (1u << 16))) ? 1 : 0;
                return true;
            }
        }
        /* Roll back partial diamond decode cleanly before trying 2-block loop */
        ir->num_blocks = 1;
        ir->num_insns = snap_insns;
        ir->range_count = snap_ranges;
        ir->ranges[0] = snap_range0;
        b0->fall_blk = -1;
        b0->taken_blk = -1;
        ir->has_mtc0_sr = 0;
        ir->has_isc_write = 0;
        ir->has_gte_calls = snap_gte;
        ir->has_c_calls = snap_cc;
    }

    /* Fast zero-alloc check: only enter multi-block decode if block 0 can close a loop! */
    bool can_loop = (b0->exit_load_reg == 0 &&
                     b0->term_kind == IR_TERM_BRANCH &&
                     !(b0->branch_op == 0x01 && b0->branch_rt >= 0x10) &&
                     (target_loops_back_to(b0->target_pc, entry_pc) ||
                      fall_closes_loop(b0->fall_pc, entry_pc)));

    /* Trace extension loop: look for 2-block loops or fall-through loops back to entry_pc */
    int cur_b = 0;
    while (can_loop && ir->num_blocks < 5 && ir->num_insns < 110 && !ir->has_mtc0_sr) {
        IrBlock *blk = &ir->blocks[cur_b];
        if (blk->exit_load_reg != 0)
            break;

        /* Case A: 2-block inner loop! (e.g. Ridge Racer 8004E994 -> 8004E9E0 -> 8004E994) */
        if (blk->term_kind == IR_TERM_BRANCH &&
            !(blk->branch_op == 0x01 && blk->branch_rt >= 0x10) &&
            ir->range_count < JIT_MAX_RANGES &&
            target_loops_back_to(blk->target_pc, entry_pc)) {
            int next_b = ir->num_blocks;
            if (decode_single_block(ir, blk->target_pc, next_b, false, 0)) {
                ir->num_blocks++;
                IrBlock *nb = &ir->blocks[next_b];
                if (nb->exit_load_reg == 0 && nb->target_pc == entry_pc &&
                    entry_pc != replay_stop_pc && !ir->has_mtc0_sr) {
                    blk->taken_blk = (int8_t)next_b;
                    nb->taken_blk = 0;
                    nb->is_back_edge = 1;
                    ir->blocks[0].is_loop_header = 1;
                    ir->is_loop = 1;
                    break;
                }
            }
            break;
        }

        /* Case B: Follow fall-through to close a loop back to entry_pc */
        if (blk->term_kind == IR_TERM_BRANCH &&
            blk->fall_pc != replay_stop_pc &&
            blk->fall_pc != entry_pc) {
            int next_b = ir->num_blocks;
            if (!decode_single_block(ir, blk->fall_pc, next_b, true, 0))
                break;
            ir->num_blocks++;
            blk->fall_blk = (int8_t)next_b;
            cur_b = next_b;

            /* Did this continuation close a natural loop back to entry_pc? */
            IrBlock *nb = &ir->blocks[cur_b];
            if (nb->exit_load_reg == 0 && nb->target_pc == entry_pc &&
                entry_pc != replay_stop_pc && !ir->has_mtc0_sr &&
                ((nb->term_kind == IR_TERM_BRANCH && !(nb->branch_op == 0x01 && nb->branch_rt >= 0x10)) ||
                 (nb->term_kind == IR_TERM_JUMP && nb->branch_op == 0x02))) {
                nb->taken_blk = 0;
                nb->is_back_edge = 1;
                ir->blocks[0].is_loop_header = 1;
                ir->is_loop = 1;
                break;
            }
            continue;
        }
        break;
    }

    if (!ir->is_loop && ir->num_blocks > 1) {
        /* No loop closed: roll back cleanly to block 0 (zero code duplication!). */
        ir->num_blocks = 1;
        ir->num_insns = snap_insns;
        ir->range_count = snap_ranges;
        ir->ranges[0] = snap_range0;
        ir->blocks[0].fall_blk = -1;
        ir->blocks[0].taken_blk = -1;
        ir->has_mtc0_sr = 0;
        ir->has_isc_write = 0;
        ir->has_gte_calls = snap_gte;
        ir->has_c_calls = snap_cc;
    }

    ir->isc_skip = (!ir->has_mtc0_sr && !(cpu.cop0[PSX_COP0_SR] & (1u << 16))) ? 1 : 0;
    return true;
}

/* ================================================================
 *  Optimizer Passes (Dataflow, Sign-Bits, DCE, Base Hoisting, Regalloc)
 * ================================================================ */
static bool is_mem_load_op(uint32_t op, int *size, bool *is_signed)
{
    switch (op) {
    case 0x20: *size = 1; *is_signed = true;  return true;
    case 0x24: *size = 1; *is_signed = false; return true;
    case 0x21: *size = 2; *is_signed = true;  return true;
    case 0x25: *size = 2; *is_signed = false; return true;
    case 0x23: *size = 4; *is_signed = true;  return true;
    case 0x32: *size = 4; *is_signed = true;  return true; /* LWC2 */
    default:   return false;
    }
}

static bool is_mem_store_op(uint32_t op, int *size)
{
    switch (op) {
    case 0x28: *size = 1; return true;
    case 0x29: *size = 2; return true;
    case 0x2B: *size = 4; return true;
    case 0x3A: *size = 4; return true; /* SWC2 */
    default:   return false;
    }
}

/* Pass 1: Forward dataflow (constants, sign-bits, overflow proofs, alignment) */
static void opt_forward_dataflow(JitRegionIR *ir)
{
    typedef struct {
        bool     is_const;
        uint32_t val;
        uint8_t  min_sb;    /* 1..32 guaranteed leading sign bits */
        uint8_t  align;     /* guaranteed zero low bits: 0, 1, or 3 */
    } RegFact;

    RegFact rf[32];

    for (unsigned bi = 0; bi < ir->num_blocks; ++bi) {
        IrBlock *blk = &ir->blocks[bi];

        /* Reset facts at loop header (entry merges with back-edge) and at non-fall blocks.
         * Carry facts across straight-line fall-through continuations (blk-1 -> fall_blk). */
        bool carry = (bi > 0 && !blk->is_merge && ir->blocks[bi - 1].fall_blk == (int)bi);
        if (!carry) {
            for (unsigned r = 0; r < 32; ++r) {
                rf[r].is_const = (r == 0);
                rf[r].val = 0;
                rf[r].min_sb = (r == 0) ? 32 : 1;
                rf[r].align = (r == 0) ? 3 : 0;
            }
        }

        uint16_t end = blk->first_insn + blk->insn_count;
        for (uint16_t i = blk->first_insn; i < end; ++i) {
            IrInsn *in = &ir->insns[i];
            uint32_t w = in->word;

            /* If a deferred load commits on this insn (INCLUDING NOP!), invalidate its facts! */
            if (in->load_commit_reg) {
                unsigned cr = in->load_commit_reg;
                rf[cr].is_const = false;
                rf[cr].min_sb = 1;
                rf[cr].align = 0;
            }
            if (w == 0) continue;

            uint32_t op = psx_op(w);
            unsigned rs = psx_rs(w), rt = psx_rt(w), rd = psx_rd(w);
            int16_t simm = psx_simm(w);
            uint16_t uimm = psx_uimm(w);

            in->min_sb_rs = rf[rs].min_sb;
            in->min_sb_rt = rf[rt].min_sb;
            if (rf[rs].is_const) { in->flags |= IR_INSN_RS_CONST; in->const_rs = rf[rs].val; }
            if (rf[rt].is_const) { in->flags |= IR_INSN_RT_CONST; in->const_rt = rf[rt].val; }

            /* Predict JR target if constant */
            if (op == 0x00 && (psx_fn(w) == 0x08 || psx_fn(w) == 0x09)) {
                if (rf[rs].is_const && !(rf[rs].val & 3u)) {
                    blk->jr_has_pred = 1;
                    blk->jr_pred_pc = rf[rs].val;
                }
                if (psx_fn(w) == 0x09 && rd != 0) {
                    rf[rd].is_const = true;
                    rf[rd].val = in->pc + 8u;
                    rf[rd].min_sb = count_sign_bits32(rf[rd].val);
                    rf[rd].align = 3;
                }
                continue;
            }

            if (op == 0x03) { /* JAL */
                rf[31].is_const = true;
                rf[31].val = in->pc + 8u;
                rf[31].min_sb = count_sign_bits32(rf[31].val);
                rf[31].align = 3;
                continue;
            }
            if (op == 0x01 && (rt == 0x10 || rt == 0x11)) { /* BLTZAL/BGEZAL */
                rf[31].is_const = true;
                rf[31].val = in->pc + 8u;
                rf[31].min_sb = count_sign_bits32(rf[31].val);
                rf[31].align = 3;
                continue;
            }

            /* Memory alignment tracking */
            int msz = 0;
            bool msig = false;
            if (is_mem_load_op(op, &msz, &msig)) {
                if (msz > 1 && ((rf[rs].align & (msz - 1)) == (msz - 1)) && ((simm & (msz - 1)) == 0))
                    in->flags |= IR_INSN_SKIP_ALIGN;
                /* After an aligned load succeeds, base is known aligned! */
                if (msz == 4 && (simm & 3) == 0 && (in->load_out_reg == 0 && rt != rs))
                    rf[rs].align = 3;
                else if (msz == 2 && (simm & 1) == 0 && (in->load_out_reg == 0 && rt != rs))
                    rf[rs].align |= 1;

                if (op != 0x32 && rt != 0 && in->load_out_reg == 0) {
                    rf[rt].is_const = false;
                    rf[rt].align = 0;
                    if (msz == 1)      rf[rt].min_sb = msig ? 25 : 24;
                    else if (msz == 2) rf[rt].min_sb = msig ? 17 : 16;
                    else               rf[rt].min_sb = 1;
                }
                continue;
            }
            if (is_mem_store_op(op, &msz)) {
                if (msz > 1 && ((rf[rs].align & (msz - 1)) == (msz - 1)) && ((simm & (msz - 1)) == 0))
                    in->flags |= IR_INSN_SKIP_ALIGN;
                if (msz == 4 && (simm & 3) == 0) rf[rs].align = 3;
                else if (msz == 2 && (simm & 1) == 0) rf[rs].align |= 1;
                continue;
            }

            /* ALU constant folding & sound leading-sign-bit transfer */
            unsigned dst = insn_dest_gpr(w);
            if (op == 0x00) {
                uint32_t fn = psx_fn(w);
                unsigned sa = psx_sa(w);
                if (fn == 0x20 || fn == 0x22) { /* ADD / SUB */
                    if (rf[rs].min_sb >= 2 && rf[rt].min_sb >= 2)
                        in->flags |= IR_INSN_NO_OVF;
                }
                if (dst == 0) continue;
                RegFact res = {false, 0, 1, 0};
                if (fn == 0x00 && rf[rt].is_const) { /* SLL */
                    res.is_const = true; res.val = rf[rt].val << sa;
                } else if (fn == 0x02 && rf[rt].is_const) { /* SRL */
                    res.is_const = true; res.val = rf[rt].val >> sa;
                } else if (fn == 0x03 && rf[rt].is_const) { /* SRA */
                    res.is_const = true; res.val = (uint32_t)((int32_t)rf[rt].val >> sa);
                } else if (rf[rs].is_const && rf[rt].is_const) {
                    uint32_t a = rf[rs].val, b = rf[rt].val;
                    bool fold = true;
                    switch (fn) {
                    case 0x04: res.val = b << (a & 31u); break;
                    case 0x06: res.val = b >> (a & 31u); break;
                    case 0x07: res.val = (uint32_t)((int32_t)b >> (a & 31u)); break;
                    case 0x21: res.val = a + b; break;
                    case 0x23: res.val = a - b; break;
                    case 0x24: res.val = a & b; break;
                    case 0x25: res.val = a | b; break;
                    case 0x26: res.val = a ^ b; break;
                    case 0x27: res.val = ~(a | b); break;
                    case 0x2A: res.val = ((int32_t)a < (int32_t)b) ? 1u : 0u; break;
                    case 0x2B: res.val = (a < b) ? 1u : 0u; break;
                    case 0x20:
                        if (!((a ^ b) & 0x80000000u) && (((a + b) ^ a) & 0x80000000u)) fold = false;
                        else { res.val = a + b; in->flags |= IR_INSN_NO_OVF; }
                        break;
                    case 0x22:
                        if (((a ^ b) & 0x80000000u) && (((a - b) ^ a) & 0x80000000u)) fold = false;
                        else { res.val = a - b; in->flags |= IR_INSN_NO_OVF; }
                        break;
                    default: fold = false; break;
                    }
                    res.is_const = fold;
                }
                if (res.is_const) {
                    res.min_sb = count_sign_bits32(res.val);
                    res.align = ((res.val & 3u) == 0) ? 3 : ((res.val & 1u) == 0 ? 1 : 0);
                    in->flags |= IR_INSN_FOLDED;
                    in->const_res = res.val;
                } else {
                    switch (fn) {
                    case 0x00:
                        res.min_sb = rf[rt].min_sb > sa ? (uint8_t)(rf[rt].min_sb - sa) : 1;
                        res.align = (sa >= 2) ? 3 : (sa == 1 ? 1 : rf[rt].align);
                        break;
                    case 0x02:
                        res.min_sb = (sa >= 1) ? (uint8_t)sa : rf[rt].min_sb;
                        break;
                    case 0x03:
                        res.min_sb = (uint8_t)(sa + 1 > 32 ? 32 : sa + 1);
                        if (rf[rt].min_sb + sa > res.min_sb)
                            res.min_sb = (uint8_t)(rf[rt].min_sb + sa > 32 ? 32 : rf[rt].min_sb + sa);
                        break;
                    case 0x20: case 0x21: case 0x22: case 0x23: {
                        uint8_t m = rf[rs].min_sb < rf[rt].min_sb ? rf[rs].min_sb : rf[rt].min_sb;
                        res.min_sb = m > 1 ? (uint8_t)(m - 1) : 1;
                        res.align = rf[rs].align & rf[rt].align;
                        break;
                    }
                    case 0x24: case 0x25: case 0x26: case 0x27:
                        res.min_sb = rf[rs].min_sb < rf[rt].min_sb ? rf[rs].min_sb : rf[rt].min_sb;
                        res.align = (fn == 0x24) ? (rf[rs].align | rf[rt].align) : (rf[rs].align & rf[rt].align);
                        break;
                    case 0x2A: case 0x2B:
                        res.min_sb = 31;
                        break;
                    default:
                        break;
                    }
                }
                rf[dst] = res;
            } else if (op >= 0x08 && op <= 0x0F) {
                if (op == 0x08 && rf[rs].min_sb >= 2)
                    in->flags |= IR_INSN_NO_OVF;
                if (dst == 0) continue;
                RegFact res = {false, 0, 1, 0};
                if (op == 0x0F) {
                    res.is_const = true;
                    res.val = (uint32_t)uimm << 16;
                } else if (rf[rs].is_const) {
                    uint32_t a = rf[rs].val;
                    bool fold = true;
                    switch (op) {
                    case 0x08: {
                        uint32_t b = (uint32_t)(int32_t)simm;
                        if (!((a ^ b) & 0x80000000u) && (((a + b) ^ a) & 0x80000000u)) fold = false;
                        else { res.val = a + b; in->flags |= IR_INSN_NO_OVF; }
                        break;
                    }
                    case 0x09: res.val = a + (uint32_t)(int32_t)simm; break;
                    case 0x0A: res.val = ((int32_t)a < (int32_t)simm) ? 1u : 0u; break;
                    case 0x0B: res.val = (a < (uint32_t)(int32_t)simm) ? 1u : 0u; break;
                    case 0x0C: res.val = a & uimm; break;
                    case 0x0D: res.val = a | uimm; break;
                    case 0x0E: res.val = a ^ uimm; break;
                    default: fold = false; break;
                    }
                    res.is_const = fold;
                }
                if (res.is_const) {
                    res.min_sb = count_sign_bits32(res.val);
                    res.align = ((res.val & 3u) == 0) ? 3 : ((res.val & 1u) == 0 ? 1 : 0);
                    in->flags |= IR_INSN_FOLDED;
                    in->const_res = res.val;
                } else {
                    switch (op) {
                    case 0x08: case 0x09: {
                        uint8_t isb = count_sign_bits32((uint32_t)(int32_t)simm);
                        uint8_t m = rf[rs].min_sb < isb ? rf[rs].min_sb : isb;
                        res.min_sb = m > 1 ? (uint8_t)(m - 1) : 1;
                        if ((simm & 3) == 0) res.align = rf[rs].align;
                        else if ((simm & 1) == 0) res.align = rf[rs].align & 1;
                        break;
                    }
                    case 0x0A: case 0x0B:
                        res.min_sb = 31;
                        break;
                    case 0x0C: /* ANDI uimm -> upper 16 bits are 0! */
                        res.min_sb = count_sign_bits32((uint32_t)uimm);
                        if (res.min_sb < 16) res.min_sb = 16;
                        if ((uimm & 3u) == 0) res.align = 3;
                        else if ((uimm & 1u) == 0) res.align = 1;
                        else res.align = rf[rs].align;
                        break;
                    case 0x0D: case 0x0E: {
                        uint8_t isb = count_sign_bits32((uint32_t)uimm);
                        res.min_sb = rf[rs].min_sb < isb ? rf[rs].min_sb : isb;
                        if ((uimm & 3u) == 0) res.align = rf[rs].align;
                        break;
                    }
                    default:
                        break;
                    }
                }
                rf[dst] = res;
            } else if (dst != 0 && in->load_out_reg == 0) {
                rf[dst].is_const = false;
                rf[dst].min_sb = 1;
                rf[dst].align = 0;
            }
        }
    }
}

/* Pass 2: Intra-block backward liveness DCE & region read/write summaries */
static void opt_liveness_and_dce(JitRegionIR *ir)
{
    uint32_t seen_any = 0;
    ir->regs_read = 0;
    ir->regs_written = 0;
    ir->regs_wbr = 0;

    for (unsigned bi = 0; bi < ir->num_blocks; ++bi) {
        IrBlock *blk = &ir->blocks[bi];
        uint16_t first = blk->first_insn;
        uint16_t last = first + blk->insn_count;

        /* Backward DCE within each basic block (conservatively live at block exits) */
        uint32_t live = ~1u;
        for (int i = (int)last - 1; i >= (int)first; --i) {
            IrInsn *in = &ir->insns[i];
            if (in->word == 0) continue;
            unsigned dst = insn_dest_gpr(in->word);
            bool no_ovf = (in->flags & IR_INSN_NO_OVF) != 0;
            if (dst != 0 && !(live & (1u << dst)) && insn_is_pure_alu(in->word, no_ovf) &&
                !(in->flags & IR_INSN_DELAY_SLOT) && in->load_commit_reg == 0) {
                in->flags |= IR_INSN_DEAD;
                continue;
            }
            uint32_t op = psx_op(in->word);
            bool may_fault = (op >= 0x20 && op <= 0x2E) ||
                             (op >= 0x11 && op <= 0x13) ||
                             (op >= 0x30 && op <= 0x3B) ||
                             (op == 0x08 && !no_ovf) ||
                             (op == 0x00 && (psx_fn(in->word) == 0x0C || psx_fn(in->word) == 0x0D ||
                                             ((psx_fn(in->word) == 0x20 || psx_fn(in->word) == 0x22) && !no_ovf)));
            if (may_fault) {
                live = ~1u;
            } else {
                if (dst != 0 && in->load_out_reg == 0)
                    live &= ~(1u << dst);
                live |= insn_read_mask(in->word);
            }
        }

        /* Collect region-wide read/write/WBR masks (skipping dead insns) */
        bool seen_faultable = false;
        for (uint16_t i = first; i < last; ++i) {
            IrInsn *in = &ir->insns[i];
            if (in->word == 0 || (in->flags & IR_INSN_DEAD)) continue;
            uint32_t rm = insn_read_mask(in->word);
            unsigned dst = insn_dest_gpr(in->word);
            uint32_t op = psx_op(in->word);
            bool no_ovf = (in->flags & IR_INSN_NO_OVF) != 0;
            bool may_fault = (op >= 0x20 && op <= 0x2E) ||
                             (op >= 0x10 && op <= 0x13) ||
                             (op >= 0x30 && op <= 0x3B) ||
                             (op == 0x08 && !no_ovf) ||
                             (op == 0x00 && (psx_fn(in->word) == 0x0C || psx_fn(in->word) == 0x0D ||
                                             ((psx_fn(in->word) == 0x20 || psx_fn(in->word) == 0x22) && !no_ovf)));
            if (may_fault || (in->flags & IR_INSN_DELAY_SLOT))
                seen_faultable = true;
            ir->regs_read |= rm;
            seen_any |= rm;
            if (dst != 0) {
                if (!seen_faultable && in->load_out_reg == 0 &&
                    !(seen_any & (1u << dst)) && bi == 0 && !ir->is_loop)
                    ir->regs_wbr |= (1u << dst);
                ir->regs_written |= (1u << dst);
                seen_any |= (1u << dst);
            }
            if (in->load_commit_reg) {
                ir->regs_written |= (1u << in->load_commit_reg);
                seen_any |= (1u << in->load_commit_reg);
            }
        }
    }
    ir->regs_read &= ~1u;
    ir->regs_written &= ~1u;
    ir->regs_wbr &= ~1u;
}

/* Pass 3: Discover memory base slots (invariant AND per-span modified bases!) & store->load fwd
 *
 * CRITICAL HARDWARE INVARIANT:
 *   store_window_base (0x68600000 / 0x42600000) ONLY has a TLB_STORE refill handler;
 *   an EE load (lw/lh/lb) to an evicted store-window page raises an unhandled TLB_LOAD!
 *   Therefore read base slots (is_store=0 -> wired LOAD_WINDOW_BASE / psx_ram, 0 refills)
 *   and write base slots (is_store=1 -> store_window_base, stores only) are strictly separate. */
static void opt_memory_bases_and_fwd(JitRegionIR *ir)
{
    if (!ir->is_loop && ir->num_blocks == 1) {
        unsigned mem_ops = 0;
        for (uint16_t i = 0; i < ir->num_insns; ++i) {
            uint32_t w = ir->insns[i].word;
            if (!w || (ir->insns[i].flags & IR_INSN_DEAD)) continue;
            uint32_t op = psx_op(w);
            if ((op >= 0x20 && op <= 0x2B) || op == 0x32 || op == 0x3A) {
                if (++mem_ops >= 2) break;
            }
        }
        if (mem_ops < 2) {
            ir->num_bases = 0;
            return;
        }
    }

    typedef struct {
        bool     used;
        bool     is_store;
        bool     invariant;
        bool     first_before_branch;
        uint8_t  psx_base;
        uint8_t  align_req;
        uint8_t  span_blk;
        uint16_t count;
        int32_t  min_off;
        int32_t  max_end;
        uint16_t first_idx;
        uint16_t last_idx;
    } BaseCand;

    BaseCand best[2][32];
    BaseCand cur[2][32];
    memset(best, 0, sizeof best);
    memset(cur, 0, sizeof cur);

    typedef struct {
        bool     used;
        bool     is_store;
        bool     in_spad;
        uint32_t phys;
        uint16_t count;
    } ConstAddrCand;
    ConstAddrCand ccands[8];
    unsigned nccands = 0;
    memset(ccands, 0, sizeof ccands);

    bool seen_cond_branch = false;

    for (unsigned bi = 0; bi < ir->num_blocks; ++bi) {
        IrBlock *blk = &ir->blocks[bi];
        uint16_t end = blk->first_insn + blk->insn_count;

        for (unsigned k = 0; k < 2; ++k) {
            for (unsigned r = 1; r < 32; ++r) {
                if (cur[k][r].used && !cur[k][r].invariant) {
                    if (!best[k][r].used || cur[k][r].count > best[k][r].count)
                        best[k][r] = cur[k][r];
                    cur[k][r].used = false;
                }
            }
        }

        for (uint16_t i = blk->first_insn; i < end; ++i) {
            IrInsn *in = &ir->insns[i];
            uint32_t w = in->word;

            if (in->load_commit_reg) {
                unsigned cr = in->load_commit_reg;
                for (unsigned k = 0; k < 2; ++k) {
                    if (cur[k][cr].used && !cur[k][cr].invariant) {
                        if (!best[k][cr].used || cur[k][cr].count > best[k][cr].count)
                            best[k][cr] = cur[k][cr];
                        cur[k][cr].used = false;
                    }
                }
            }

            if (w == 0 || (in->flags & IR_INSN_DEAD)) continue;
            uint32_t op = psx_op(w);
            unsigned rs = psx_rs(w);
            int16_t simm = psx_simm(w);

            if (insn_is_branch_or_jump(w) && op != 0x02 && op != 0x03)
                seen_cond_branch = true;

            int sz = 0;
            bool sig = false;
            bool is_ld = is_mem_load_op(op, &sz, &sig);
            bool is_st = !is_ld && is_mem_store_op(op, &sz);

            if (is_ld || is_st) {
                if (in->flags & IR_INSN_RS_CONST) {
                    if (ir->is_loop && (!is_st || ir->isc_skip)) {
                        uint32_t addr = in->const_rs + (uint32_t)(int32_t)simm;
                        uint32_t phys = addr & 0x1FFFFFFFu;
                        bool ram_ok = (phys < 4u * PSX_RAM_SIZE) && ((phys & (uint32_t)(sz - 1)) == 0);
                        bool spad_ok = (phys >= 0x1F800000u && phys + (uint32_t)sz <= 0x1F800400u) &&
                                       ((phys & (uint32_t)(sz - 1)) == 0);
                        if (ram_ok || spad_ok) {
                            uint32_t canon = ram_ok ? (phys & (PSX_RAM_SIZE - 1u)) : phys;
                            bool key_st = spad_ok ? false : is_st;
                            unsigned found = nccands;
                            for (unsigned c = 0; c < nccands; ++c) {
                                if (ccands[c].phys == canon && ccands[c].in_spad == spad_ok &&
                                    ccands[c].is_store == key_st) {
                                    found = c;
                                    break;
                                }
                            }
                            if (found < nccands) {
                                ccands[found].count++;
                            } else if (nccands < 8) {
                                ccands[nccands++] = (ConstAddrCand){
                                    .used = true, .is_store = key_st, .in_spad = spad_ok,
                                    .phys = canon, .count = 1
                                };
                            }
                        }
                    }
                } else if (rs != 0 && (!is_st || ir->isc_skip)) {
                    bool is_inv = !(ir->regs_written & (1u << rs));
                    BaseCand *bc = &cur[is_st ? 1 : 0][rs];
                    int32_t off = (int32_t)simm;
                    int32_t end_off = off + sz;
                    if (!bc->used) {
                        bc->used = true;
                        bc->psx_base = (uint8_t)rs;
                        bc->is_store = is_st;
                        bc->invariant = is_inv;
                        bc->first_before_branch = !seen_cond_branch;
                        bc->align_req = (uint8_t)sz;
                        bc->span_blk = (uint8_t)bi;
                        bc->count = 1;
                        bc->min_off = off;
                        bc->max_end = end_off;
                        bc->first_idx = i;
                        bc->last_idx = i;
                    } else {
                        int32_t nmin = off < bc->min_off ? off : bc->min_off;
                        int32_t nmax = end_off > bc->max_end ? end_off : bc->max_end;
                        if (nmax - nmin <= 2048) {
                            bc->min_off = nmin;
                            bc->max_end = nmax;
                            if ((uint8_t)sz > bc->align_req) bc->align_req = (uint8_t)sz;
                            bc->count++;
                            bc->last_idx = i;
                        }
                    }
                }
            }

            unsigned dst = insn_dest_gpr(w);
            if (dst != 0) {
                for (unsigned k = 0; k < 2; ++k) {
                    if (cur[k][dst].used && !cur[k][dst].invariant) {
                        if (!best[k][dst].used || cur[k][dst].count > best[k][dst].count)
                            best[k][dst] = cur[k][dst];
                        cur[k][dst].used = false;
                    }
                }
            }
        }
    }

    for (unsigned k = 0; k < 2; ++k) {
        for (unsigned r = 1; r < 32; ++r) {
            if (cur[k][r].used) {
                if (!best[k][r].used || cur[k][r].count > best[k][r].count)
                    best[k][r] = cur[k][r];
            }
        }
    }

    for (unsigned kind = 0; kind < 2; ++kind) {
        for (unsigned r = 1; r < 32; ++r) {
            BaseCand *bc = &best[kind][r];
            if (!bc->used) continue;
            if (bc->align_req > 1) {
                int32_t mask = (int32_t)(bc->align_req - 1);
                bc->min_off &= ~mask;
                if (bc->max_end - bc->min_off > 2048)
                    bc->used = false;
            }
        }
    }

    ir->num_bases = 0;

    for (unsigned c = 0; c < nccands && ir->num_bases < JIT_MAX_BASE_SLOTS; ++c) {
        if (ccands[c].is_store && !ccands[c].in_spad && !jit_store_window_active)
            continue;
        JitBaseSlot *s = &ir->bases[ir->num_bases++];
        memset(s, 0, sizeof *s);
        s->active = 1;
        s->is_const_addr = 1;
        s->is_store = ccands[c].is_store ? 1 : 0;
        s->in_scratchpad = ccands[c].in_spad ? 1 : 0;
        s->hoisted_preheader = 1;
        s->const_phys = ccands[c].phys;
    }

    while (ir->num_bases < JIT_MAX_BASE_SLOTS) {
        int best_k = -1, best_r = -1;
        uint32_t best_score = 0;
        for (unsigned k = 0; k < 2; ++k) {
            for (unsigned r = 1; r < 32; ++r) {
                BaseCand *bc = &best[k][r];
                if (!bc->used) continue;
                bool can_spec = !jit_is_deopted(ir->entry_pc);
                uint16_t min_cnt = 2;
                if (!bc->is_store && jit_load_window_active && !ir->is_loop)
                    min_cnt = can_spec ? 3 : 5;
                if (bc->invariant) {
                    if (!ir->is_loop && bc->count < min_cnt) continue;
                } else {
                    uint16_t mod_min = (!bc->is_store && jit_load_window_active) ? (can_spec ? 3 : 5) : 2;
                    if (bc->count < mod_min) continue;
                }
                if (bc->is_store && !jit_store_window_active) continue;
                uint32_t mult = ir->is_loop ? (bc->invariant ? 12u : 6u) : (bc->invariant ? 2u : 1u);
                uint32_t score = (uint32_t)bc->count * mult + (bc->is_store ? 4u : 0u);
                if (score > best_score) {
                    best_score = score;
                    best_k = (int)k;
                    best_r = (int)r;
                }
            }
        }
        if (best_r < 0) break;
        BaseCand *bc = &best[best_k][best_r];
        bc->used = false;

        JitBaseSlot *s = &ir->bases[ir->num_bases++];
        memset(s, 0, sizeof *s);
        s->active = 1;
        s->psx_base = (uint8_t)best_r;
        s->is_store = bc->is_store ? 1 : 0;
        s->align_req = bc->align_req;
        s->min_off = bc->min_off;
        s->max_end = bc->max_end;
        s->span_blk = bc->span_blk;
        s->first_idx = bc->first_idx;
        s->last_idx = bc->last_idx;
        s->hoisted_preheader = (bc->invariant && (ir->is_loop || bc->first_before_branch)) ? 1 : 0;
        /* Enable speculative 1-instruction memory ops (zero per-access null check / cold stub!)
         * when this entry_pc has not deopted and validation point has no pending load or delay slot. */
        if (!jit_is_deopted(ir->entry_pc)) {
            if (s->hoisted_preheader) {
                s->speculative = 1;
            } else {
                const IrInsn *fin = &ir->insns[s->first_idx];
                if (fin->load_commit_reg == 0 && !(fin->flags & IR_INSN_DELAY_SLOT))
                    s->speculative = 1;
            }
        }
    }

    for (uint16_t i = 0; i < ir->num_insns; ++i) {
        IrInsn *in = &ir->insns[i];
        if (in->word == 0 || (in->flags & IR_INSN_DEAD)) continue;
        uint32_t op = psx_op(in->word);
        int sz = 0;
        bool sig = false;
        bool is_ld = is_mem_load_op(op, &sz, &sig);
        bool is_st = !is_ld && is_mem_store_op(op, &sz);
        if (!is_ld && !is_st) continue;

        int32_t off = (int32_t)psx_simm(in->word);
        if (in->flags & IR_INSN_RS_CONST) {
            uint32_t addr = in->const_rs + (uint32_t)off;
            uint32_t phys = addr & 0x1FFFFFFFu;
            bool ram_ok = (phys < 4u * PSX_RAM_SIZE);
            uint32_t canon = ram_ok ? (phys & (PSX_RAM_SIZE - 1u)) : phys;
            for (unsigned b = 0; b < ir->num_bases; ++b) {
                JitBaseSlot *s = &ir->bases[b];
                if (s->is_const_addr && s->const_phys == canon &&
                    (s->in_scratchpad || ((s->is_store != 0) == is_st))) {
                    in->base_slot = (uint8_t)b;
                    break;
                }
            }
        } else {
            unsigned rs = psx_rs(in->word);
            for (unsigned b = 0; b < ir->num_bases; ++b) {
                JitBaseSlot *s = &ir->bases[b];
                if (!s->is_const_addr && s->psx_base == rs &&
                    ((s->is_store != 0) == is_st) &&
                    off >= s->min_off && off + sz <= s->max_end &&
                    ((off - s->min_off) % sz) == 0) {
                    if (!s->hoisted_preheader &&
                        (in->blk_id != s->span_blk || i < s->first_idx || i > s->last_idx))
                        continue;
                    in->base_slot = (uint8_t)b;
                    break;
                }
            }
        }
    }

    for (unsigned bi = 0; bi < ir->num_blocks; ++bi) {
        IrBlock *blk = &ir->blocks[bi];
        uint16_t end = blk->first_insn + blk->insn_count;
        int tracked_base = -1;
        int32_t tracked_off = 0;
        int tracked_src = -1;

        for (uint16_t i = blk->first_insn; i < end; ++i) {
            IrInsn *in = &ir->insns[i];
            if (in->load_commit_reg && (int)in->load_commit_reg == tracked_src)
                tracked_base = -1;
            if (in->load_commit_reg && (int)in->load_commit_reg == tracked_base)
                tracked_base = -1;
            if (in->word == 0 || (in->flags & IR_INSN_DEAD)) continue;
            uint32_t op = psx_op(in->word);

            if (op == 0x2B && in->base_slot != 0xFF &&
                !ir->bases[in->base_slot].is_const_addr) {
                tracked_base = (int)ir->bases[in->base_slot].psx_base;
                tracked_off = (int32_t)psx_simm(in->word);
                tracked_src = (int)psx_rt(in->word);
                continue;
            }
            if (op == 0x23 && tracked_base >= 0 && in->base_slot != 0xFF &&
                !ir->bases[in->base_slot].is_const_addr &&
                (int)ir->bases[in->base_slot].psx_base == tracked_base &&
                (int32_t)psx_simm(in->word) == tracked_off && in->load_out_reg == 0) {
                in->fwd_src_reg = (int8_t)tracked_src;
                continue;
            }
            if ((op >= 0x28 && op <= 0x2E) || op == 0x3A || op == 0x10) {
                tracked_base = -1;
            } else {
                unsigned dst = insn_dest_gpr(in->word);
                if (dst != 0 && ((int)dst == tracked_src || (int)dst == tracked_base))
                    tracked_base = -1;
            }
        }
    }
}

/* Pass 4: Region / Loop Borrowed Register Allocation */
static void opt_allocate_registers(JitRegionIR *ir)
{
    /* Start with standard global pinned map */
    for (unsigned r = 0; r < 32; ++r)
        ir->psx_ee_map[r] = jit_pinned_ee[r];
    ir->num_borrows = 0;
    ir->borrowed_local_mask = 0;
    ir->borrowed_orig_mask = 0;

    /* Count dynamic accesses for each unpinned guest GPR */
    uint16_t acc[32] = {0};
    for (uint16_t i = 0; i < ir->num_insns; ++i) {
        const IrInsn *in = &ir->insns[i];
        if (in->word == 0 || (in->flags & IR_INSN_DEAD)) continue;
        uint32_t rm = insn_read_mask(in->word);
        unsigned dst = insn_dest_gpr(in->word);
        for (unsigned r = 1; r < 32; ++r) {
            if (rm & (1u << r)) acc[r]++;
            if (dst == r) acc[r]++;
        }
    }

    /* Collect unused globally-pinned EE registers in preference order:
     * Callee-saved ($s5,$s6,$gp,$fp,$s7,$s4) first, then $t0-$t7.
     * ALL 14 survive clean-room GTE ASM leaves (gte-*.S) and call_c_lite! */
    static const JitPinPair borrow_order[JIT_PINNED_COUNT] = {
        {31, EE_S5}, {28, EE_S6}, {18, EE_GP}, {17, EE_FP}, {16, EE_S7}, {29, EE_S4},
        {9, EE_T7},  {8, EE_T6},  {7, EE_T5},  {6, EE_T4},  {5, EE_T3},  {4, EE_T2},
        {3, EE_T1},  {2, EE_T0}
    };

    uint32_t used_psx = ir->regs_read | ir->regs_written;
    /* If BIOS HLE hook or MTC0 SR or TRAP exists, keep allocation conservative */
    bool allow_borrow = (!ir->bios_hook && !ir->has_mtc0_sr);

    JitPinPair free_pool[JIT_PINNED_COUNT];
    unsigned nfree = 0;
    if (allow_borrow) {
        for (unsigned i = 0; i < JIT_PINNED_COUNT; ++i) {
            if (!(used_psx & (1u << borrow_order[i].psx)))
                free_pool[nfree++] = borrow_order[i];
        }
    }
    unsigned next_free = 0;

    /* Priority 1: Assign EE registers to active JitBaseSlots! */
    /* Track non-pinned scratch registers usable for base slots if no GTE/C calls */
    bool region_leaf = (allow_borrow && !ir->has_gte_calls && !ir->has_c_calls);
    uint8_t extra_base_regs[1] = { EE_A3 };
    unsigned next_extra = 0;

    for (unsigned b = 0; b < ir->num_bases; ++b) {
        JitBaseSlot *s = &ir->bases[b];
        if (next_free < nfree && ir->num_borrows < JIT_MAX_BORROWED) {
            JitPinPair p = free_pool[next_free++];
            s->ee_reg = p.ee;
            ir->borrows[ir->num_borrows++] = (JitBorrow){
                .ee_reg = p.ee, .orig_psx = p.psx, .kind = 2, .local_psx = (uint8_t)b
            };
            ir->borrowed_orig_mask |= (1u << p.psx);
        } else if (region_leaf && next_extra < 1) {
            s->ee_reg = extra_base_regs[next_extra++];
        } else {
            /* No register available — deactivate this base slot cleanly */
            s->active = 0;
            for (uint16_t i = 0; i < ir->num_insns; ++i)
                if (ir->insns[i].base_slot == (uint8_t)b) {
                    ir->insns[i].base_slot = 0xFF;
                    ir->insns[i].fwd_src_reg = -1;
                }
        }
    }

    /* Priority 2: Assign remaining borrowed EE registers to hot unpinned guest GPRs!
     * Threshold: >= 1 access in a loop, or >= 3 accesses in a straight-line region. */
    uint16_t min_acc = ir->is_loop ? 1 : 3;
    while (next_free < nfree && ir->num_borrows < JIT_MAX_BORROWED) {
        int best_r = -1;
        uint16_t best_cnt = min_acc - 1;
        for (unsigned r = 1; r < 32; ++r) {
            if (ir->psx_ee_map[r] != 0) continue; /* already mapped */
            if (acc[r] > best_cnt) {
                best_cnt = acc[r];
                best_r = (int)r;
            }
        }
        if (best_r < 0) break;

        JitPinPair p = free_pool[next_free++];
        ir->psx_ee_map[best_r] = p.ee;
        ir->borrows[ir->num_borrows++] = (JitBorrow){
            .ee_reg = p.ee,
            .orig_psx = p.psx,
            .kind = 1,
            .local_psx = (uint8_t)best_r,
            .wbr = 0,
            .written = (ir->regs_written & (1u << best_r)) ? 1 : 0
        };
        ir->borrowed_local_mask |= (1u << best_r);
        ir->borrowed_orig_mask |= (1u << p.psx);
    }
}

void jit_optimize_region(JitRegionIR *ir)
{
    opt_forward_dataflow(ir);
    opt_liveness_and_dce(ir);
    opt_memory_bases_and_fwd(ir);
    opt_allocate_registers(ir);
}
