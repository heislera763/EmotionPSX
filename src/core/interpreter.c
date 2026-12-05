/* R3000A reference interpreter with exact load-delay and branch-delay pipelines */
#include <stdint.h>
#include "emotion.h"
#include "interpreter.h"
#include "scheduler.h"

extern int binary_loaded;
extern uint32_t r3000a_cycle_cost(uint32_t opcode);
extern int BIOS_HLE_A(void);
extern int BIOS_HLE_B(void);
extern int BIOS_HLE_C(void);

static uint32_t branch_target;
static int      branch_state; /* 0 = none, 1 = delay slot next, 2 = take branch */

static inline void schedule_branch(uint32_t target)
{
    branch_target = target;
    branch_state = 1;
}

void interpreter_reset_state(void)
{
    branch_target = 0;
    branch_state = 0;
}

static inline int opcode_is_load(uint32_t insn)
{
    uint32_t op = insn >> 26;
    uint32_t rs = (insn >> 21) & 31u;
    return (op >= 0x20u && op <= 0x26u) ||
           (op == 0x10u && rs == 0u) ||
           (op == 0x12u && (rs == 0u || rs == 2u));
}

static inline int opcode_writes_gpr(uint32_t insn, uint32_t reg)
{
    if (!reg)
        return 0;
    uint32_t op = insn >> 26;
    if (op == 0x00u) {
        uint32_t fn = insn & 0x3Fu;
        if ((fn >= 0x18u && fn <= 0x1Bu) || fn == 0x08u ||
            fn == 0x11u || fn == 0x13u || fn == 0x0Cu || fn == 0x0Du)
            return 0;
        return ((insn >> 11) & 31u) == reg;
    }
    if ((op >= 0x08u && op <= 0x0Fu) || (op >= 0x20u && op <= 0x26u))
        return ((insn >> 16) & 31u) == reg;
    if (op == 0x03u)
        return reg == 31u;
    if (op == 0x10u && ((insn >> 21) & 31u) == 0x00u)
        return ((insn >> 16) & 31u) == reg;
    if (op == 0x12u) {
        uint32_t rs = (insn >> 21) & 31u;
        if (rs == 0x00u || rs == 0x02u)
            return ((insn >> 16) & 31u) == reg;
    }
    return 0;
}

static inline void queue_load(uint32_t reg, uint32_t val)
{
    cpu.load_delay_reg = reg;
    cpu.load_delay_val = val;
}

static inline int fault_addr(uint32_t addr, uint32_t code)
{
    cpu.cop0[PSX_COP0_BADVADDR] = addr;
    cpu.pc = cpu.current_pc;
    PSX_Exception(code);
    branch_state = 0;
    return 0;
}

static int run_interpreter_impl(uint64_t deadline, int stop_on_isc_clear)
{
    while (global_cycles < deadline || branch_state != 0) {
        if (__builtin_expect(!binary_loaded &&
                (cpu.pc == 0x80030000u ||
                 (cpu.pc >= 0x001A45A0u && cpu.pc <= 0x001A4620u)), 0))
            return 0;

        if (__builtin_expect(cpu.pc & 3u, 0)) {
            cpu.cop0[PSX_COP0_BADVADDR] = cpu.pc;
            PSX_Exception(4u);
            branch_state = 0;
            return 0;
        }
        if (__builtin_expect(psx_fetch_bus_error(cpu.pc), 0)) {
            PSX_Exception(6u);
            branch_state = 0;
            return 0;
        }

        uint32_t phys_pc = cpu.pc & 0x1FFFFFFFu;
        if (__builtin_expect(phys_pc == 0xA0u || phys_pc == 0xB0u || phys_pc == 0xC0u, 0) &&
            !cpu.load_delay_reg && !cpu.load_commit_reg) {
            int handled = (phys_pc == 0xA0u) ? BIOS_HLE_A()
                        : (phys_pc == 0xB0u) ? BIOS_HLE_B()
                                             : BIOS_HLE_C();
            if (handled) {
                cpu.pc = cpu.regs[31];
                global_cycles += 10u;
                continue;
            }
        }

        cpu.current_pc = cpu.pc;
        uint32_t insn = ReadWord(cpu.pc);
        cpu.pc += 4u;

        /* Advance load-delay pipeline before executing current instruction. */
        if (cpu.load_commit_reg) {
            if (cpu.load_delay_reg != cpu.load_commit_reg) {
                cpu.regs[cpu.load_commit_reg] = cpu.load_commit_val;
                cpu.regs[0] = 0u;
            }
            cpu.load_commit_reg = 0u;
        }
        if (cpu.load_delay_reg) {
            cpu.load_commit_reg = cpu.load_delay_reg;
            cpu.load_commit_val = cpu.load_delay_val;
            cpu.load_delay_reg = 0u;
        }

        uint32_t op    = insn >> 26;
        uint32_t rs    = (insn >> 21) & 31u;
        uint32_t rt    = (insn >> 16) & 31u;
        uint32_t rd    = (insn >> 11) & 31u;
        uint32_t shamt = (insn >> 6) & 31u;
        uint32_t fn    = insn & 63u;
        uint16_t imm   = (uint16_t)(insn & 0xFFFFu);
        int32_t  simm  = (int32_t)(int16_t)imm;
        uint32_t jtgt  = (cpu.pc & 0xF0000000u) | ((insn & 0x03FFFFFFu) << 2);

        switch (op) {
        case 0x00u: /* SPECIAL */
            switch (fn) {
            case 0x00u: if (rd) cpu.regs[rd] = cpu.regs[rt] << shamt; break;
            case 0x02u: if (rd) cpu.regs[rd] = cpu.regs[rt] >> shamt; break;
            case 0x03u: if (rd) cpu.regs[rd] = (uint32_t)((int32_t)cpu.regs[rt] >> shamt); break;
            case 0x04u: if (rd) cpu.regs[rd] = cpu.regs[rt] << (cpu.regs[rs] & 31u); break;
            case 0x06u: if (rd) cpu.regs[rd] = cpu.regs[rt] >> (cpu.regs[rs] & 31u); break;
            case 0x07u: if (rd) cpu.regs[rd] = (uint32_t)((int32_t)cpu.regs[rt] >> (cpu.regs[rs] & 31u)); break;
            case 0x08u: schedule_branch(cpu.regs[rs]); break;
            case 0x09u: {
                uint32_t ret = cpu.pc + 4u;
                schedule_branch(cpu.regs[rs]);
                if (rd) cpu.regs[rd] = ret;
                break;
            }
            case 0x0Cu: Helper_Syscall_Exception(cpu.current_pc); branch_state = 0; return 0;
            case 0x0Du: Helper_Break_Exception(cpu.current_pc); branch_state = 0; return 0;
            case 0x10u: if (rd) cpu.regs[rd] = cpu.hi; break;
            case 0x11u: cpu.hi = cpu.regs[rs]; break;
            case 0x12u: if (rd) cpu.regs[rd] = cpu.lo; break;
            case 0x13u: cpu.lo = cpu.regs[rs]; break;
            case 0x18u: {
                int64_t p = (int64_t)(int32_t)cpu.regs[rs] * (int64_t)(int32_t)cpu.regs[rt];
                cpu.hi = (uint32_t)((uint64_t)p >> 32);
                cpu.lo = (uint32_t)p;
                break;
            }
            case 0x19u: {
                uint64_t p = (uint64_t)cpu.regs[rs] * (uint64_t)cpu.regs[rt];
                cpu.hi = (uint32_t)(p >> 32);
                cpu.lo = (uint32_t)p;
                break;
            }
            case 0x1Au: Helper_DIV((int32_t)cpu.regs[rs], (int32_t)cpu.regs[rt], &cpu.lo, &cpu.hi); break;
            case 0x1Bu: Helper_DIVU(cpu.regs[rs], cpu.regs[rt], &cpu.lo, &cpu.hi); break;
            case 0x20u: Helper_ADD(cpu.regs[rs], cpu.regs[rt], rd, cpu.current_pc); break;
            case 0x21u: if (rd) cpu.regs[rd] = cpu.regs[rs] + cpu.regs[rt]; break;
            case 0x22u: Helper_SUB(cpu.regs[rs], cpu.regs[rt], rd, cpu.current_pc); break;
            case 0x23u: if (rd) cpu.regs[rd] = cpu.regs[rs] - cpu.regs[rt]; break;
            case 0x24u: if (rd) cpu.regs[rd] = cpu.regs[rs] & cpu.regs[rt]; break;
            case 0x25u: if (rd) cpu.regs[rd] = cpu.regs[rs] | cpu.regs[rt]; break;
            case 0x26u: if (rd) cpu.regs[rd] = cpu.regs[rs] ^ cpu.regs[rt]; break;
            case 0x27u: if (rd) cpu.regs[rd] = ~(cpu.regs[rs] | cpu.regs[rt]); break;
            case 0x2Au: if (rd) cpu.regs[rd] = (int32_t)cpu.regs[rs] < (int32_t)cpu.regs[rt]; break;
            case 0x2Bu: if (rd) cpu.regs[rd] = cpu.regs[rs] < cpu.regs[rt]; break;
            default: Helper_Break_Exception(cpu.current_pc); branch_state = 0; return 0;
            }
            break;

        case 0x01u: { /* REGIMM */
            int cond = (rt & 1u) ? ((int32_t)cpu.regs[rs] >= 0) : ((int32_t)cpu.regs[rs] < 0);
            uint32_t ret = cpu.pc + 4u;
            if (cond)
                schedule_branch(cpu.pc + (uint32_t)(simm << 2));
            if (rt == 0x10u || rt == 0x11u)
                cpu.regs[31] = ret;
            break;
        }
        case 0x02u: schedule_branch(jtgt); break;
        case 0x03u: {
            uint32_t ret = cpu.pc + 4u;
            schedule_branch(jtgt);
            cpu.regs[31] = ret;
            break;
        }
        case 0x04u: if (cpu.regs[rs] == cpu.regs[rt]) schedule_branch(cpu.pc + (uint32_t)(simm << 2)); break;
        case 0x05u: if (cpu.regs[rs] != cpu.regs[rt]) schedule_branch(cpu.pc + (uint32_t)(simm << 2)); break;
        case 0x06u: if ((int32_t)cpu.regs[rs] <= 0)   schedule_branch(cpu.pc + (uint32_t)(simm << 2)); break;
        case 0x07u: if ((int32_t)cpu.regs[rs] >  0)   schedule_branch(cpu.pc + (uint32_t)(simm << 2)); break;
        case 0x08u: Helper_ADDI(cpu.regs[rs], (uint32_t)simm, rt, cpu.current_pc); break;
        case 0x09u: if (rt) cpu.regs[rt] = cpu.regs[rs] + (uint32_t)simm; break;
        case 0x0Au: if (rt) cpu.regs[rt] = (int32_t)cpu.regs[rs] < simm; break;
        case 0x0Bu: if (rt) cpu.regs[rt] = cpu.regs[rs] < (uint32_t)simm; break;
        case 0x0Cu: if (rt) cpu.regs[rt] = cpu.regs[rs] & imm; break;
        case 0x0Du: if (rt) cpu.regs[rt] = cpu.regs[rs] | imm; break;
        case 0x0Eu: if (rt) cpu.regs[rt] = cpu.regs[rs] ^ imm; break;
        case 0x0Fu: if (rt) cpu.regs[rt] = (uint32_t)imm << 16; break;

        case 0x10u: /* COP0 */
            if (rs == 0x00u) {
                if (rt) queue_load(rt, cpu.cop0[rd]);
            } else if (rs == 0x04u) {
                cpu.cop0[rd] = cpu.regs[rt];
                if (rd == PSX_COP0_SR)
                    cpu.irq_pending_fast = cpu.irq_pending & (cpu.regs[rt] & 1u);
            } else if (rs == 0x10u) {
                uint32_t sr = cpu.cop0[PSX_COP0_SR];
                uint32_t mode = sr & 0x3Fu;
                sr = (sr & ~0x3Fu) | ((mode >> 2) & 0x0Fu) | (mode & 0x30u);
                cpu.cop0[PSX_COP0_SR] = sr;
                cpu.irq_pending_fast = cpu.irq_pending & (sr & 1u);
            }
            break;

        case 0x11u: Helper_CU_Exception(cpu.current_pc, 1u); branch_state = 0; return 0;
        case 0x12u: /* COP2 / GTE */
            if (rs == 0x00u || rs == 0x02u) {
                if (rt) queue_load(rt, rs == 0u ? GTE_ReadData(&cpu, (int)rd) : GTE_ReadCtrl(&cpu, (int)rd));
            } else if (rs == 0x04u) {
                GTE_WriteData(&cpu, (int)rd, cpu.regs[rt]);
            } else if (rs == 0x06u) {
                GTE_WriteCtrl(&cpu, (int)rd, cpu.regs[rt]);
            } else {
                GTE_Execute(insn, &cpu);
            }
            break;
        case 0x13u: Helper_CU_Exception(cpu.current_pc, 3u); branch_state = 0; return 0;

        case 0x20u: queue_load(rt, (uint32_t)(int32_t)(int8_t)ReadByte(cpu.regs[rs] + (uint32_t)simm)); break;
        case 0x21u: {
            uint32_t addr = cpu.regs[rs] + (uint32_t)simm;
            if (__builtin_expect(addr & 1u, 0)) return fault_addr(addr, 4u);
            queue_load(rt, (uint32_t)(int32_t)(int16_t)ReadHalf(addr));
            break;
        }
        case 0x22u: {
            uint32_t cur = (cpu.load_commit_reg == rt && rt) ? cpu.load_commit_val : cpu.regs[rt];
            queue_load(rt, Helper_LWL(cpu.regs[rs] + (uint32_t)simm, cur));
            break;
        }
        case 0x23u: {
            uint32_t addr = cpu.regs[rs] + (uint32_t)simm;
            if (__builtin_expect(addr & 3u, 0)) return fault_addr(addr, 4u);
            queue_load(rt, ReadWord(addr));
            break;
        }
        case 0x24u: queue_load(rt, ReadByte(cpu.regs[rs] + (uint32_t)simm)); break;
        case 0x25u: {
            uint32_t addr = cpu.regs[rs] + (uint32_t)simm;
            if (__builtin_expect(addr & 1u, 0)) return fault_addr(addr, 4u);
            queue_load(rt, ReadHalf(addr));
            break;
        }
        case 0x26u: {
            uint32_t cur = (cpu.load_commit_reg == rt && rt) ? cpu.load_commit_val : cpu.regs[rt];
            queue_load(rt, Helper_LWR(cpu.regs[rs] + (uint32_t)simm, cur));
            break;
        }
        case 0x28u: WriteByte(cpu.regs[rs] + (uint32_t)simm, cpu.regs[rt]); break;
        case 0x29u: {
            uint32_t addr = cpu.regs[rs] + (uint32_t)simm;
            if (__builtin_expect(addr & 1u, 0)) return fault_addr(addr, 5u);
            WriteHalf(addr, (uint16_t)cpu.regs[rt]);
            break;
        }
        case 0x2Au: Helper_SWL(cpu.regs[rs] + (uint32_t)simm, cpu.regs[rt]); break;
        case 0x2Bu: {
            uint32_t addr = cpu.regs[rs] + (uint32_t)simm;
            if (__builtin_expect(addr & 3u, 0)) return fault_addr(addr, 5u);
            WriteWord(addr, cpu.regs[rt]);
            break;
        }
        case 0x2Eu: Helper_SWR(cpu.regs[rs] + (uint32_t)simm, cpu.regs[rt]); break;

        case 0x30u: Helper_CU_Exception(cpu.current_pc, 0u); branch_state = 0; return 0;
        case 0x31u: Helper_CU_Exception(cpu.current_pc, 1u); branch_state = 0; return 0;
        case 0x32u: {
            uint32_t addr = cpu.regs[rs] + (uint32_t)simm;
            if (__builtin_expect(addr & 3u, 0)) return fault_addr(addr, 4u);
            GTE_WriteData(&cpu, (int)rt, ReadWord(addr));
            break;
        }
        case 0x33u: Helper_CU_Exception(cpu.current_pc, 3u); branch_state = 0; return 0;
        case 0x38u: Helper_CU_Exception(cpu.current_pc, 0u); branch_state = 0; return 0;
        case 0x39u: Helper_CU_Exception(cpu.current_pc, 1u); branch_state = 0; return 0;
        case 0x3Au: {
            uint32_t addr = cpu.regs[rs] + (uint32_t)simm;
            if (__builtin_expect(addr & 3u, 0)) return fault_addr(addr, 5u);
            WriteWord(addr, GTE_ReadData(&cpu, (int)rt));
            break;
        }
        case 0x3Bu: Helper_CU_Exception(cpu.current_pc, 3u); branch_state = 0; return 0;

        default:
            Helper_Break_Exception(cpu.current_pc);
            branch_state = 0;
            return 0;
        }

        if (cpu.load_commit_reg && !opcode_is_load(insn) &&
            opcode_writes_gpr(insn, cpu.load_commit_reg))
            cpu.load_commit_reg = 0u;

        if (branch_state == 2) {
            cpu.pc = branch_target;
            branch_state = 0;
        } else if (branch_state == 1) {
            branch_state = 2;
        }

        global_cycles += r3000a_cycle_cost(insn);

        if (__builtin_expect(cpu.block_aborted, 0)) {
            cpu.pc = psx_abort_pc;
            cpu.block_aborted = 0u;
            branch_state = 0;
            return 0;
        }
        if (stop_on_isc_clear && !(cpu.cop0[PSX_COP0_SR] & (1u << 16)) && branch_state == 0)
            return 0;
        if (global_cycles >= sched_cached_earliest && branch_state == 0)
            return 0;
    }
    return 0;
}

int run_interpreter_chain(uint64_t deadline)
{
    return run_interpreter_impl(deadline, 0);
}

int run_interpreter_isc(uint64_t deadline)
{
    return run_interpreter_impl(deadline, 1);
}
