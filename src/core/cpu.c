/* R3000A CPU state, exception dispatch, and arithmetic trap helpers */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "emotion.h"
#include "runner-hooks.h"

#ifndef PLATFORM_PS2_SPR_CPU
R3000CPU cpu __attribute__((aligned(64)));
#endif

jmp_buf psx_block_jmp;
volatile int psx_block_exception = 0;
volatile uint32_t psx_abort_pc = 0;

static void enter_exception(uint32_t cause_code, uint32_t extra_cause_bits)
{
    cpu.cop0[PSX_COP0_EPC] = cpu.pc;

    uint32_t cause = (cpu.cop0[PSX_COP0_CAUSE] & 0x0000FF00u) |
                     ((cause_code & 0x1Fu) << 2) |
                     extra_cause_bits;
    cpu.cop0[PSX_COP0_CAUSE] = cause;

    /* Push IEc/KUc mode stack: [5:0] <<= 2, entering kernel mode with IEc=0. */
    uint32_t sr = cpu.cop0[PSX_COP0_SR];
    sr = (sr & ~0x3Fu) | ((sr << 2) & 0x3Fu);
    cpu.cop0[PSX_COP0_SR] = sr;
    cpu.irq_pending_fast = 0;

    cpu.pc = (sr & 0x00400000u) ? 0xBFC00180u : 0x80000080u;
    if (psx_block_exception) {
        cpu.block_aborted = 1;
        psx_abort_pc = cpu.pc;
    }
}

void PSX_Exception(uint32_t cause_code)
{
    runner_on_exception(cause_code);
    /* An arithmetic overflow suppresses its own write, but an older pending
     * load still retires before the exception handler observes the register. */
    if (cause_code == 12u && cpu.load_commit_reg) {
        cpu.regs[cpu.load_commit_reg] = cpu.load_commit_val;
        cpu.load_commit_reg = 0;
    }
    enter_exception(cause_code, cause_code == 0u ? (1u << 10) : 0u);
}

void Helper_Syscall_Exception(uint32_t pc)
{
    cpu.pc = pc;
    PSX_Exception(0x08u);
}

void Helper_Break_Exception(uint32_t pc)
{
    cpu.pc = pc;
    PSX_Exception(0x09u);
}

void Helper_CU_Exception(uint32_t pc, uint32_t cop_num)
{
    cpu.pc = pc;
    enter_exception(0x0Bu, (cop_num & 3u) << 28);
}

void Helper_ADD(uint32_t rs_val, uint32_t rt_val, uint32_t rd, uint32_t pc)
{
    uint32_t sum = rs_val + rt_val;
    if (~(rs_val ^ rt_val) & (sum ^ rs_val) & 0x80000000u) {
        cpu.pc = pc;
        PSX_Exception(0x0Cu);
        return;
    }
    if (rd)
        cpu.regs[rd] = sum;
}

void Helper_SUB(uint32_t rs_val, uint32_t rt_val, uint32_t rd, uint32_t pc)
{
    uint32_t diff = rs_val - rt_val;
    if ((rs_val ^ rt_val) & (diff ^ rs_val) & 0x80000000u) {
        cpu.pc = pc;
        PSX_Exception(0x0Cu);
        return;
    }
    if (rd)
        cpu.regs[rd] = diff;
}

void Helper_ADDI(uint32_t rs_val, uint32_t imm_sext, uint32_t rt, uint32_t pc)
{
    uint32_t sum = rs_val + imm_sext;
    if (~(rs_val ^ imm_sext) & (sum ^ rs_val) & 0x80000000u) {
        cpu.pc = pc;
        PSX_Exception(0x0Cu);
        return;
    }
    if (rt)
        cpu.regs[rt] = sum;
}

void Helper_Overflow_Exception(void *unused)
{
    (void)unused;
    cpu.pc = cpu.current_pc;
    PSX_Exception(0x0Cu);
}

void Init_CPU(void)
{
    memset(cpu.regs, 0, sizeof cpu.regs);
    memset(cpu.cop0, 0, sizeof cpu.cop0);
    cpu.pc = 0;
    cpu.hi = 0;
    cpu.lo = 0;
    cpu.i_stat = 0;
    cpu.i_mask = 0;
}
