#include "ee-counter-wait.h"
#include "emotion.h"
#include "psx_dma.h"
#include "psx_timers.h"
#include "scheduler.h"
#include <string.h>

extern uint8_t jit_ram_code_words[PSX_RAM_SIZE / 4];

static int ram_word(uint32_t addr)
{
    uint32_t region = addr & 0xff800003u;
    return region == 0 || region == 0x80000000u || region == 0xa0000000u;
}

unsigned ee_pure_idle_batches;
uint64_t ee_pure_idle_cycles;
uint32_t ee_pure_idle_last_cost;

static int pure_ram_addr(uint32_t addr, uint32_t align_mask)
{
    if (addr & align_mask)
        return 0;
    uint32_t region = addr & 0xff800000u;
    return region == 0 || region == 0x80000000u || region == 0xa0000000u;
}

static int pure_scratchpad_addr(uint32_t addr, uint32_t size)
{
    if (addr & (size - 1u))
        return 0;
    uint32_t phys = addr & 0x1fffffffu;
    return phys >= 0x1f800000u && phys + size <= 0x1f800400u;
}

static int pure_code_pc(uint32_t pc)
{
    if (!ram_word(pc))
        return 0;
    uint32_t phys = pc & 0x1fffffffu;
    return phys != 0xa0u && phys != 0xb0u && phys != 0xc0u;
}

static int pure_idle_op_allowed(uint32_t insn, int *is_ctrl)
{
    uint32_t op = insn >> 26;
    *is_ctrl = 0;
    switch (op) {
    case 0x00: {
        uint32_t func = insn & 0x3fu;
        switch (func) {
        case 0x00: case 0x02: case 0x03: case 0x04: case 0x06: case 0x07:
        case 0x20: case 0x21: case 0x22: case 0x23:
        case 0x24: case 0x25: case 0x26: case 0x27:
        case 0x2a: case 0x2b:
            return 1;
        case 0x08: case 0x09:
            *is_ctrl = 1;
            return 1;
        default:
            return 0;
        }
    }
    case 0x01: {
        uint32_t rt = (insn >> 16) & 0x1fu;
        if (rt == 0x00 || rt == 0x01 || rt == 0x10 || rt == 0x11) {
            *is_ctrl = 1;
            return 1;
        }
        return 0;
    }
    case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07:
        *is_ctrl = 1;
        return 1;
    case 0x08: case 0x09: case 0x0a: case 0x0b:
    case 0x0c: case 0x0d: case 0x0e: case 0x0f:
    case 0x20: case 0x21: case 0x23: case 0x24: case 0x25:
    case 0x28: case 0x29: case 0x2b:
        return 1;
    default:
        return 0;
    }
}

int ee_pure_idle_candidate(uint32_t pc, const uint32_t *code, uint32_t count)
{
    if (!pure_code_pc(pc) || !code || count == 0 || count > 32u)
        return 0;
    for (uint32_t i = 0; i < count; ++i) {
        int is_ctrl = 0;
        if (!pure_idle_op_allowed(code[i], &is_ctrl))
            return 0;
        if (is_ctrl) {
            if (i + 1 < count) {
                int delay_ctrl = 0;
                if (!pure_idle_op_allowed(code[i + 1], &delay_ctrl) || delay_ctrl)
                    return 0;
            }
            return 1;
        }
    }
    return 1;
}

static int pure_idle_read(uint32_t addr, uint32_t size, int is_signed,
                          int is_const_base, uint64_t read_cycle,
                          uint32_t *out_val, uint32_t *out_cost,
                          uint64_t *effective_deadline, int *out_timer_idx)
{
    if (out_timer_idx)
        *out_timer_idx = -1;
    if (addr & (size - 1u))
        return 0;

    if (pure_ram_addr(addr, size - 1u)) {
        const uint8_t *p = psx_ram + (addr & (PSX_RAM_SIZE - 1u));
        if (size == 4u) {
            uint32_t v;
            memcpy(&v, p, sizeof v);
            *out_val = v;
        } else if (size == 2u) {
            uint16_t v;
            memcpy(&v, p, sizeof v);
            *out_val = is_signed ? (uint32_t)(int32_t)(int16_t)v : (uint32_t)v;
        } else {
            uint8_t v = *p;
            *out_val = is_signed ? (uint32_t)(int32_t)(int8_t)v : (uint32_t)v;
        }
        *out_cost = 2u;
        return 1;
    }

    if (pure_scratchpad_addr(addr, size)) {
        const uint8_t *p = scratchpad_buf + (addr & 0x3ffu);
        if (size == 4u) {
            uint32_t v;
            memcpy(&v, p, sizeof v);
            *out_val = v;
        } else if (size == 2u) {
            uint16_t v;
            memcpy(&v, p, sizeof v);
            *out_val = is_signed ? (uint32_t)(int32_t)(int16_t)v : (uint32_t)v;
        } else {
            uint8_t v = *p;
            *out_val = is_signed ? (uint32_t)(int32_t)(int8_t)v : (uint32_t)v;
        }
        *out_cost = 2u;
        return 1;
    }

    /* Side-effect-free passive hardware registers (LW/LH/LHU only). */
    if (size < 2u)
        return 0;
    const uint32_t phys = addr & 0x1fffffffu;
    const uint32_t io_cost = 3u;
    if (phys == 0x1f801070u || phys == 0x1f801074u || phys == 0x1f801814u) {
        uint32_t raw = (phys == 0x1f801070u) ? cpu.i_stat
                     : (phys == 0x1f801074u) ? cpu.i_mask
                                             : GPU_ReadStatus();
        if (size == 2u) {
            uint16_t h = (uint16_t)raw;
            *out_val = is_signed ? (uint32_t)(int32_t)(int16_t)h : (uint32_t)h;
        } else {
            *out_val = raw;
        }
        *out_cost = (size == 4u && is_const_base) ? 2u : io_cost;
        return 1;
    }
    if (phys == 0x1f801100u || phys == 0x1f801110u || phys == 0x1f801120u) {
        int t = (int)((phys - 0x1f801100u) >> 4);
        uint32_t cnt = 0;
        uint64_t next_change = UINT64_MAX;
        if (!Timer_PeekCounter(t, read_cycle, &cnt, &next_change) || next_change <= read_cycle)
            return 0;
        if (next_change < *effective_deadline)
            *effective_deadline = next_change;
        *out_val = (size == 2u && is_signed) ? (uint32_t)(int32_t)(int16_t)cnt : cnt;
        *out_cost = io_cost;
        if (out_timer_idx)
            *out_timer_idx = t;
        return 1;
    }
    return 0;
}

static int pure_idle_idempotent_store(uint32_t addr, uint32_t size, uint32_t val)
{
    if (addr & (size - 1u))
        return 0;
    if (pure_ram_addr(addr, size - 1u)) {
        uint32_t phys = addr & (PSX_RAM_SIZE - 1u);
        if (jit_ram_code_words[phys >> 2])
            return 0;
        const uint8_t *p = psx_ram + phys;
        if (size == 4u) {
            uint32_t cur;
            memcpy(&cur, p, sizeof cur);
            return cur == val;
        }
        if (size == 2u) {
            uint16_t cur;
            memcpy(&cur, p, sizeof cur);
            return cur == (uint16_t)val;
        }
        return *p == (uint8_t)val;
    }
    if (pure_scratchpad_addr(addr, size)) {
        const uint8_t *p = scratchpad_buf + (addr & 0x3ffu);
        if (size == 4u) {
            uint32_t cur;
            memcpy(&cur, p, sizeof cur);
            return cur == val;
        }
        if (size == 2u) {
            uint16_t cur;
            memcpy(&cur, p, sizeof cur);
            return cur == (uint16_t)val;
        }
        return *p == (uint8_t)val;
    }
    return 0;
}

/* Compact slice of only the timer-tainted instructions in one simulated loop pass.
 * Replaying this tiny slice across timer ticks is mathematically identical to
 * re-running pure_idle_simulate_once, without re-decoding RAM or calling
 * Raster_HBlankDeadline on every scanline. */
enum {
    TSLICE_TIMER_LOAD = 1,
    TSLICE_COMMIT_LD  = 2,
    TSLICE_SET_CONST  = 3,
    TSLICE_ALU_R      = 4,
    TSLICE_ALU_I      = 5,
    TSLICE_BRANCH     = 6,
    TSLICE_STORE_CHK  = 7,
    TSLICE_MAX_OPS    = 64
};

struct tslice_op {
    uint8_t kind;
    uint8_t op;       /* opcode or func */
    uint8_t rs;
    uint8_t rt;
    uint8_t dst;
    uint8_t flags;    /* bit0=rs_tainted, bit1=rt_tainted, bit2=taken_expected/signed16 */
    uint16_t imm;     /* raw imm16 or shamt */
    uint32_t const_a; /* pass-0 sv when !rs_tainted, or expected store val / const dst val */
    uint32_t const_b; /* pass-0 tv when !rt_tainted, or store mask */
};

struct pure_idle_slice {
    int timer_idx;           /* -1=none, 0..2=single timer, -2=incompatible */
    int timer_affects_ctrl;
    int slice_ok;
    uint32_t final_taint_mask;
    uint32_t op_count;
    struct tslice_op ops[TSLICE_MAX_OPS];
};

static inline void tslice_emit(struct pure_idle_slice *sl, struct tslice_op op)
{
    if (!sl || !sl->slice_ok)
        return;
    if (sl->op_count >= TSLICE_MAX_OPS) {
        sl->slice_ok = 0;
        return;
    }
    sl->ops[sl->op_count++] = op;
}

static int pure_idle_replay_slice(const struct pure_idle_slice *sl, uint32_t timer_val)
{
    uint32_t regs[33]; /* regs[32] = pending timer load slot */
    regs[0] = 0;
    for (uint32_t i = 0; i < sl->op_count; ++i) {
        const struct tslice_op *o = &sl->ops[i];
        switch (o->kind) {
        case TSLICE_TIMER_LOAD:
            regs[32] = (o->flags & 4u)
                     ? (uint32_t)(int32_t)(int16_t)timer_val
                     : (timer_val & 0xffffu);
            break;
        case TSLICE_COMMIT_LD:
            regs[o->dst] = regs[32];
            break;
        case TSLICE_SET_CONST:
            regs[o->dst] = o->const_a;
            break;
        case TSLICE_ALU_R: {
            uint32_t sv = (o->flags & 1u) ? regs[o->rs] : o->const_a;
            uint32_t tv = (o->flags & 2u) ? regs[o->rt] : o->const_b;
            uint32_t shamt = o->imm;
            uint32_t res = 0;
            switch (o->op) {
            case 0x00: res = tv << shamt; break;
            case 0x02: res = tv >> shamt; break;
            case 0x03: res = (uint32_t)((int32_t)tv >> shamt); break;
            case 0x04: res = tv << (sv & 31u); break;
            case 0x06: res = tv >> (sv & 31u); break;
            case 0x07: res = (uint32_t)((int32_t)tv >> (sv & 31u)); break;
            case 0x20:
                res = sv + tv;
                if (((sv ^ res) & (tv ^ res)) & 0x80000000u)
                    return 0;
                break;
            case 0x21: res = sv + tv; break;
            case 0x22:
                res = sv - tv;
                if (((sv ^ tv) & (sv ^ res)) & 0x80000000u)
                    return 0;
                break;
            case 0x23: res = sv - tv; break;
            case 0x24: res = sv & tv; break;
            case 0x25: res = sv | tv; break;
            case 0x26: res = sv ^ tv; break;
            case 0x27: res = ~(sv | tv); break;
            case 0x2a: res = ((int32_t)sv < (int32_t)tv) ? 1u : 0u; break;
            case 0x2b: res = (sv < tv) ? 1u : 0u; break;
            default: return 0;
            }
            if (o->dst != 0)
                regs[o->dst] = res;
            break;
        }
        case TSLICE_ALU_I: {
            uint32_t sv = (o->flags & 1u) ? regs[o->rs] : o->const_a;
            uint32_t imm = o->imm;
            int32_t simm = (int32_t)(int16_t)o->imm;
            uint32_t res = 0;
            switch (o->op) {
            case 0x08: {
                uint32_t uimm = (uint32_t)simm;
                res = sv + uimm;
                if (((sv ^ res) & (uimm ^ res)) & 0x80000000u)
                    return 0;
                break;
            }
            case 0x09: res = sv + (uint32_t)simm; break;
            case 0x0a: res = ((int32_t)sv < simm) ? 1u : 0u; break;
            case 0x0b: res = (sv < (uint32_t)simm) ? 1u : 0u; break;
            case 0x0c: res = sv & imm; break;
            case 0x0d: res = sv | imm; break;
            case 0x0e: res = sv ^ imm; break;
            default: return 0;
            }
            if (o->dst != 0)
                regs[o->dst] = res;
            break;
        }
        case TSLICE_BRANCH: {
            uint32_t sv = (o->flags & 1u) ? regs[o->rs] : o->const_a;
            uint32_t tv = (o->flags & 2u) ? regs[o->rt] : o->const_b;
            int taken = 0;
            switch (o->op) {
            case 0x01:
                taken = (o->rt == 0x00 || o->rt == 0x10) ? ((int32_t)sv < 0) : ((int32_t)sv >= 0);
                break;
            case 0x04: taken = (sv == tv); break;
            case 0x05: taken = (sv != tv); break;
            case 0x06: taken = ((int32_t)sv <= 0); break;
            case 0x07: taken = ((int32_t)sv > 0); break;
            default: return 0;
            }
            if (taken != (int)((o->flags >> 2) & 1u))
                return 0;
            break;
        }
        case TSLICE_STORE_CHK: {
            uint32_t tv = (o->flags & 2u) ? regs[o->rt] : o->const_a;
            if ((tv & o->const_b) != (o->const_a & o->const_b))
                return 0;
            break;
        }
        default:
            return 0;
        }
    }
    uint32_t m = sl->final_taint_mask & ~1u;
    while (m) {
        unsigned r = (unsigned)__builtin_ctz(m);
        m &= m - 1u;
        if (regs[r] != cpu.regs[r])
            return 0;
    }
    return 1;
}

static int pure_idle_simulate_once(uint32_t start_pc, uint64_t sim_base_cycle,
                                   uint64_t deadline, uint32_t *out_cost,
                                   uint64_t *out_effective_deadline,
                                   struct pure_idle_slice *sl)
{
    uint32_t regs[32];
    memcpy(regs, cpu.regs, sizeof regs);
    regs[0] = 0;

    if (sl) {
        sl->timer_idx = -1;
        sl->timer_affects_ctrl = 0;
        sl->slice_ok = 1;
        sl->final_taint_mask = 0;
        sl->op_count = 0;
    }

    uint32_t pc = start_pc;
    uint32_t next_pc = start_pc + 4u;
    int in_delay = 0;
    int delay_resets_const = 0;
    unsigned fallthrough_conts = 0;
    uint32_t const_mask = 1u; /* Matches JIT vregs: $0 known const at block entry */
    uint32_t taint_mask = 0u;
    unsigned ld_reg = 0;
    uint32_t ld_val = 0;
    int ld_tainted = 0;
    uint32_t cycle_cost = 0;
    uint64_t effective_deadline = deadline;

    enum { PURE_IDLE_MAX_STEPS = 72 };
    for (unsigned step = 0; step < PURE_IDLE_MAX_STEPS; ++step) {
        uint32_t insn;
        memcpy(&insn, psx_ram + (pc & (PSX_RAM_SIZE - 1u)), sizeof insn);

        const uint32_t op = insn >> 26;
        const uint32_t rs = (insn >> 21) & 0x1fu;
        const uint32_t rt = (insn >> 16) & 0x1fu;
        const uint32_t rd = (insn >> 11) & 0x1fu;
        const uint32_t shamt = (insn >> 6) & 0x1fu;
        const uint32_t func = insn & 0x3fu;
        const uint32_t imm = insn & 0xffffu;
        const int32_t simm = (int32_t)(int16_t)imm;

        const uint32_t sv = regs[rs];
        const uint32_t tv = regs[rt];
        const int rs_const = (int)((const_mask >> rs) & 1u);
        const int rt_const = (int)((const_mask >> rt) & 1u);
        const int rs_tainted = (int)((taint_mask >> rs) & 1u);
        const int rt_tainted = (int)((taint_mask >> rt) & 1u);

        unsigned wr_reg = 0;
        uint32_t wr_val = 0;
        int wr_const = 0;
        int wr_tainted = 0;
        unsigned next_ld_reg = 0;
        uint32_t next_ld_val = 0;
        int next_ld_tainted = 0;
        int is_ctrl = 0;
        int is_uncond_or_reg = 0;
        int taken = 0;
        uint32_t target = 0;
        uint32_t cost = 1u;

        switch (op) {
        case 0x00:
            switch (func) {
            case 0x00: wr_reg = rd; wr_val = tv << shamt; wr_const = rt_const; wr_tainted = rt_tainted; break;
            case 0x02: wr_reg = rd; wr_val = tv >> shamt; wr_const = rt_const; wr_tainted = rt_tainted; break;
            case 0x03: wr_reg = rd; wr_val = (uint32_t)((int32_t)tv >> shamt); wr_const = rt_const; wr_tainted = rt_tainted; break;
            case 0x04: wr_reg = rd; wr_val = tv << (sv & 31u); wr_const = rs_const & rt_const; wr_tainted = rs_tainted | rt_tainted; break;
            case 0x06: wr_reg = rd; wr_val = tv >> (sv & 31u); wr_const = rs_const & rt_const; wr_tainted = rs_tainted | rt_tainted; break;
            case 0x07: wr_reg = rd; wr_val = (uint32_t)((int32_t)tv >> (sv & 31u)); wr_const = rs_const & rt_const; wr_tainted = rs_tainted | rt_tainted; break;
            case 0x08:
                is_ctrl = 1; is_uncond_or_reg = 1; taken = 1; target = sv;
                if (rs_tainted && sl) { sl->timer_affects_ctrl = 1; sl->slice_ok = 0; }
                break;
            case 0x09:
                is_ctrl = 1; is_uncond_or_reg = 1; taken = 1; target = sv;
                wr_reg = rd; wr_val = pc + 8u; wr_const = 1;
                if (rs_tainted && sl) { sl->timer_affects_ctrl = 1; sl->slice_ok = 0; }
                break;
            case 0x20: {
                uint32_t res = sv + tv;
                if (((sv ^ res) & (tv ^ res)) & 0x80000000u)
                    return 0;
                wr_reg = rd; wr_val = res; wr_const = rs_const & rt_const; wr_tainted = rs_tainted | rt_tainted;
                break;
            }
            case 0x21: wr_reg = rd; wr_val = sv + tv; wr_const = rs_const & rt_const; wr_tainted = rs_tainted | rt_tainted; break;
            case 0x22: {
                uint32_t res = sv - tv;
                if (((sv ^ tv) & (sv ^ res)) & 0x80000000u)
                    return 0;
                wr_reg = rd; wr_val = res; wr_const = rs_const & rt_const; wr_tainted = rs_tainted | rt_tainted;
                break;
            }
            case 0x23: wr_reg = rd; wr_val = sv - tv; wr_const = rs_const & rt_const; wr_tainted = rs_tainted | rt_tainted; break;
            case 0x24: wr_reg = rd; wr_val = sv & tv; wr_const = rs_const & rt_const; wr_tainted = rs_tainted | rt_tainted; break;
            case 0x25: wr_reg = rd; wr_val = sv | tv; wr_const = rs_const & rt_const; wr_tainted = rs_tainted | rt_tainted; break;
            case 0x26: wr_reg = rd; wr_val = sv ^ tv; wr_const = rs_const & rt_const; wr_tainted = rs_tainted | rt_tainted; break;
            case 0x27: wr_reg = rd; wr_val = ~(sv | tv); wr_const = rs_const & rt_const; wr_tainted = rs_tainted | rt_tainted; break;
            case 0x2a: wr_reg = rd; wr_val = ((int32_t)sv < (int32_t)tv) ? 1u : 0u; wr_const = rs_const & rt_const; wr_tainted = rs_tainted | rt_tainted; break;
            case 0x2b: wr_reg = rd; wr_val = (sv < tv) ? 1u : 0u; wr_const = rs_const & rt_const; wr_tainted = rs_tainted | rt_tainted; break;
            default: return 0;
            }
            if (sl && wr_tainted && wr_reg != 0) {
                tslice_emit(sl, (struct tslice_op){
                    .kind = TSLICE_ALU_R, .op = (uint8_t)func,
                    .rs = (uint8_t)rs, .rt = (uint8_t)rt, .dst = (uint8_t)wr_reg,
                    .flags = (uint8_t)((rs_tainted ? 1u : 0u) | (rt_tainted ? 2u : 0u)),
                    .imm = (uint16_t)shamt, .const_a = sv, .const_b = tv
                });
            }
            break;
        case 0x01:
            is_ctrl = 1;
            target = pc + 4u + ((uint32_t)simm << 2);
            switch (rt) {
            case 0x00: taken = (int32_t)sv < 0; break;
            case 0x01: taken = (int32_t)sv >= 0; break;
            case 0x10: taken = (int32_t)sv < 0; wr_reg = 31u; wr_val = pc + 8u; wr_const = 1; break;
            case 0x11: taken = (int32_t)sv >= 0; wr_reg = 31u; wr_val = pc + 8u; wr_const = 1; break;
            default: return 0;
            }
            if (sl && rs_tainted) {
                sl->timer_affects_ctrl = 1;
                tslice_emit(sl, (struct tslice_op){
                    .kind = TSLICE_BRANCH, .op = 0x01,
                    .rs = (uint8_t)rs, .rt = (uint8_t)rt,
                    .flags = (uint8_t)(1u | (taken ? 4u : 0u)),
                    .const_a = sv
                });
            }
            break;
        case 0x02:
            is_ctrl = 1; is_uncond_or_reg = 1; taken = 1;
            target = ((pc + 4u) & 0xf0000000u) | ((insn & 0x03ffffffu) << 2);
            break;
        case 0x03:
            is_ctrl = 1; is_uncond_or_reg = 1; taken = 1;
            target = ((pc + 4u) & 0xf0000000u) | ((insn & 0x03ffffffu) << 2);
            wr_reg = 31u; wr_val = pc + 8u; wr_const = 1;
            break;
        case 0x04:
        case 0x05:
        case 0x06:
        case 0x07: {
            is_ctrl = 1;
            target = pc + 4u + ((uint32_t)simm << 2);
            int br_tainted = 0;
            if (op == 0x04) { taken = (sv == tv); br_tainted = rs_tainted | rt_tainted; }
            else if (op == 0x05) { taken = (sv != tv); br_tainted = rs_tainted | rt_tainted; }
            else if (op == 0x06) { taken = ((int32_t)sv <= 0); br_tainted = rs_tainted; }
            else { taken = ((int32_t)sv > 0); br_tainted = rs_tainted; }
            if (sl && br_tainted) {
                sl->timer_affects_ctrl = 1;
                tslice_emit(sl, (struct tslice_op){
                    .kind = TSLICE_BRANCH, .op = (uint8_t)op,
                    .rs = (uint8_t)rs, .rt = (uint8_t)rt,
                    .flags = (uint8_t)((rs_tainted ? 1u : 0u) | (rt_tainted ? 2u : 0u) | (taken ? 4u : 0u)),
                    .const_a = sv, .const_b = tv
                });
            }
            break;
        }
        case 0x08: {
            uint32_t uimm = (uint32_t)simm;
            uint32_t res = sv + uimm;
            if (((sv ^ res) & (uimm ^ res)) & 0x80000000u)
                return 0;
            wr_reg = rt; wr_val = res; wr_const = rs_const; wr_tainted = rs_tainted;
            goto emit_alu_i;
        }
        case 0x09: wr_reg = rt; wr_val = sv + (uint32_t)simm; wr_const = rs_const; wr_tainted = rs_tainted; goto emit_alu_i;
        case 0x0a: wr_reg = rt; wr_val = ((int32_t)sv < simm) ? 1u : 0u; wr_const = rs_const; wr_tainted = rs_tainted; goto emit_alu_i;
        case 0x0b: wr_reg = rt; wr_val = (sv < (uint32_t)simm) ? 1u : 0u; wr_const = rs_const; wr_tainted = rs_tainted; goto emit_alu_i;
        case 0x0c: wr_reg = rt; wr_val = sv & imm; wr_const = rs_const; wr_tainted = rs_tainted; goto emit_alu_i;
        case 0x0d: wr_reg = rt; wr_val = sv | imm; wr_const = rs_const; wr_tainted = rs_tainted; goto emit_alu_i;
        case 0x0e: wr_reg = rt; wr_val = sv ^ imm; wr_const = rs_const; wr_tainted = rs_tainted;
        emit_alu_i:
            if (sl && wr_tainted && wr_reg != 0) {
                tslice_emit(sl, (struct tslice_op){
                    .kind = TSLICE_ALU_I, .op = (uint8_t)op,
                    .rs = (uint8_t)rs, .dst = (uint8_t)wr_reg,
                    .flags = 1u, .imm = (uint16_t)imm, .const_a = sv
                });
            }
            break;
        case 0x0f: wr_reg = rt; wr_val = imm << 16; wr_const = 1; break;
        case 0x20:
        case 0x21:
        case 0x23:
        case 0x24:
        case 0x25: {
            if (rs_tainted && sl) {
                sl->timer_affects_ctrl = 1;
                sl->slice_ok = 0;
            }
            uint32_t addr = sv + (uint32_t)simm;
            uint32_t size = (op == 0x23u) ? 4u : ((op == 0x21u || op == 0x25u) ? 2u : 1u);
            int is_signed = (op == 0x20u || op == 0x21u);
            uint32_t v = 0;
            int t_idx = -1;
            if (!pure_idle_read(addr, size, is_signed, rs_const,
                                sim_base_cycle + cycle_cost, &v, &cost,
                                &effective_deadline, &t_idx))
                return 0;
            next_ld_reg = rt;
            next_ld_val = v;
            if (t_idx >= 0) {
                next_ld_tainted = 1;
                if (ld_tainted && sl)
                    sl->slice_ok = 0;
                if (sl) {
                    if (sl->timer_idx == -1)
                        sl->timer_idx = t_idx;
                    else if (sl->timer_idx != t_idx)
                        sl->timer_idx = -2;
                    tslice_emit(sl, (struct tslice_op){
                        .kind = TSLICE_TIMER_LOAD,
                        .flags = (uint8_t)((size == 2u && is_signed) ? 4u : 0u)
                    });
                }
            }
            break;
        }
        case 0x28:
        case 0x29:
        case 0x2b: {
            if (rs_tainted && sl) {
                sl->timer_affects_ctrl = 1;
                sl->slice_ok = 0;
            }
            uint32_t addr = sv + (uint32_t)simm;
            uint32_t size = (op == 0x2bu) ? 4u : ((op == 0x29u) ? 2u : 1u);
            if (!pure_idle_idempotent_store(addr, size, tv))
                return 0;
            if (rt_tainted && sl) {
                sl->timer_affects_ctrl = 1;
                uint32_t smask = (size == 4u) ? 0xffffffffu : (size == 2u ? 0xffffu : 0xffu);
                tslice_emit(sl, (struct tslice_op){
                    .kind = TSLICE_STORE_CHK, .rt = (uint8_t)rt,
                    .flags = 2u, .const_a = tv, .const_b = smask
                });
            }
            break;
        }
        default:
            return 0;
        }

        if (is_ctrl && in_delay)
            return 0;
        if (is_ctrl && taken && !pure_code_pc(target))
            return 0;

        if (ld_reg != 0 && ld_reg != wr_reg && ld_reg != next_ld_reg) {
            regs[ld_reg] = ld_val;
            const_mask &= ~(1u << ld_reg);
            if (ld_tainted) {
                taint_mask |= (1u << ld_reg);
                if (sl)
                    tslice_emit(sl, (struct tslice_op){ .kind = TSLICE_COMMIT_LD, .dst = (uint8_t)ld_reg });
            } else if ((taint_mask >> ld_reg) & 1u) {
                taint_mask &= ~(1u << ld_reg);
                if (sl)
                    tslice_emit(sl, (struct tslice_op){ .kind = TSLICE_SET_CONST, .dst = (uint8_t)ld_reg, .const_a = ld_val });
            }
        }
        if (wr_reg != 0) {
            regs[wr_reg] = wr_val;
            if (wr_const)
                const_mask |= (1u << wr_reg);
            else
                const_mask &= ~(1u << wr_reg);
            if (wr_tainted) {
                taint_mask |= (1u << wr_reg);
            } else if ((taint_mask >> wr_reg) & 1u) {
                taint_mask &= ~(1u << wr_reg);
                if (sl)
                    tslice_emit(sl, (struct tslice_op){ .kind = TSLICE_SET_CONST, .dst = (uint8_t)wr_reg, .const_a = wr_val });
            }
        }
        if (next_ld_reg != 0)
            const_mask &= ~(1u << next_ld_reg);
        ld_reg = next_ld_reg;
        ld_val = next_ld_val;
        ld_tainted = next_ld_tainted;
        cycle_cost += cost;

        int was_delay = in_delay;
        uint32_t adv_pc = next_pc;
        if (is_ctrl) {
            in_delay = 1;
            delay_resets_const = (is_uncond_or_reg || taken || fallthrough_conts >= 4u);
            if (!delay_resets_const)
                ++fallthrough_conts;
            next_pc = taken ? target : (pc + 8u);
        } else {
            in_delay = 0;
            if (was_delay && delay_resets_const) {
                const_mask = 1u;
                fallthrough_conts = 0;
            }
            next_pc = adv_pc + 4u;
        }
        pc = adv_pc;
        if (!pure_code_pc(pc))
            return 0;

        if (!in_delay && pc == start_pc) {
            if (ld_reg != 0 || cycle_cost == 0)
                return 0;
            if (memcmp(regs, cpu.regs, sizeof regs) != 0)
                return 0;
            if (sl)
                sl->final_taint_mask = taint_mask;
            *out_cost = cycle_cost;
            *out_effective_deadline = effective_deadline;
            return 1;
        }
    }
    return 0;
}

int ee_batch_pure_idle_cycle(uint64_t deadline, uint64_t *chain_cap)
{
    if (deadline > sched_cached_earliest)
        deadline = sched_cached_earliest;
    if (deadline <= global_cycles || cpu.irq_pending_fast || cpu.irq_pending ||
        cpu.block_aborted || cpu.load_delay_reg || cpu.load_commit_reg ||
        partial_block_cycles || (cpu.cop0[PSX_COP0_SR] & (1u << 16)) ||
        cpu.cop0[7] || DMA_IsPending())
        return 0;

    const uint32_t start_pc = cpu.pc;
    if (!pure_code_pc(start_pc))
        return 0;

    uint32_t cycle_cost = 0;
    uint64_t effective_deadline = deadline;
    struct pure_idle_slice sl;
    if (!pure_idle_simulate_once(start_pc, global_cycles, deadline, &cycle_cost, &effective_deadline, &sl))
        return 0;

    /* Multi-tick timer horizon extension using the compacted timer-tainted slice. */
    if (effective_deadline < deadline && sl.timer_idx >= 0) {
        uint32_t base_val = 0, max_ticks = 0;
        if (sl.slice_ok &&
            Timer_PeekHorizon(sl.timer_idx, global_cycles, deadline, &base_val, &max_ticks)) {
            uint32_t good_ticks = 0;
            if (!sl.timer_affects_ctrl && (sl.final_taint_mask & ~1u) == 0u) {
                good_ticks = max_ticks;
            } else {
                uint32_t lim = max_ticks > 512u ? 512u : max_ticks;
                for (uint32_t d = 1u; d <= lim; ++d) {
                    if (!pure_idle_replay_slice(&sl, base_val + d))
                        break;
                    good_ticks = d;
                }
            }
            if (good_ticks > 0u) {
                uint64_t end_edge = Timer_TickDeadline(sl.timer_idx, global_cycles, good_ticks + 1u);
                effective_deadline = (end_edge < deadline) ? end_edge : deadline;
            }
        } else {
            for (unsigned ext = 0; ext < 16u && effective_deadline < deadline; ++ext) {
                uint32_t next_cost = 0;
                uint64_t next_edge = deadline;
                if (!pure_idle_simulate_once(start_pc, effective_deadline, deadline, &next_cost, &next_edge, NULL))
                    break;
                if (next_cost != cycle_cost || next_edge <= effective_deadline)
                    break;
                effective_deadline = next_edge;
            }
        }
    }

    if (chain_cap && effective_deadline < deadline) {
        uint64_t next_cap = effective_deadline + cycle_cost;
        if (next_cap < *chain_cap)
            *chain_cap = next_cap;
    }
    if (effective_deadline <= global_cycles)
        return 0;
    uint64_t rem = effective_deadline - global_cycles;
    uint64_t iterations = (rem - 1u) / cycle_cost;
    if (iterations < 1u)
        return 0;
    uint64_t advance = iterations * cycle_cost;
    global_cycles += advance;
    ++ee_pure_idle_batches;
    ee_pure_idle_cycles += advance;
    ee_pure_idle_last_cost = cycle_cost;
    return 1;
}
