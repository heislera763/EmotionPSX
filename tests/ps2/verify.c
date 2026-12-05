#include <debug.h>
#include <kernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <timer.h>
#include <unistd.h>
#include "config.h"
#include "jit.h"
#include "fastmem.h"
#include "interpreter.h"
#include "jit-publish.h"
#include "psx_dma.h"
#include "psx_sio.h"
#include "screen-report.h"
#include "store-window.h"

enum { PAGE_BYTES = 4096, SPAD_BYTES = 1024, REPEATS = 16 };

struct snapshot {
    uint32_t pc, gpr[32], lo, hi, cop0[32], data[32], control[32];
};

struct fixture {
    char magic[8];
    uint32_t instructions, pages, ram_crc, spad_crc;
    struct snapshot start, end;
    uint8_t spad[SPAD_BYTES];
};

struct page {
    uint32_t offset;
    uint8_t bytes[PAGE_BYTES];
};

extern const unsigned char replay_fixture[], replay_fixture_end[];
extern uint64_t global_cycles;
int run_jit_chain(uint64_t deadline);
void sync_hardware_and_interrupts(void);
uint32_t replay_stop_pc;
int psx_boot_mode;
const char *psx_exe_filename;

void Setup_PSX_TLB(void)
{
    /* The replay installs its mappings after putting the fixture in RAM. */
}

static uint32_t checksum(const void *data, unsigned size)
{
    const unsigned char *p = data;
    uint32_t crc = ~0u;
    while (size--) {
        crc ^= *p++;
        for (unsigned i = 0; i < 8; ++i)
            crc = (crc >> 1) ^ (0xedb88320u & -(crc & 1));
    }
    return ~crc;
}

static uint32_t gte_data_value(unsigned reg, uint32_t value)
{
    // Redux's backing register may retain stale upper bits from a halfword
    // update. Compare the bits the guest sees, and initialize the JIT's
    // sign-extended register representation from those same bits.
    switch (reg) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11:
        return (uint32_t)(int32_t)(int16_t)value;
    case 7: case 16: case 17: case 18: case 19:
        return value & 0xffff;
    default:
        return value;
    }
}

static void restore(const struct fixture *fixture)
{
    const struct snapshot *start = &fixture->start;
    const struct page *pages = (const void *)(fixture + 1);
    memset(&cpu, 0, sizeof cpu);
    cpu.pc = start->pc;
    cpu.lo = start->lo;
    cpu.hi = start->hi;
    memcpy(cpu.regs, start->gpr, sizeof cpu.regs);
    memcpy(cpu.cop0, start->cop0, sizeof cpu.cop0);
    for (unsigned i = 0; i < 32; ++i)
        cpu.cp2_data[i] = gte_data_value(i, start->data[i]);
    memcpy(cpu.cp2_ctrl, start->control, sizeof cpu.cp2_ctrl);
    memset(psx_ram, 0, GUEST_RAM_BYTES);
    for (unsigned i = 0; i < fixture->pages; ++i)
        memcpy(psx_ram + pages[i].offset, pages[i].bytes, PAGE_BYTES);
    memcpy(scratchpad_buf, fixture->spad, SPAD_BYTES);
    global_cycles = 0;
}

static unsigned compare(const struct fixture *fixture)
{
    const struct snapshot *end = &fixture->end;
    unsigned mismatch = cpu.pc != end->pc ? 1 : 0;
    if (memcmp(cpu.regs, end->gpr, sizeof cpu.regs)) mismatch |= 2;
    if (cpu.lo != end->lo || cpu.hi != end->hi) mismatch |= 4;
    if (memcmp(cpu.cop0, end->cop0, sizeof cpu.cop0)) mismatch |= 8;
    for (unsigned i = 0; i < 32; ++i)
        if (gte_data_value(i, cpu.cp2_data[i]) != gte_data_value(i, end->data[i])) mismatch |= 16;
    if (memcmp(cpu.cp2_ctrl, end->control, sizeof cpu.cp2_ctrl)) mismatch |= 32;
    if (checksum(psx_ram, GUEST_RAM_BYTES) != fixture->ram_crc) mismatch |= 64;
    if (checksum(scratchpad_buf, SPAD_BYTES) != fixture->spad_crc) mismatch |= 128;
    return mismatch;
}

static unsigned last_block;

static unsigned run_window(const struct fixture *fixture, int budget)
{
    unsigned count = 0;
    while (cpu.pc != replay_stop_pc && count < fixture->instructions) {
        const uint32_t pc = cpu.pc;
        last_block = pc;
        if ((pc & 0x1fffffff) >= 4 * GUEST_RAM_BYTES || pc & 3) break;
        uint32_t *native = dynarec_ensure_block(pc, NULL);
        if (!native) break;
        jit_sync_code();
        cpu.initial_cycles_left = budget;
        cpu.cycles_left = budget;
        psx_block_exception = 1;
        int32_t remaining = jit_call_block(native, &cpu, psx_ram, psx_bios, budget);
        psx_block_exception = 0;
        if (remaining < budget) global_cycles += (uint32_t)(budget - remaining);
        ++count;
        if (cpu.block_aborted) break;
    }
    return count;
}

struct measurement {
    unsigned mismatch, dispatches, cold, warm;
};

static struct measurement measure(const struct fixture *fixture, int budget)
{
    struct measurement m = {0};
    for (unsigned pass = 0; pass <= REPEATS; ++pass) {
        restore(fixture);
        unsigned start = cpu_ticks();
        m.dispatches = run_window(fixture, budget);
        unsigned ticks = cpu_ticks() - start;
        if (pass == 0) m.cold = ticks;
        else m.warm += ticks;
        m.mismatch = compare(fixture);
        if (m.mismatch) {
            printf("Replay mismatch %02X PC %08lX block %08X EPC %08lX BadVAddr %08lX\n",
                   m.mismatch, (unsigned long)cpu.pc, last_block,
                   (unsigned long)cpu.cop0[PSX_COP0_EPC], (unsigned long)cpu.cop0[PSX_COP0_BADVADDR]);
            break;
        }
    }
    return m;
}

static int reset_dynarec(void)
{
    Free_PageTable();
    free(code_buffer);
    free(block_node_pool);
    jit_reset_pending_links();
    Init_Dynarec();
    return code_buffer && block_node_pool;
}

/* A discarded load from JOY_DATA still consumes the received byte. */
static unsigned check_zero_register_reads(int compiled)
{
    const uint32_t joy = 0x1f801040;
    unsigned passed = 0;
    for (unsigned i = 0; i < 7; ++i) {
        const uint32_t pc = 0x80079400 + 16 * i;
        uint32_t program[] = {MK_I(0x20 + i, 4, 0, 0), 0x03e00008, 0};
        memcpy(psx_ram + (pc & 0x1fffff), program, sizeof program);
        memset(&cpu, 0, sizeof cpu);
        interpreter_reset_state();
        cpu.pc = pc;
        cpu.regs[4] = joy;
        cpu.regs[31] = pc + 0x200;
        SIO_Write(joy + 10, 0, 2);
        SIO_Write(joy, 0, 1);
        if (!(SIO_Read(joy + 4) & 2)) return 0;
        if (compiled) {
            uint32_t *block = dynarec_ensure_block(pc, NULL);
            if (!block) return 0;
            jit_sync_code();
            jit_call_block(block, &cpu, psx_ram, psx_bios, 1);
        } else {
            run_interpreter_chain(global_cycles + 1);
        }
        if (!(SIO_Read(joy + 4) & 2) && !cpu.regs[0] && !cpu.load_delay_reg)
            passed |= 1u << i;
    }
    return passed;
}

/* Match the real IOP overflow receipt. The handler's first instruction
 * copies the loaded register before any subsequent guest instruction. */
static unsigned check_load_overflow_retirement(int compiled)
{
    const uint32_t data = 0x80077f00, end = 0x80077f80;
    const uint32_t value = 33, handler[] = {MK_R(0, 6, 0, 11, 0, 0x21), MK_J(2, end >> 2), 0};
    uint32_t vector_backup[3];
    memcpy(vector_backup, psx_ram + 0x80, sizeof vector_backup);
    jit_invalidate_ram_range(0x80, sizeof handler);
    memcpy(psx_ram + 0x80, handler, sizeof handler);
    memcpy(psx_ram + (data & 0x1fffff), &value, sizeof value);
    unsigned mask = 0;
    for (unsigned i = 0; i < 24; ++i) {
        unsigned group = i / 6, op = i % 3;
        unsigned dst = i % 6 >= 3 ? 6 : 7, lhs = group >= 2 ? 6 : 5;
        uint32_t pc = 0x80077000 + 64 * i;
        uint32_t target = pc + (group & 1 ? 32 : 4);
        uint32_t load = MK_I(0x23, 4, 6, 0);
        uint32_t arithmetic = op == 1 ? MK_I(8, lhs, dst, 1) :
                              MK_R(0, lhs, 10, dst, 0, op == 2 ? 0x22 : 0x20);
        uint32_t consumer[] = {arithmetic, MK_J(2, end >> 2), 0};
        uint32_t producer[] = {MK_R(0, 9, 0, 0, 0, 8), load};

        jit_invalidate_ram_range(pc & 0x1fffff, 64);
        memcpy(psx_ram + (pc & 0x1fffff), group & 1 ? producer : &load,
               group & 1 ? sizeof producer : sizeof load);
        memcpy(psx_ram + (target & 0x1fffff), consumer, sizeof consumer);
        memset(&cpu, 0, sizeof cpu);
        Sched_Init();
        interpreter_reset_state();
        cpu.pc = pc;
        cpu.regs[4] = data;
        cpu.regs[5] = 0x7fffffff;
        cpu.regs[6] = group >= 2 ? 0x7fffffff : 17;
        cpu.regs[9] = target;
        cpu.regs[10] = op == 2 ? -1 : 1;
        replay_stop_pc = end;
        for (unsigned n = 0; cpu.pc != end && n < 10; ++n) {
            if (compiled) run_jit_chain(global_cycles + 1);
            else run_interpreter_chain(global_cycles + 1);
        }
        replay_stop_pc = 0;
        if (cpu.pc == end && cpu.regs[11] == value && cpu.regs[6] == value &&
            cpu.cop0[PSX_COP0_EPC] == target && (cpu.cop0[PSX_COP0_CAUSE] & 0x8000007c) == 0x30)
            mask |= 1u << i;
    }
    jit_invalidate_ram_range(0x80, sizeof handler);
    memcpy(psx_ram + 0x80, vector_backup, sizeof vector_backup);
    return mask;
}

/* The EE C caller may keep 64-bit values in s0..s7 and fp across a
 * translated block. Keep each witness live in its specified host register. */
static unsigned check_ee_saved_registers(int syscall_exit)
{
    const uint32_t pc = syscall_exit ? 0x80079820 : 0x80079800;
    uint32_t routine[] = {syscall_exit ? 0x0000000c : 0x03e00008, 0};
    memcpy(psx_ram + (pc & 0x1fffff), routine, sizeof routine);
    memset(&cpu, 0, sizeof cpu);
    cpu.regs[31] = pc + 0x100;
    uint32_t *block = dynarec_ensure_block(pc, NULL);
    if (!block) return 0;
    jit_sync_code();

    const uint64_t seed = UINT64_C(0x1234567880000010);
    register uint64_t v0 __asm__("$16") = seed + 0;
    register uint64_t v1 __asm__("$17") = seed + 1;
    register uint64_t v2 __asm__("$18") = seed + 2;
    register uint64_t v3 __asm__("$19") = seed + 3;
    register uint64_t v4 __asm__("$20") = seed + 4;
    register uint64_t v5 __asm__("$21") = seed + 5;
    register uint64_t v6 __asm__("$22") = seed + 6;
    register uint64_t v7 __asm__("$23") = seed + 7;
    register uint64_t v8 __asm__("$30") = seed + 8;
#define EE_WITNESSES "+r"(v0), "+r"(v1), "+r"(v2), "+r"(v3), "+r"(v4), \
                     "+r"(v5), "+r"(v6), "+r"(v7), "+r"(v8)
    __asm__ volatile("" : EE_WITNESSES);
    jit_call_block(block, &cpu, psx_ram, psx_bios, 1);
    __asm__ volatile("" : EE_WITNESSES);
#undef EE_WITNESSES
    if (cpu.pc != (syscall_exit ? 0x80000080u : pc + 0x100)) return 0;
    if (syscall_exit && (cpu.cop0[PSX_COP0_EPC] != pc ||
                         ((cpu.cop0[PSX_COP0_CAUSE] >> 2) & 31u) != 8))
        return 0;
    return (v0 == seed) | ((v1 == seed + 1) << 1) | ((v2 == seed + 2) << 2) |
           ((v3 == seed + 3) << 3) | ((v4 == seed + 4) << 4) | ((v5 == seed + 5) << 5) |
           ((v6 == seed + 6) << 6) | ((v7 == seed + 7) << 7) | ((v8 == seed + 8) << 8);
}

/* Cross the production capacity threshold with a pending native link.
 * Compile its old target after the new routine occupies the same EE buffer. */
static int check_native_buffer_reuse(void)
{
    const uint32_t old_pc = 0x80050000, new_pc = 0x80051000;
    const uint32_t old_target = 0x80052000, end = 0x80053000;
    const uint32_t jump[] = {MK_J(2, old_target >> 2), 0};
    const uint32_t routine[] = {0x24021234, 0x03e00008, 0};
    const uint32_t target[] = {0x24025678, 0x03e00008, 0};
    memcpy(psx_ram + 0x50000, jump, sizeof jump);
    memcpy(psx_ram + 0x51000, routine, sizeof routine);
    memcpy(psx_ram + 0x52000, target, sizeof target);
    uint32_t *old_native = dynarec_ensure_block(old_pc, NULL);
    if (!old_native) return 0;
    jit_sync_code();
    code_ptr = code_buffer + CODE_BUFFER_SIZE / sizeof *code_buffer - 1;
    unsigned start = cpu_ticks();
    uint32_t *native = dynarec_ensure_block(new_pc, NULL);
    if (!native) return 0;
    jit_sync_code();
    unsigned ticks = cpu_ticks() - start;
    if (native != old_native || lookup_block(old_pc) ||
        !dynarec_ensure_block(old_target, NULL)) return 0;
    jit_sync_code();
    memset(&cpu, 0, sizeof cpu);
    cpu.pc = new_pc;
    cpu.regs[31] = end;
    jit_call_block(native, &cpu, psx_ram, psx_bios, 0);
    printf("EE translation cache rollover: %u ticks, PC %08X, v0 %X\n",
           ticks, (unsigned)cpu.pc, (unsigned)cpu.regs[2]);
    if (cpu.pc != end || cpu.regs[2] != 0x1234) return 0;
    char report[32];
    snprintf(report, sizeof report, "EE2RESET %X", ticks);
    draw_report(report);
    puts(report);
    usleep(1000000);
    return 1;
}

/* Both the overwritten destination and unrelated pre-fault writes are
 * observable to the guest exception handler. Exercise the signed and
 * modulo forms with the same operands and straight-line successors. */
/* Exercise narrowing and destination overlap on the compiled EE path. */
static int check_signed_boundaries(void)
{
    static const int32_t inputs[][2] = {
        {INT32_MAX, 1}, {INT32_MIN, -1}, {INT32_MAX - 1, 1}, {INT32_MIN + 1, -1},
        {INT32_MIN, 1}, {INT32_MAX, -1}, {0, INT32_MIN}, {-1, INT32_MIN},
        {INT32_MAX, INT32_MIN}, {-17, 33}, {INT32_MIN + 32767, -32768}, {INT32_MAX - 32767, 32767}
    };
    static const unsigned destinations[] = {7, 28, 5, 0};
    const uint32_t pc = 0x80074000, end = pc + 0x200;
    for (unsigned op = 0; op < 3; ++op) {
        for (unsigned j = 0; j < sizeof destinations / sizeof *destinations; ++j) {
            unsigned dest = destinations[j];
            for (unsigned i = 0; i < sizeof inputs / sizeof *inputs; ++i) {
                int32_t a = inputs[i][0], b = inputs[i][1];
                if (op == 2 && (b < INT16_MIN || b > INT16_MAX)) continue;
                int64_t result = op == 1 ? (int64_t)a - b : (int64_t)a + b;
                int overflow = result < INT32_MIN || result > INT32_MAX;
                uint32_t code[] = {
                    op == 2 ? MK_I(8, 28, dest, (uint16_t)b) : MK_R(0, 28, 5, dest, 0, op == 1 ? 0x22 : 0x20),
                    MK_R(0, 31, 0, 0, 0, 8), 0
                };
                jit_invalidate_ram_range(pc & 0x1fffff, sizeof code);
                memcpy(psx_ram + (pc & 0x1fffff), code, sizeof code);
                uint32_t *native = dynarec_ensure_block(pc, NULL);
                if (!native) return 0;
                jit_sync_code();
                memset(&cpu, 0, sizeof cpu);
                cpu.pc = pc;
                cpu.regs[28] = (uint32_t)a;
                cpu.regs[5] = (uint32_t)b;
                cpu.regs[7] = 42;
                cpu.regs[31] = end;
                uint32_t expected[32];
                memcpy(expected, cpu.regs, sizeof expected);
                if (!overflow && dest) expected[dest] = (uint32_t)result;
                psx_block_exception = 1;
                jit_call_block(native, &cpu, psx_ram, psx_bios, 64);
                psx_block_exception = 0;
                if (memcmp(expected, cpu.regs, sizeof expected) ||
                    (overflow ? (!cpu.block_aborted || cpu.cop0[PSX_COP0_EPC] != pc ||
                                 ((cpu.cop0[PSX_COP0_CAUSE] >> 2) & 31u) != 12) :
                                (cpu.block_aborted || cpu.pc != end))) {
                    printf("EE signed width mismatch op=%u dest=%u input=%u\n", op, dest, i);
                    return 0;
                }
            }
        }
    }
    return 1;
}

static unsigned check_overflow_liveness(void)
{
    const uint32_t operations[] = {
        MK_R(0, 4, 5, 6, 0, 0x20), MK_R(0, 4, 5, 6, 0, 0x22), MK_I(8, 4, 6, 1),
        MK_R(0, 4, 5, 6, 0, 0x21), MK_R(0, 4, 5, 6, 0, 0x23), MK_I(9, 4, 6, 1)
    };
    unsigned mask = 0;
    for (unsigned i = 0; i < sizeof operations / sizeof operations[0]; i++) {
        uint32_t pc = 0x80058000 + 64 * i, end = 0x80059000;
        uint32_t code[] = {
            MK_I(9, 8, 7, 1), operations[i], MK_I(9, 0, 6, 99),
            MK_I(9, 0, 7, 88), 0x03e00008, 0
        };
        memcpy(psx_ram + (pc & 0x1fffff), code, sizeof code);
        uint32_t *native = dynarec_ensure_block(pc, NULL);
        if (!native) break;
        jit_sync_code();
        memset(&cpu, 0, sizeof cpu);
        cpu.pc = pc;
        cpu.regs[4] = i % 3 == 1 ? 0x80000000u : 0x7fffffffu;
        cpu.regs[5] = 1;
        cpu.regs[6] = 42;
        cpu.regs[8] = 16;
        cpu.regs[31] = end;
        psx_block_exception = 1;
        jit_call_block(native, &cpu, psx_ram, psx_bios, 1024);
        psx_block_exception = 0;
        if (i < 3) {
            if (cpu.block_aborted && cpu.cop0[PSX_COP0_EPC] == pc + 4 &&
                ((cpu.cop0[PSX_COP0_CAUSE] >> 2) & 31) == 12 &&
                cpu.regs[6] == 42 && cpu.regs[7] == 17)
                mask |= 1u << i;
        } else if (!cpu.block_aborted && cpu.pc == end &&
                   cpu.regs[6] == 99 && cpu.regs[7] == 88) {
            mask |= 1u << i;
        }
    }
    return mask;
}

/* A disabled GTE faults only when reached. The same compiled routine runs
 * with CU2 both clear and set, and with an earlier misaligned store. */
static unsigned check_otc_dma(void)
{
    const unsigned base = 0x1f8010e0, dpcr = 0x1f8010f0;
    uint32_t *ram = (uint32_t *)psx_ram;
    const unsigned last = PSX_RAM_SIZE / 4 - 1;
    const uint32_t saved[] = {ram[0], ram[1], ram[last], cpu.cop0[PSX_COP0_SR],
                              DMA_Read(dpcr), DMA_Read(base), DMA_Read(base + 4)};
    DMA_Write(dpcr, saved[4] | (1u << 27));
    cpu.cop0[PSX_COP0_SR] |= 0x10000;
    ram[0] = ram[1] = 0x11111111;
    ram[last] = 0x22222222;
    DMA_Write(base, 4);
    DMA_Write(base + 4, 3);
    DMA_Write(base + 8, 0x11000002);
    unsigned mask = 0;
    if (!ram[1] && ram[0] == 0xfffffc) mask |= 1;
    if (ram[last] == 0x22222222) mask |= 2;
    if (DMA_Read(base) == 4 && DMA_Read(base + 8) == 2) mask |= 4;
    DMA_Write(base, 0x200004);
    DMA_Write(base + 4, 3);
    DMA_Write(base + 8, 0x11000002);
    if (ram[1] == 0x200000 && ram[0] == 0x1ffffc && ram[last] == 0xffffff) mask |= 8;
    ram[0] = saved[0];
    ram[1] = saved[1];
    ram[last] = saved[2];
    cpu.cop0[PSX_COP0_SR] = saved[3];
    DMA_Write(dpcr, saved[4]);
    DMA_Write(base, saved[5]);
    DMA_Write(base + 4, saved[6]);
    return mask;
}

static unsigned check_cop2_exception_order(void)
{
    const uint32_t pc = 0x8005a000, data = 0x8005b000, end = pc + 64;
    const uint32_t code[] = {
        MK_I(9, 4, 7, 1), MK_I(0x2b, 5, 7, 0),
        MK_R(0x12, 4, 7, 6, 0, 0), /* MTC2 r7, data register 6 */
        MK_I(9, 0, 7, 88), 0x03e00008, 0
    };
    memcpy(psx_ram + (pc & 0x1fffff), code, sizeof code);
    uint32_t *word = (uint32_t *)(psx_ram + (data & 0x1fffff));
    uint32_t *native = dynarec_ensure_block(pc, NULL);
    if (!native) return 0;
    jit_sync_code();
    unsigned mask = 0;
    for (unsigned i = 0; i < 4; i++) {
        unsigned misaligned = i >> 1, enabled = i & 1;
        memset(&cpu, 0, sizeof cpu);
        *word = 0;
        cpu.pc = pc;
        cpu.cop0[PSX_COP0_SR] = enabled << 30;
        cpu.regs[4] = 16;
        cpu.regs[5] = data + misaligned;
        cpu.regs[31] = end;
        psx_block_exception = 1;
        jit_call_block(native, &cpu, psx_ram, psx_bios, 1024);
        psx_block_exception = 0;
        unsigned cause = cpu.cop0[PSX_COP0_CAUSE];
        if (misaligned) {
            if (cpu.block_aborted && ((cause >> 2) & 31) == 5 &&
                cpu.cop0[PSX_COP0_EPC] == pc + 4 && cpu.regs[7] == 17 &&
                *word == 0 && cpu.cp2_data[6] == 0) mask |= 1u << i;
        } else if (enabled) {
            if (!cpu.block_aborted && cpu.pc == end && cpu.regs[7] == 88 &&
                *word == 17 && cpu.cp2_data[6] == 17) mask |= 1u << i;
        } else if (cpu.block_aborted && ((cause >> 2) & 31) == 11 &&
                   ((cause >> 28) & 3) == 2 && cpu.cop0[PSX_COP0_EPC] == pc + 8 &&
                   cpu.regs[7] == 17 && *word == 17 && cpu.cp2_data[6] == 0) {
            mask |= 1u << i;
        }
    }
    /* The first transfer succeeds. MTC0 then clears CU2 and the second
     * transfer must fault even though the first check passed in this block. */
    const uint32_t switching_pc = pc + 128;
    uint32_t switching[] = {
        MK_R(0x12, 4, 4, 6, 0, 0), MK_R(0x10, 4, 0, 12, 0, 0),
        MK_R(0x12, 4, 5, 6, 0, 0), 0x03e00008, 0
    };
    memcpy(psx_ram + (switching_pc & 0x1fffff), switching, sizeof switching);
    native = dynarec_ensure_block(switching_pc, NULL);
    if (!native) return mask;
    jit_sync_code();
    memset(&cpu, 0, sizeof cpu);
    cpu.pc = switching_pc;
    cpu.cop0[PSX_COP0_SR] = 1u << 30;
    cpu.regs[4] = 16;
    cpu.regs[5] = 99;
    cpu.regs[31] = end;
    psx_block_exception = 1;
    jit_call_block(native, &cpu, psx_ram, psx_bios, 1024);
    psx_block_exception = 0;
    if (cpu.block_aborted && cpu.cop0[PSX_COP0_EPC] == switching_pc + 8 &&
        (cpu.cop0[PSX_COP0_CAUSE] & 0x3000007c) == 0x2000002c &&
        cpu.cp2_data[6] == 16) mask |= 16;
    return mask;
}

/* A JAL compiled for one virtual PC cannot supply another alias's link
 * register or jump segment. A physical RAM write must retire every alias. */
static unsigned check_virtual_pc_aliases(void)
{
    const uint32_t segments[] = {0x80000000u, 0xa0000000u, 0};
    const uint32_t offset = 0x5a000;
    unsigned mask = 0;
    for (unsigned rom = 0; rom < 2; ++rom) {
        uint32_t phys = (rom ? 0x1fc00000u : 0) + offset;
        unsigned char *bytes = (rom ? psx_bios : psx_ram) + offset;
        uint32_t saved[2], code[] = {MK_J(3, ((phys + 0x100) >> 2) & 0x3ffffff),
                                    MK_I(9, 0, 2, 1)};
        memcpy(saved, bytes, sizeof saved);
        memcpy(bytes, code, sizeof code);
        for (unsigned pass = 0; pass < (rom ? 1u : 2u); ++pass) {
            if (pass) WriteWord(0xa0000000u | (phys + 4), MK_I(9, 0, 2, 2));
            for (unsigned i = 0; i < 3; ++i) {
                uint32_t pc = segments[i] | phys;
                uint32_t *native = dynarec_ensure_block(pc, NULL);
                if (!native) continue;
                jit_sync_code();
                memset(&cpu, 0, sizeof cpu);
                cpu.pc = pc;
                jit_call_block(native, &cpu, psx_ram, psx_bios, 0);
                if (cpu.pc == ((pc & 0xf0000000u) | ((phys + 0x100) & 0x0fffffffu)) &&
                    cpu.regs[31] == pc + 8 && cpu.regs[2] == pass + 1)
                    mask |= 1u << (rom * 6 + pass * 3 + i);
            }
        }
        memcpy(bytes, saved, sizeof saved);
    }
    return mask;
}

/* All four physical windows expose the same instruction bytes. Execute
 * through each one, rewrite the delay slot through the last, and repeat. */
static unsigned check_ram_fetch_mirrors(void)
{
    uint32_t offset = 0x57000;
    uint32_t code[] = {MK_R(0, 31, 0, 0, 0, 8), MK_I(9, 0, 2, 1)};
    uint32_t saved[2];
    memcpy(saved, psx_ram + offset, sizeof saved);
    memcpy(psx_ram + offset, code, sizeof code);
    unsigned passed = 0;
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (pass) WriteWord(0xa0600004u + offset, MK_I(9, 0, 2, 2));
        for (unsigned mirror = 0; mirror < 4; ++mirror) {
            uint32_t pc = 0x80000000u + mirror * PSX_RAM_SIZE + offset;
            if (!get_psx_code_ptr(pc)) continue;
            uint32_t *entry = dynarec_ensure_block(pc, NULL);
            if (!entry) continue;
            jit_sync_code();
            memset(&cpu, 0, sizeof cpu);
            cpu.regs[31] = pc + 0x100;
            cpu.pc = pc;
            jit_call_block(entry, &cpu, psx_ram, psx_bios, 0);
            if (cpu.pc == pc + 0x100 && cpu.regs[2] == pass + 1)
                passed |= 1u << (pass * 4 + mirror);
        }
    }
    memcpy(psx_ram + offset, saved, sizeof saved);
    return passed;
}

/* The branch occupies the last RAM word and its delay slot is on the
 * following mirror. A write to either word must retire the whole block. */
static unsigned check_wrapped_delay_slot(void)
{
    const unsigned pc = 0x801ffffc;
    uint32_t original_branch = ReadWord(pc), original_slot = ReadWord(pc + 4);
    const uint32_t targets[] = {0x80050200, 0x80050200, pc + 4 + 0x40, pc + 8};
    const uint32_t saved_stop = replay_stop_pc;
    replay_stop_pc = pc + 8; /* End the translated block at the fall-through PC. */
    unsigned passed = 0;
    for (unsigned i = 0; i < sizeof targets / sizeof *targets; ++i) {
        if (i == 0) WriteWord(pc, MK_R(0, 31, 0, 0, 0, 8));   /* jr ra */
        if (i == 2) WriteWord(pc, MK_I(4, 28, 0, 0x10));      /* beq gp, zero */
        if (i < 2) WriteWord(0xa0000000, MK_I(9, 0, 2, i + 1));
        uint32_t *entry = dynarec_ensure_block(pc, NULL);
        if (!entry) break;
        jit_sync_code();
        memset(&cpu, 0, sizeof cpu);
        cpu.pc = pc;
        cpu.regs[31] = targets[0];
        cpu.regs[28] = (i == 3);
        jit_call_block(entry, &cpu, psx_ram, psx_bios, 0);
        if (cpu.pc == targets[i] && cpu.regs[2] == (i ? 2u : 1u))
            passed |= 1u << i;
    }
    WriteWord(pc, original_branch);
    WriteWord(0xa0000000, original_slot);
    replay_stop_pc = saved_stop;
    return passed;
}

static unsigned check_stack_regions(void)
{
    static const uint32_t code[] = {
        0x27bdfff8, /* addiu sp, sp, -8 */
        0xafbf0004, /* sw ra, 4(sp) */
        0xafa40000, /* sw a0, 0(sp) */
        0x241f0000, /* addiu ra, zero, 0 */
        0x8fbf0004, /* lw ra, 4(sp) */
        0x8fa20000, /* lw v0, 0(sp) */
        0x27bd0008, /* addiu sp, sp, 8 */
        0x03e00008, /* jr ra */
        0,
    };
    static const uint32_t stacks[] = {0x801fff00, 0x1f8003f8, 0x1f800400, 0x9f800400};
    const uint32_t entry = 0x80010000, target = 0x80010100;
    unsigned checks = 0;
    memcpy(psx_ram + (entry & 0x1fffffff), code, sizeof code);
    uint32_t *native = dynarec_ensure_block(entry, NULL);
    if (!native)
        return checks;
    jit_sync_code();
    for (unsigned i = 0; i < sizeof stacks / sizeof stacks[0]; ++i) {
        memset(&cpu, 0, sizeof cpu);
        cpu.pc = entry;
        cpu.regs[4] = 0x13579bdf + i;
        cpu.regs[29] = stacks[i];
        cpu.regs[31] = target;
        psx_block_exception = 1;
        jit_call_block(native, &cpu, psx_ram, psx_bios, 0);
        psx_block_exception = 0;
        if (!cpu.block_aborted && cpu.pc == target && cpu.regs[29] == stacks[i] &&
            cpu.regs[2] == cpu.regs[4] && ReadWord(stacks[i] - 8) == cpu.regs[4] &&
            ReadWord(stacks[i] - 4) == target)
            checks |= 1u << i;
    }
    return checks;
}

static unsigned check_entry_registers(void)
{
    static const uint32_t load[] = {
        0x3c088002, /* lui t0, 0x8002 */
        0x8d020000, /* lw v0, 0(t0), also a legal jump target */
        0,
        0x03e00008, /* jr ra */
        0,
    };
    const uint32_t routine = 0x80014000, jump = 0x80014200, target = 0x80014400;
    uint32_t to_load[] = {MK_J(2, (routine + 4) >> 2), 0x3c088003}; /* delay: lui t0, 0x8003 */
    const uint32_t expected[] = {0x12345678, 0xaabbccdd};
    memcpy(psx_ram + 0x14000, load, sizeof load);
    memcpy(psx_ram + 0x14200, to_load, sizeof to_load);
    memcpy(psx_ram + 0x20000, &expected[0], sizeof(uint32_t));
    memcpy(psx_ram + 0x30000, &expected[1], sizeof(uint32_t));
    if (!dynarec_ensure_block(routine + 4, NULL))
        return 0;
    unsigned checks = 0;
    for (unsigned i = 0; i < sizeof expected / sizeof *expected; ++i) {
        memset(&cpu, 0, sizeof cpu);
        cpu.pc = i ? jump : routine;
        cpu.regs[31] = target;
        uint32_t *native = dynarec_ensure_block(cpu.pc, NULL);
        if (!native)
            break;
        jit_sync_code();
        psx_block_exception = 1;
        jit_call_block(native, &cpu, psx_ram, psx_bios, 1024);
        psx_block_exception = 0;
        if (!cpu.block_aborted && cpu.pc == target && cpu.regs[2] == expected[i])
            checks |= 1u << i;
    }
    return checks;
}

enum replacement_write {
    WRITE_DMA, WRITE_CONST, WRITE_WORD, WRITE_STACK, WRITE_BYTE, WRITE_HALF,
    WRITE_LEFT, WRITE_RIGHT, WRITE_GTE, WRITE_GTE_CONST, WRITE_MIRROR,
};

static int run_replay_store(uint32_t *native, uint32_t address, uint32_t word,
                            enum replacement_write kind, int isolated)
{
    const uint32_t entry = 0x80038000, end = 0x80037000;
    const uint32_t expected = isolated ? ReadWord(address) : word;
    jit_sync_code();
    memset(&cpu, 0, sizeof cpu);
    cpu.pc = entry;
    cpu.regs[4] = kind == WRITE_LEFT ? word << 16 : kind == WRITE_RIGHT ? word >> 8 : word;
    cpu.regs[5] = 0x498abcdf;
    cpu.regs[6] = address;
    if (kind == WRITE_WORD || kind == WRITE_MIRROR)
        cpu.regs[6] |= 0x20000000u; /* KSEG1 */
    if (kind == WRITE_MIRROR)
        cpu.regs[6] |= 0x00600000u;
    cpu.regs[29] = address + 8;
    cpu.regs[31] = end;
    cpu.cp2_data[6] = word;
    cpu.cop0[PSX_COP0_SR] = (1u << 30) | (isolated ? 1u << 16 : 0);
    psx_block_exception = 1;
    jit_call_block(native, &cpu, psx_ram, psx_bios, 0);
    psx_block_exception = 0;
    return !cpu.block_aborted && cpu.pc == end && cpu.regs[9] == 0x498abceb &&
           ReadWord(address) == expected;
}

static unsigned check_linked_code_replacement(uint32_t target, enum replacement_write kind)
{
    const uint32_t entry = 0x80034000, end = 0x80037000, writer = 0x80038000;
    const unsigned offset = target & 0x1fffffff;
    const int cross_page = (offset & (PAGE_BYTES - 1)) == PAGE_BYTES - 4;
    const uint32_t jump[] = {MK_J(2, target >> 2), 0};
    const uint32_t old_code[] = {0, 0x24021357, 0x03e00008, 0};
    const uint32_t new_word = kind == WRITE_BYTE ? 0x24021368 :
                              kind == WRITE_RIGHT ? 0x24022457 : 0x24022468;
    const uint32_t address = target + 4;
    memcpy(psx_ram + 0x34000, jump, sizeof jump);
    memcpy(psx_ram + offset, old_code, sizeof old_code);
    uint32_t *store = NULL;
    if (kind != WRITE_DMA) {
        /* Compile the store before the destination is tracked as code. */
        static const unsigned opcodes[] = {
            [WRITE_CONST] = 0x2b, [WRITE_WORD] = 0x2b, [WRITE_STACK] = 0x2b,
            [WRITE_BYTE] = 0x28, [WRITE_HALF] = 0x29, [WRITE_LEFT] = 0x2a,
            [WRITE_RIGHT] = 0x2e, [WRITE_GTE] = 0x3a, [WRITE_GTE_CONST] = 0x3a,
            [WRITE_MIRROR] = 0x2b,
        };
        const int fixed_base = kind == WRITE_CONST || kind == WRITE_GTE_CONST;
        const int cop2 = kind == WRITE_GTE || kind == WRITE_GTE_CONST;
        const unsigned rs = fixed_base ? 8 : kind == WRITE_STACK ? 29 : 6;
        const int displacement = kind == WRITE_STACK ? -8 : kind == WRITE_LEFT || kind == WRITE_RIGHT;
        const uint32_t store_insn = MK_I(opcodes[kind], rs, cop2 ? 6 : 4, displacement);
        const uint32_t store_code[] = {
            MK_I(0x09, 5, 9, 5), /* addiu t1, a1, 5 */
            MK_I(0x09, 9, 9, 7), /* addiu t1, t1, 7 */
            fixed_base ? MK_I(0x0f, 0, 8, address >> 16) : 0,
            fixed_base ? MK_I(0x0d, 8, 8, address & 0xffff) : 0,
            kind == WRITE_STACK ? 0 : store_insn,
            0x03e00008, /* jr ra */
            kind == WRITE_STACK ? store_insn : 0,
        };
        memcpy(psx_ram + (writer & 0x1fffffff), store_code, sizeof store_code);
        /* Exercise the GTE fast path with a runtime cache-isolation check. */
        if (kind == WRITE_GTE_CONST)
            cpu.cop0[PSX_COP0_SR] = 1u << 16;
        store = dynarec_ensure_block(writer, NULL);
        /* The guard must preserve the dirty t1 even before the page has code. */
        if (!store || !run_replay_store(store, address, old_code[1], kind, 0))
            return 0;
    }
    uint32_t *translation = dynarec_ensure_block(target, NULL);
    if (!translation)
        return 0;
    uint32_t *native = dynarec_ensure_block(entry, NULL);
    if (!native)
        return 0;

    unsigned checks = 0;
    for (unsigned i = 0; i < 2; ++i) {
        if (i) {
            if (cross_page) {
                /* The caller allocated a different code page. Dispatching the
                 * target must still use the original translation. */
                memset(&cpu, 0, sizeof cpu);
                cpu.pc = target;
                cpu.regs[31] = end;
                run_jit_chain(global_cycles + 1024);
                if (cpu.pc != end || cpu.regs[2] != 0x1357 || lookup_block_native(target) != translation)
                    return checks;
            }
            if (store) {
                if (kind == WRITE_GTE_CONST &&
                    (!run_replay_store(store, address, new_word, kind, 1) ||
                     lookup_block_native(target) != translation))
                    return checks;
                unsigned faults = jit_store_window_faults;
                if (!run_replay_store(store, address, new_word, kind, 0))
                    return checks;
                if (kind == WRITE_MIRROR && jit_store_window_active &&
                    jit_store_window_faults != faults + 1)
                    return checks;
            } else {
                /* Model a DMA write into RAM and its notification to the JIT. */
                memcpy(psx_ram + offset + 4, &new_word, sizeof new_word);
                jit_invalidate_ram_range(offset + 4, sizeof new_word);
            }
        }
        jit_sync_code();
        memset(&cpu, 0, sizeof cpu);
        cpu.pc = entry;
        cpu.regs[31] = end;
        psx_block_exception = 1;
        jit_call_block(native, &cpu, psx_ram, psx_bios, 1024);
        psx_block_exception = 0;
        if (!i && !cpu.block_aborted && cpu.pc == end && cpu.regs[2] == 0x1357)
            checks |= 1u;
        if (i && !cpu.block_aborted &&
            ((cpu.pc == target && !cpu.regs[2]) ||
             (cpu.pc == end && cpu.regs[2] == (new_word & 0xffff))))
            checks |= 2u;
    }
    /* Recompilation through the normal C dispatcher can run the new target. */
    if (checks == 3 && cpu.pc == target) {
        run_jit_chain(global_cycles + 1024);
        if (!cpu.block_aborted && cpu.pc == end && cpu.regs[2] == (new_word & 0xffff))
            checks |= 4u;
    }
    return checks;
}

static int check_overlapping_code_watches(void)
{
    const uint32_t target = 0x80035000;
    const unsigned offset = target & 0x1fffffff;
    const uint32_t code[] = {0, 0, 0x03e00008, 0};
    memcpy(psx_ram + offset, code, sizeof code);
    uint32_t *outer = dynarec_ensure_block(target, NULL);
    uint32_t *inner = dynarec_ensure_block(target + 4, NULL);
    const uint8_t *watched = jit_ram_code_words + offset / 4;
    if (!outer || !inner || watched[0] != 1 || watched[1] != 2)
        return 0;

    WriteWord(target, 0x24020123);
    if (watched[0] || watched[1] != 1 || lookup_block_native(target) ||
        lookup_block_native(target + 4) != inner)
        return 0;
    uint32_t *writer = NULL;
    const uint32_t unrelated_word = target + 64;
    if (jit_store_window_active) {
        const uint32_t writer_pc = 0x80038000;
        const uint32_t store[] = {MK_I(0x09, 5, 9, 12), MK_I(0x2b, 6, 4, 0), 0x03e00008, 0};
        memcpy(psx_ram + (writer_pc & 0x1fffffff), store, sizeof store);
        writer = dynarec_ensure_block(writer_pc, NULL);
        const unsigned faults = jit_store_window_faults;
        if (!writer || !run_replay_store(writer, unrelated_word, 42, WRITE_WORD, 0) ||
            jit_store_window_faults != faults + 1)
            return 0;
    }
    WriteWord(target + 4, 0x24020234);
    if (watched[1] || lookup_block_native(target + 4))
        return 0;
    if (writer) {
        const unsigned faults = jit_store_window_faults;
        return run_replay_store(writer, unrelated_word, 43, WRITE_WORD, 0) &&
               jit_store_window_faults == faults;
    }
    return 1;
}

static unsigned check_replacements(unsigned tlb_store)
{
    unsigned replacement_checks = reset_dynarec() ? check_linked_code_replacement(0x80035000, WRITE_DMA) : 0;
    if (reset_dynarec())
        replacement_checks |= check_linked_code_replacement(0x80035ffc, WRITE_DMA) << 3;
    if (reset_dynarec())
        replacement_checks |= check_linked_code_replacement(0x80035000, WRITE_CONST) << 6;
    if (reset_dynarec())
        replacement_checks |= check_linked_code_replacement(0x80035ffc, WRITE_CONST) << 9;
    /* Preserve the original low 12 checks, then add one bit per store path. */
    const enum replacement_write dynamic_stores[] = {
        WRITE_WORD, WRITE_STACK, WRITE_BYTE, WRITE_HALF,
        WRITE_LEFT, WRITE_RIGHT, WRITE_GTE, WRITE_GTE_CONST,
    };
    for (unsigned i = 0; i < sizeof dynamic_stores / sizeof *dynamic_stores; ++i) {
        const uint32_t target = i & 1 ? 0x80035ffc : 0x80035000;
        if (reset_dynarec() && check_linked_code_replacement(target, dynamic_stores[i]) == 7)
            replacement_checks |= 1u << (12 + i);
    }
    if (tlb_store == 7)
        replacement_checks |= 1u << 20;
    if (reset_dynarec() && check_linked_code_replacement(0x80035ffc, WRITE_MIRROR) == 7)
        replacement_checks |= 1u << 21;
    if (reset_dynarec() && check_overlapping_code_watches())
        replacement_checks |= 1u << 22;
    return replacement_checks;
}

static unsigned check_store_boundaries(unsigned opcode)
{
    enum { VALUE = 0x1357cafe };
    static const struct {
        uint32_t address, observed, expected;
        int isolated, misaligned;
    } cases[] = {
        {0x801ffffc, 0x801ffffc, VALUE, 0, 0},
        {0x80200000, 0x80000000, VALUE, 0, 0},
        {0x80800000, 0x80000000, 0,     0, 0},
        {0x1f8003fc, 0x1f8003fc, VALUE, 0, 0},
        {0x1f800ffc, 0x1f8003fc, 0,     0, 0},
        {0x1f801000, 0x1f801000, VALUE, 0, 0},
        {0x80001010, 0x80001010, 0,     1, 0},
        {0xa0001010, 0x80001010, VALUE, 1, 0},
        {0x801ffffd, 0x801ffffc, 0,     0, 1},
    };
    const uint32_t entry = 0x80038000, end = 0x80037000;
    const uint32_t store[] = {MK_I(opcode, 29, 4, 4), 0x03e00008, 0};
    unsigned checks = 0;
    memcpy(psx_ram + 0x38000, store, sizeof store);
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
        if (!reset_dynarec()) break;
        memset(&cpu, 0, sizeof cpu);
        WriteWord(cases[i].observed, 0);
        cpu.pc = entry;
        cpu.regs[4] = opcode == 0x2b ? VALUE : ~VALUE;
        cpu.cp2_data[4] = opcode == 0x3a ? VALUE : ~VALUE;
        cpu.regs[29] = cases[i].address - 4;
        cpu.regs[31] = end;
        cpu.cop0[PSX_COP0_SR] = (1u << 30) | (cases[i].isolated ? 1u << 16 : 0);
        uint32_t *native = dynarec_ensure_block(entry, NULL);
        if (!native) break;
        jit_sync_code();
        psx_block_exception = 1;
        jit_call_block(native, &cpu, psx_ram, psx_bios, 1024);
        psx_block_exception = 0;
        int ok = cases[i].misaligned ?
            (cpu.block_aborted && cpu.cop0[PSX_COP0_BADVADDR] == cases[i].address &&
             ((cpu.cop0[PSX_COP0_CAUSE] >> 2) & 31) == 5) :
            (!cpu.block_aborted && cpu.pc == end);
        if (ok && ReadWord(cases[i].observed) == cases[i].expected)
            checks |= 1u << i;
    }
    return checks;
}

static unsigned check_software_alignment(void)
{
    enum { INPUT = 0x24681357, ORIGINAL = 0x7123cafe };
    static const struct {
        uint8_t opcode, cause, cop2;
        uint32_t loaded, stored;
    } operations[] = {
        {0x23, 4, 0, ORIGINAL,   ORIGINAL},  /* LW */
        {0x21, 4, 0, 0xffffcafe, ORIGINAL},  /* LH */
        {0x25, 4, 0, 0x0000cafe, ORIGINAL},  /* LHU */
        {0x2b, 5, 0, INPUT,      INPUT},     /* SW */
        {0x29, 5, 0, INPUT,      0x71231357}, /* SH */
        {0x32, 4, 1, ORIGINAL,   ORIGINAL},  /* LWC2 */
        {0x3a, 5, 1, INPUT,      INPUT},     /* SWC2 */
    };
    const uint32_t entry = 0x8003b000, data = 0x8003d000, end = 0x8003c000;
    uint32_t *word = (uint32_t *)(psx_ram + (data & 0x1fffffff));
    unsigned checks = 0;
    unsigned index = 0;
    for (unsigned base = 28; base <= 31; ++base) {
        for (unsigned i = 0; i < sizeof operations / sizeof *operations; ++i, ++index) {
            uint32_t pc = entry + 32 * index;
            uint32_t code[] = {MK_I(9, 8, 7, 1), MK_I(operations[i].opcode, base, 6, 4),
                               MK_I(9, 0, 7, 88),
                               MK_J(2, end >> 2), 0};
            memcpy(psx_ram + (pc & 0x1fffffff), code, sizeof code);
            uint32_t *native = dynarec_ensure_block(pc, NULL);
            if (!native) return checks;
            jit_sync_code();
            int correct = 1;
            for (unsigned misaligned = 0; misaligned <= 1; ++misaligned) {
                memset(&cpu, 0, sizeof cpu);
                *word = ORIGINAL;
                cpu.pc = pc;
                cpu.cop0[PSX_COP0_SR] = 1u << 30;
                cpu.regs[8] = 16;
                cpu.regs[base] = data - 4 + misaligned;
                cpu.regs[6] = cpu.cp2_data[6] = INPUT;
                psx_block_exception = 1;
                jit_call_block(native, &cpu, psx_ram, psx_bios, 1024);
                psx_block_exception = 0;
                uint32_t value = operations[i].cop2 ? cpu.cp2_data[6] : cpu.regs[6];
                if (misaligned) {
                    correct &= cpu.block_aborted && cpu.cop0[PSX_COP0_BADVADDR] == data + 1 &&
                               cpu.cop0[PSX_COP0_EPC] == pc + 4 && cpu.regs[7] == 17 &&
                               ((cpu.cop0[PSX_COP0_CAUSE] >> 2) & 31) == operations[i].cause &&
                               value == INPUT && *word == ORIGINAL;
                } else {
                    correct &= !cpu.block_aborted && cpu.pc == end && cpu.regs[7] == 88 &&
                               value == operations[i].loaded && *word == operations[i].stored;
                }
            }
            if (correct) checks |= 1u << index;
        }
    }
    return checks;
}

/* The instruction immediately after a coprocessor read uses the old GPR.
 * The next instruction sees the new value. */
static unsigned check_coprocessor_load_delay(void)
{
    enum { OLD_VALUE = 0x73517019, NEW_VALUE = 0x13724120, RAM_VALUE = 0x25556677 };
    static const struct {
        uint8_t op, source, reg;
        uint32_t value;
    } reads[] = {
        {0x10, 0, PSX_COP0_BADVADDR, NEW_VALUE},      /* MFC0 */
        {0x12, 0, 14, NEW_VALUE},                    /* MFC2 SXY2 */
        {0x12, 0, 15, NEW_VALUE},                    /* MFC2 SXYP alias */
        {0x12, 2, 1, NEW_VALUE},                     /* CFC2 */
        {0x12, 2, 31, 0x81000000u},                 /* CFC2 FLAG */
    };
    const uint32_t entry = 0x8004a000, end = 0x8004e000;
    unsigned passed = 0;
    for (unsigned i = 0; i < sizeof reads / sizeof *reads; ++i) {
        for (unsigned pinned = 0; pinned <= 1; ++pinned) {
            const unsigned test = i * 2 + pinned;
            const unsigned target = pinned ? 29 : 6;
            const uint32_t pc = entry + 32 * test;
            const uint32_t instructions[] = {
                MK_I(reads[i].op, reads[i].source, target, reads[i].reg << 11),
                MK_R(0, target, 0, 7, 0, 0x21), MK_R(0, target, 0, 8, 0, 0x21),
                MK_J(2, end >> 2), 0,
            };
            memcpy(psx_ram + (pc & 0x1fffffff), instructions, sizeof instructions);
            uint32_t *native = dynarec_ensure_block(pc, NULL);
            if (!native) return passed;
            jit_sync_code();
            memset(&cpu, 0, sizeof cpu);
            cpu.pc = pc;
            cpu.cop0[PSX_COP0_SR] = 1u << 30;
            cpu.cop0[PSX_COP0_BADVADDR] = NEW_VALUE;
            cpu.cp2_data[14] = cpu.cp2_ctrl[1] = NEW_VALUE;
            cpu.cp2_ctrl[31] = 0x81000000u;
            cpu.regs[target] = OLD_VALUE;
            jit_call_block(native, &cpu, psx_ram, psx_bios, 1024);
            if (cpu.pc == end && cpu.regs[7] == OLD_VALUE &&
                cpu.regs[8] == reads[i].value && cpu.regs[target] == reads[i].value)
                passed |= 1u << test;
        }
    }

    /* Overlapping memory and coprocessor loads share the delay slot. */
    const uint32_t pair[] = {
        MK_I(0x12, 0, 6, 14 << 11),
        MK_I(0x23, 4, 6, 0),
        MK_R(0, 6, 0, 7, 0, 0x21), MK_R(0, 6, 0, 8, 0, 0x21),
        MK_J(2, end >> 2), 0,
    };
    const uint32_t pair_pc = entry + 0x200;
    memcpy(psx_ram + (pair_pc & 0x1fffffff), pair, sizeof pair);
    uint32_t *native = dynarec_ensure_block(pair_pc, NULL);
    if (!native) return passed;
    jit_sync_code();
    memset(&cpu, 0, sizeof cpu);
    cpu.pc = pair_pc;
    cpu.cop0[PSX_COP0_SR] = 1u << 30;
    cpu.cp2_data[14] = NEW_VALUE;
    cpu.regs[4] = 0x8004b000;
    cpu.regs[6] = OLD_VALUE;
    memcpy(psx_ram + 0x4b000, &(uint32_t){RAM_VALUE}, sizeof(uint32_t));
    jit_call_block(native, &cpu, psx_ram, psx_bios, 1024);
    if (cpu.pc == end && cpu.regs[7] == OLD_VALUE && cpu.regs[8] == RAM_VALUE && cpu.regs[6] == RAM_VALUE)
        passed |= 1u << 10;
    return passed;
}

/* RTPS advances a three-entry screen coordinate FIFO, so each issue is visible.
 * PSoXide Hardware Tests v1.24 observed two issues when returning to EPC. */
static unsigned check_gte_irq(void)
{
    const uint32_t entry = 0x8004c000, rtps = 0x4a080001;
    const uint32_t cu2 = 1u << 30, interrupt_enable = 0x401;
    const struct {
        uint32_t op, sr;
        int irq;
    } cases[] = {
        {rtps, cu2 | interrupt_enable, 1},
        {rtps, cu2, 1},
        {0x48866000, cu2 | interrupt_enable, 1}, /* MTC2 */
        {rtps, cu2 | interrupt_enable, 0},
    };
    unsigned passes = 0;
    uint32_t vector_word = 0x42000010, old_vector;
    memcpy(&old_vector, psx_ram + 0x80, 4);
    memcpy(psx_ram + 0x80, &vector_word, 4);
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
        memset(&cpu, 0, sizeof cpu);
        cpu.pc = entry;
        cpu.i_mask = 1;
        cpu.i_stat = cases[i].irq;
        cpu.cop0[PSX_COP0_SR] = cases[i].sr;
        cpu.cp2_data[12] = 11;
        cpu.cp2_data[13] = 22;
        cpu.cp2_data[14] = 33;
        memcpy(psx_ram + 0x4c000, &cases[i].op, 4);
        sync_hardware_and_interrupts();
        const int taken = i == 0 || i == 2;
        if (cpu.pc != (taken ? 0x80000080 : entry) ||
            cpu.cop0[PSX_COP0_EPC] != (taken ? entry : 0))
            continue;
        if (cpu.cp2_data[12] != (i ? 11u : 22u) ||
            cpu.cp2_data[13] != (i ? 22u : 33u))
            continue;
        if (!i) {
            cpu.i_stat = 0;
            cpu.pc = cpu.cop0[PSX_COP0_EPC];
            Sched_Init();
            interpreter_reset_state();
            run_interpreter_chain(global_cycles + 1);
            if (cpu.pc != entry + 4 || cpu.cp2_data[12] != 33) continue;
        }
        passes |= 1u << i;
    }
    memcpy(psx_ram + 0x80, &old_vector, 4);
    return passes;
}

/* A handler may start with a NOP. Vector selection depends only on BEV. */
static unsigned check_irq_vector_entry(void)
{
    const uint32_t interrupted = 0x8004a000;
    const uint32_t handler[] = {0, 0x24021234}; /* nop; addiu v0,zero,0x1234 */
    unsigned passes = 0;
    for (unsigned rom = 0; rom < 2; ++rom) {
        uint8_t *storage = rom ? psx_bios + 0x180 : psx_ram + 0x80;
        uint32_t vector = rom ? 0xbfc00180 : 0x80000080;
        uint32_t backup[2];
        memcpy(backup, storage, sizeof backup);
        memcpy(storage, handler, sizeof handler);
        memset(&cpu, 0, sizeof cpu);
        cpu.pc = interrupted;
        cpu.i_mask = cpu.i_stat = 1;
        cpu.cop0[PSX_COP0_SR] = (rom << 22) | 0x403;
        Sched_Init();
        interpreter_reset_state();
        sync_hardware_and_interrupts();
        if (cpu.pc == vector && cpu.cop0[PSX_COP0_EPC] == interrupted &&
            cpu.cop0[PSX_COP0_CAUSE] == 0x400 &&
            cpu.cop0[PSX_COP0_SR] == ((rom << 22) | 0x40c)) {
            run_interpreter_chain(global_cycles + 1);
            run_interpreter_chain(global_cycles + 1);
            if (cpu.pc == vector + 8 && cpu.regs[2] == 0x1234)
                passes |= 1u << rom;
        }
        memcpy(storage, backup, sizeof backup);
    }
    return passes;
}

/* Jump targets fault after the delay slot, with BD clear. Use a JALR
 * to make its link write and a delay-slot register write observable. */
static int check_jump_fetch_exceptions(void)
{
    const uint32_t base = 0xa005b000;
    const uint32_t code[] = {
        0x0080f809, 0x24031234, /* jalr ra,a0; addiu v1,zero,0x1234 */
        0x0080f809, 0x8ca30000  /* jalr ra,a0; lw v1,0(a1) */
    };
    const uint32_t targets[] = {0x8005b002, 0x1f800000, 0x9f8003fc,
                                0x7ffaf610, 0x2005b000, 0x200000a0,
                                0x801ffffe, 0xbfc7fffe};
    uint32_t saved[sizeof code / sizeof *code];
    memcpy(saved, psx_ram + 0x5b000, sizeof saved);
    memcpy(psx_ram + 0x5b000, code, sizeof code);
    int passed = 1;
    for (unsigned jit = 0; jit < 2; ++jit) {
        for (unsigned i = 0; i < sizeof targets / sizeof *targets; ++i) {
            /* A load in the jump delay slot must still raise AdEL at the
             * misaligned target, including the final bytes of RAM and BIOS. */
            const int delay_load = targets[i] == 0x801ffffe || targets[i] == 0xbfc7fffe;
            const uint32_t entry = delay_load ? base + 8 : base;
            memset(&cpu, 0, sizeof cpu);
            interpreter_reset_state();
            cpu.pc = entry;
            cpu.regs[4] = targets[i];
            cpu.regs[5] = base;
            cpu.cop0[PSX_COP0_BADVADDR] = 0x12345678;
            for (unsigned step = 0; step < 4 && cpu.pc != 0x80000080; ++step) {
                if (jit) run_jit_chain(global_cycles + 1);
                else run_interpreter_chain(global_cycles + 1);
            }
            int aligned = !(targets[i] & 3);
            if (cpu.pc != 0x80000080 || cpu.cop0[PSX_COP0_EPC] != targets[i] ||
                cpu.cop0[PSX_COP0_CAUSE] != (unsigned)(aligned ? 6 : 4) * 4 ||
                cpu.cop0[PSX_COP0_BADVADDR] != (aligned ? 0x12345678 : targets[i]) ||
                cpu.regs[31] != entry + 8 || (!delay_load && cpu.regs[3] != 0x1234)) {
                printf("Fetch exception mismatch jit=%u target=%08x pc=%08lx epc=%08lx\n",
                       jit, (unsigned)targets[i], (unsigned long)cpu.pc, (unsigned long)cpu.cop0[PSX_COP0_EPC]);
                passed = 0;
            }
        }
    }
    memcpy(psx_ram + 0x5b000, saved, sizeof saved);
    return passed;
}

/* Exercise NCLIP with coordinates outside the usual projected screen range.
 * Games can write all 16 bits of each coordinate through the data registers. */
static unsigned check_nclip_overflow(void)
{
    static const struct {
        int16_t xy[6];
        uint32_t mac0, flag;
    } cases[] = {
        {{42, -7, 42, -7, 42, -7}, 0, 0},
        {{-32768, -32768, 32767, -32767, 0, 1}, 0x7fffffff, 0},
        {{-32768, -32768, 32767, -32767, -1, 1}, 0x80000000, 0x80010000},
        {{-32768, -32768, -1, 1, 32767, -32767}, 0x80000000, 0},
        {{-32768, -32768, -2, 1, 32767, -32767}, 0x7fffffff, 0x80008000},
        {{-32768, -32768, 32767, -32768, -32768, 32767}, 0xfffe0001, 0x80010000},
        {{-32768, 32767, 32767, -32768, -32768, -32768}, 0x0001ffff, 0x80008000},
    };
    const uint32_t pc = 0x8005c000, end = pc + 128;
    const uint32_t routine[] = {
        MK_I(9, 4, 9, 7), 0x4a000006, MK_R(0, 9, 5, 2, 0, 0x21),
        MK_J(2, end >> 2), 0
    };
    memcpy(psx_ram + (pc & 0x1fffff), routine, sizeof routine);
    uint32_t *native = dynarec_ensure_block(pc, NULL);
    if (!native) return 0;
    jit_sync_code();
    unsigned passed = 0;
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
        memset(&cpu, 0, sizeof cpu);
        cpu.pc = pc;
        cpu.regs[4] = 0xfffffedcu;
        cpu.regs[5] = 0x12345u;
        cpu.cop0[PSX_COP0_SR] = 1u << 30;
        cpu.cp2_ctrl[31] = 0xffffffff;
        for (unsigned v = 0; v < 3; ++v) {
            cpu.cp2_data[12 + v] = (uint16_t)cases[i].xy[2*v] |
                                   (uint32_t)(uint16_t)cases[i].xy[2*v + 1] << 16;
        }
        jit_call_block(native, &cpu, psx_ram, psx_bios, 1024);
        if (cpu.pc == end && cpu.regs[2] == 0x12228 && cpu.regs[9] == 0xfffffee3u &&
            cpu.cp2_data[24] == cases[i].mac0 && cpu.cp2_ctrl[31] == cases[i].flag)
            passed |= 1u << i;
    }
    return passed;
}

#if BENCH_GTE_VECTORS
#include "../gte_playground/test_all_data.c"

static uint32_t gte_random(uint32_t *seed)
{
    *seed ^= *seed << 13;
    *seed ^= *seed >> 17;
    *seed ^= *seed << 5;
    return *seed;
}

static int gte_case_matches(const char *command, unsigned mode, unsigned index,
                            R3000CPU *expected)
{
    for (int reg = 0; reg < 64; ++reg) {
        uint32_t a = reg < 32 ? GTE_ReadData(&cpu, reg) : GTE_ReadCtrl(&cpu, reg - 32);
        uint32_t b = reg < 32 ? GTE_ReadData(expected, reg) : GTE_ReadCtrl(expected, reg - 32);
        if (a != b) {
            printf("%s mode %u case %u reg %d got %08lx expected %08lx\n",
                   command, mode, index, reg, (unsigned long)a, (unsigned long)b);
            return 0;
        }
    }
    return 1;
}

static int check_intpl_boundaries(void)
{
    static const uint32_t extremes[] = {
        0x80000000, 0x80007fff, 0x7fff8000, 0x7fffffff,
        0xffff8000, 0x00007fff, 0x00080000, 0xfff7ffff,
    };
    const uint32_t end = 0x8000ff00;
    uint32_t seed = 0x5571a04f;
    for (unsigned mode = 0; mode < 4; ++mode) {
        const unsigned sf = mode >> 1;
        const unsigned lm = mode & 1;
        const uint32_t offset = 0x66000 + mode * 16;
        const uint32_t routine[] = {0x4a000011 | (sf << 19) | (lm << 10), 0x03e00008, 0};
        memcpy(psx_ram + offset, routine, sizeof routine);
        uint32_t *native = dynarec_ensure_block(0x80000000 + offset, NULL);
        if (!native) return 0;
        jit_sync_code();
        for (unsigned i = 0; i < 2048; ++i) {
            memset(&cpu, 0, sizeof cpu);
            cpu.pc = 0x80000000 + offset;
            cpu.regs[31] = end;
            cpu.cop0[PSX_COP0_SR] = 1u << 30;
            for (int reg = 0; reg < 32; ++reg) {
                GTE_WriteData(&cpu, reg, gte_random(&seed));
                GTE_WriteCtrl(&cpu, reg, gte_random(&seed));
            }
            for (unsigned lane = 0; lane < 3; ++lane) {
                if (i & 1)
                    GTE_WriteCtrl(&cpu, 21 + lane, extremes[(i / 2 + lane) % 8]);
                else if (i & 2)
                    GTE_WriteCtrl(&cpu, 21 + lane, gte_random(&seed) & 0x3ff);
            }
            R3000CPU expected = cpu;
            GTE_Inline_INTPL(&expected, sf, lm);
            psx_block_exception = 1;
            jit_call_block(native, &cpu, psx_ram, psx_bios, 0);
            psx_block_exception = 0;
            if (cpu.block_aborted || cpu.pc != end) return 0;
            if (!gte_case_matches("INTPL", mode, i, &expected)) return 0;
        }
    }
    return 1;
}

static int check_rtpt_boundaries(void)
{
    const uint32_t end = 0x8000ff00;
    uint32_t seed = 0x95fcbab9;
    for (unsigned lm = 0; lm < 2; ++lm) {
        const uint32_t offset = 0x66100 + lm * 16;
        const uint32_t routine[] = {0x4a080030 | (lm << 10), 0x03e00008, 0};
        memcpy(psx_ram + offset, routine, sizeof routine);
        uint32_t *native = dynarec_ensure_block(0x80000000 + offset, NULL);
        if (!native) return 0;
        jit_sync_code();
        for (unsigned i = 0; i < 4096; ++i) {
            memset(&cpu, 0, sizeof cpu);
            cpu.pc = 0x80000000 + offset;
            cpu.regs[31] = end;
            cpu.cop0[PSX_COP0_SR] = 1u << 30;
            for (int reg = 0; reg < 32; ++reg) {
                GTE_WriteData(&cpu, reg, gte_random(&seed));
                GTE_WriteCtrl(&cpu, reg, gte_random(&seed));
            }
            if (i & 1) {
                GTE_WriteCtrl(&cpu, 5, (uint32_t)(int16_t)gte_random(&seed));
                GTE_WriteCtrl(&cpu, 6, (uint32_t)(int16_t)gte_random(&seed));
                GTE_WriteCtrl(&cpu, 7, gte_random(&seed) & 0xffff);
            } else if (i & 2) {
                GTE_WriteCtrl(&cpu, 5, 0x7ff00000);
                GTE_WriteCtrl(&cpu, 7, 0x800fffff);
            }
            R3000CPU expected = cpu;
            GTE_Inline_RTPT(&expected, 1, lm);
            psx_block_exception = 1;
            jit_call_block(native, &cpu, psx_ram, psx_bios, 0);
            psx_block_exception = 0;
            if (cpu.block_aborted || cpu.pc != end) return 0;
            if (!gte_case_matches("RTPT", lm, i, &expected)) return 0;
        }
    }
    return 1;
}

static int check_rtps_boundaries(void)
{
    const uint32_t end = 0x8000ff00;
    uint32_t seed = 0x31c49a77;
    for (unsigned lm = 0; lm < 2; ++lm) {
        const uint32_t offset = 0x66200 + lm * 16;
        const uint32_t routine[] = {0x4a080001 | (lm << 10), 0x03e00008, 0};
        memcpy(psx_ram + offset, routine, sizeof routine);
        uint32_t *native = dynarec_ensure_block(0x80000000 + offset, NULL);
        if (!native) return 0;
        jit_sync_code();
        for (unsigned i = 0; i < 4096; ++i) {
            memset(&cpu, 0, sizeof cpu);
            cpu.pc = 0x80000000 + offset;
            cpu.regs[31] = end;
            cpu.cop0[PSX_COP0_SR] = 1u << 30;
            for (int reg = 0; reg < 32; ++reg) {
                GTE_WriteData(&cpu, reg, gte_random(&seed));
                GTE_WriteCtrl(&cpu, reg, gte_random(&seed));
            }
            if (i & 1) {
                GTE_WriteCtrl(&cpu, 5, (uint32_t)(int16_t)gte_random(&seed));
                GTE_WriteCtrl(&cpu, 6, (uint32_t)(int16_t)gte_random(&seed));
                GTE_WriteCtrl(&cpu, 7, gte_random(&seed) & 0xffff);
            } else if (i & 2) {
                GTE_WriteCtrl(&cpu, 5, 0x7ff00000);
                GTE_WriteCtrl(&cpu, 6, 0x7fefffff);
                GTE_WriteCtrl(&cpu, 7, 0x800fffff);
            }
            R3000CPU expected = cpu;
            GTE_Inline_RTPS(&expected, 1, lm);
            psx_block_exception = 1;
            jit_call_block(native, &cpu, psx_ram, psx_bios, 0);
            psx_block_exception = 0;
            if (cpu.block_aborted || cpu.pc != end) return 0;
            if (!gte_case_matches("RTPS", lm, i, &expected)) return 0;
        }
    }
    return 1;
}

static int check_avsz_boundaries(void)
{
    static const uint16_t edge_z[] = {0, 1, 0x7fff, 0x8000, 0xfffe, 0xffff};
    static const int16_t edge_sf[] = {-32768, -32767, -4096, -1, 0, 1, 4096, 32767};
    const uint32_t end = 0x8000ff00;
    uint32_t seed = 0x7d238e15;
    for (unsigned is4 = 0; is4 < 2; ++is4) {
        const uint32_t offset = 0x66300 + is4 * 16;
        const uint32_t routine[] = {0x4a00002d + is4, 0x03e00008, 0};
        memcpy(psx_ram + offset, routine, sizeof routine);
        uint32_t *native = dynarec_ensure_block(0x80000000 + offset, NULL);
        if (!native) return 0;
        jit_sync_code();
        for (unsigned i = 0; i < 4096; ++i) {
            memset(&cpu, 0, sizeof cpu);
            cpu.pc = 0x80000000 + offset;
            cpu.regs[31] = end;
            cpu.cop0[PSX_COP0_SR] = 1u << 30;
            for (int reg = 0; reg < 32; ++reg) {
                GTE_WriteData(&cpu, reg, gte_random(&seed));
                GTE_WriteCtrl(&cpu, reg, gte_random(&seed));
            }
            if (i < 512) {
                for (int k = 0; k < 4; ++k)
                    GTE_WriteData(&cpu, 16 + k, edge_z[(i + k) % 6]);
                GTE_WriteCtrl(&cpu, 29 + is4, (uint32_t)(int32_t)edge_sf[i % 8]);
            }
            R3000CPU expected = cpu;
            if (is4) GTE_Inline_AVSZ4(&expected);
            else GTE_Inline_AVSZ3(&expected);
            psx_block_exception = 1;
            jit_call_block(native, &cpu, psx_ram, psx_bios, 0);
            psx_block_exception = 0;
            if (cpu.block_aborted || cpu.pc != end) return 0;
            if (!gte_case_matches(is4 ? "AVSZ4" : "AVSZ3", is4, i, &expected)) return 0;
        }
    }
    return 1;
}

static int check_mvmva_boundaries(void)
{
    static const unsigned cvs[3] = {0, 1, 3};
    const uint32_t end = 0x8000ff00;
    uint32_t seed = 0x62b04d93;
    unsigned idx = 0;
    for (unsigned mx = 0; mx < 3; ++mx) {
        for (unsigned v = 0; v < 4; ++v) {
            for (unsigned ci = 0; ci < 3; ++ci) {
                unsigned cv = cvs[ci];
                for (unsigned lm = 0; lm < 2; ++lm, ++idx) {
                    const uint32_t offset = 0x66400 + idx * 16;
                    const uint32_t op = 0x4a080012 | (mx << 17) | (v << 15) | (cv << 13) | (lm << 10);
                    const uint32_t routine[] = {op, 0x03e00008, 0};
                    memcpy(psx_ram + offset, routine, sizeof routine);
                    uint32_t *native = dynarec_ensure_block(0x80000000 + offset, NULL);
                    if (!native) return 0;
                    jit_sync_code();
                    uint32_t packed = 1 | (lm << 1) | (mx << 2) | (v << 4) | (cv << 6);
                    for (unsigned i = 0; i < 128; ++i) {
                        memset(&cpu, 0, sizeof cpu);
                        cpu.pc = 0x80000000 + offset;
                        cpu.regs[31] = end;
                        cpu.cop0[PSX_COP0_SR] = 1u << 30;
                        for (int reg = 0; reg < 32; ++reg) {
                            GTE_WriteData(&cpu, reg, gte_random(&seed));
                            GTE_WriteCtrl(&cpu, reg, gte_random(&seed));
                        }
                        if (cv < 2) {
                            int tbase = cv == 0 ? 5 : 13;
                            if (i & 1) {
                                for (int k = 0; k < 3; ++k)
                                    GTE_WriteCtrl(&cpu, tbase + k, (uint32_t)(int16_t)gte_random(&seed));
                            } else if (i & 2) {
                                GTE_WriteCtrl(&cpu, tbase + 0, 0x7ff00000);
                                GTE_WriteCtrl(&cpu, tbase + 1, 0x7fefffff);
                                GTE_WriteCtrl(&cpu, tbase + 2, 0x800fffff);
                            }
                        }
                        R3000CPU expected = cpu;
                        GTE_Inline_MVMVA(&expected, packed);
                        psx_block_exception = 1;
                        jit_call_block(native, &cpu, psx_ram, psx_bios, 0);
                        psx_block_exception = 0;
                        if (cpu.block_aborted || cpu.pc != end) return 0;
                        if (!gte_case_matches("MVMVA", packed, i, &expected)) return 0;
                    }
                }
            }
        }
    }
    return 1;
}

static int check_gpf_boundaries(void)
{
    static const int16_t edge_ir[] = {-32768, -32767, -4096, -1, 0, 1, 4096, 32767};
    const uint32_t end = 0x8000ff00;
    uint32_t seed = 0x9a51c3ef;
    for (unsigned lm = 0; lm < 2; ++lm) {
        const uint32_t offset = 0x66900 + lm * 16;
        const uint32_t routine[] = {0x4a08003d | (lm << 10), 0x03e00008, 0};
        memcpy(psx_ram + offset, routine, sizeof routine);
        uint32_t *native = dynarec_ensure_block(0x80000000 + offset, NULL);
        if (!native) return 0;
        jit_sync_code();
        for (unsigned i = 0; i < 2048; ++i) {
            memset(&cpu, 0, sizeof cpu);
            cpu.pc = 0x80000000 + offset;
            cpu.regs[31] = end;
            cpu.cop0[PSX_COP0_SR] = 1u << 30;
            for (int reg = 0; reg < 32; ++reg) {
                GTE_WriteData(&cpu, reg, gte_random(&seed));
                GTE_WriteCtrl(&cpu, reg, gte_random(&seed));
            }
            if (i < 256) {
                GTE_WriteData(&cpu, 8, (uint32_t)(int32_t)edge_ir[i & 7]);
                GTE_WriteData(&cpu, 9, (uint32_t)(int32_t)edge_ir[(i >> 3) & 7]);
                GTE_WriteData(&cpu, 10, (uint32_t)(int32_t)edge_ir[(i >> 5) & 7]);
                GTE_WriteData(&cpu, 11, (uint32_t)(int32_t)edge_ir[(i + 3) & 7]);
            }
            R3000CPU expected = cpu;
            GTE_Inline_GPF(&expected, 1, lm);
            psx_block_exception = 1;
            jit_call_block(native, &cpu, psx_ram, psx_bios, 0);
            psx_block_exception = 0;
            if (cpu.block_aborted || cpu.pc != end) return 0;
            if (!gte_case_matches("GPF", lm, i, &expected)) return 0;
        }
    }
    return 1;
}

static int check_nc_boundaries(void)
{
    static const struct {
        const char *name;
        uint32_t func;
        void (*ref)(R3000CPU *, int, int);
    } cmds[6] = {
        {"NCS",  0x1e, GTE_Inline_NCS},
        {"NCT",  0x20, GTE_Inline_NCT},
        {"NCCS", 0x1b, GTE_Inline_NCCS},
        {"NCCT", 0x3f, GTE_Inline_NCCT},
        {"NCDS", 0x13, GTE_Inline_NCDS},
        {"NCDT", 0x16, GTE_Inline_NCDT},
    };
    const uint32_t end = 0x8000ff00;
    uint32_t seed = 0x4f83d21b;
    unsigned idx = 0;
    for (unsigned c = 0; c < 6; ++c) {
        for (unsigned lm = 0; lm < 2; ++lm, ++idx) {
            const uint32_t offset = 0x66a00 + idx * 16;
            const uint32_t routine[] = {0x4a080000 | cmds[c].func | (lm << 10), 0x03e00008, 0};
            memcpy(psx_ram + offset, routine, sizeof routine);
            uint32_t *native = dynarec_ensure_block(0x80000000 + offset, NULL);
            if (!native) return 0;
            jit_sync_code();
            for (unsigned i = 0; i < 1024; ++i) {
                memset(&cpu, 0, sizeof cpu);
                cpu.pc = 0x80000000 + offset;
                cpu.regs[31] = end;
                cpu.cop0[PSX_COP0_SR] = 1u << 30;
                for (int reg = 0; reg < 32; ++reg) {
                    GTE_WriteData(&cpu, reg, gte_random(&seed));
                    GTE_WriteCtrl(&cpu, reg, gte_random(&seed));
                }
                if (i & 1) {
                    for (int k = 0; k < 3; ++k) {
                        GTE_WriteCtrl(&cpu, 13 + k, (uint32_t)(int16_t)gte_random(&seed));
                        GTE_WriteCtrl(&cpu, 21 + k, (uint32_t)(int16_t)gte_random(&seed));
                    }
                } else if (i & 2) {
                    GTE_WriteCtrl(&cpu, 13, 0x7fefffff);
                    GTE_WriteCtrl(&cpu, 14, 0x80100000);
                    GTE_WriteCtrl(&cpu, 15, (i & 4) ? 0x7ff00000 : 0);
                    GTE_WriteCtrl(&cpu, 21, 0x7fefffff);
                    GTE_WriteCtrl(&cpu, 22, 0x80100000);
                    GTE_WriteCtrl(&cpu, 23, (i & 8) ? 0x7ff00000 : 0);
                }
                R3000CPU expected = cpu;
                cmds[c].ref(&expected, 1, lm);
                psx_block_exception = 1;
                jit_call_block(native, &cpu, psx_ram, psx_bios, 0);
                psx_block_exception = 0;
                if (cpu.block_aborted || cpu.pc != end) return 0;
                if (!gte_case_matches(cmds[c].name, lm, i, &expected)) return 0;
            }
        }
    }
    return 1;
}

static unsigned check_gte_vectors(void)
{
    const uint32_t end = 0x8000ff00;
    for (unsigned i = 0; i < TEST_COUNT; ++i) {
        const struct test_t *vector = &tests[i];
        unsigned offset = 0x60000 + i * 16;
        memset(&cpu, 0, sizeof cpu);
        cpu.pc = 0x80000000 + offset;
        cpu.regs[31] = end;
        cpu.cop0[PSX_COP0_SR] = 1u << 30;
        for (int r = 0; r < 32; ++r) {
            GTE_WriteData(&cpu, r, vector->input[r]);
            GTE_WriteCtrl(&cpu, r, vector->input[32 + r]);
        }
        uint32_t routine[] = {vector->opcode == UINT32_MAX ? 0 : 0x4a000000 | vector->opcode,
                              0x03e00008, 0};
        memcpy(psx_ram + offset, routine, sizeof routine);
        uint32_t *native = dynarec_ensure_block(cpu.pc, NULL);
        if (!native) return i;
        jit_sync_code();
        psx_block_exception = 1;
        jit_call_block(native, &cpu, psx_ram, psx_bios, 0);
        psx_block_exception = 0;
        if (cpu.block_aborted || cpu.pc != end) return i;
        for (int r = 0; r < 64; ++r) {
            uint32_t actual = r < 32 ? GTE_ReadData(&cpu, r) : GTE_ReadCtrl(&cpu, r - 32);
            if (actual != vector->output[r]) {
                printf("GTE vector %u register %d got %08lx expected %08lx\n", i, r,
                       (unsigned long)actual, (unsigned long)vector->output[r]);
                return i;
            }
        }
    }
    return TEST_COUNT;
}
#endif

static int check_zero_fetch(void)
{
    for (unsigned row = 0; row < JIT_HT_SIZE; ++row) {
        for (unsigned way = 0; way < 2; ++way)
            if (!jit_ht[row].native[way] && jit_ht_hash(jit_ht[row].psx_pc[way]) == row)
                return 0;
    }
    const uint32_t code[] = {0x24025678, 0x03e00008, 0x24031234};
    uint32_t backup[3];
    memcpy(backup, psx_ram, sizeof backup);
    memcpy(psx_ram, code, sizeof code);
    memset(&cpu, 0, sizeof cpu);
    cpu.regs[31] = 0x80058000;
    run_jit_chain(global_cycles + 1);
    int passed = cpu.pc == cpu.regs[31] && cpu.regs[2] == 0x5678 && cpu.regs[3] == 0x1234;
    memcpy(psx_ram, backup, sizeof backup);
    return passed;
}

/* Give the guest less than one loop iteration. The ordinary linked block
 * may retire once, but a shortcut must not commit the remaining iterations. */
static int check_loop_event_boundary(void)
{
    const uint32_t pc = 0x80059000, addr = 0x8005a000;
    const uint32_t clear[] = {MK_I(0x2b, 4, 0, 0), MK_I(9, 4, 4, 4),
                              MK_I(5, 4, 5, -3), 0};
    const uint32_t countdown[] = {MK_I(9, 6, 6, -1), MK_I(5, 6, 0, -2), 0};
    memcpy(psx_ram + 0x59000, clear, sizeof clear);
    memcpy(psx_ram + 0x59100, countdown, sizeof countdown);
    memset(psx_ram + 0x5a000, 0x55, 256);
    memset(&cpu, 0, sizeof cpu);
    Sched_Init();
    cpu.regs[4] = addr;
    cpu.regs[5] = addr + 256;
    cpu.pc = pc;
    run_jit_chain(global_cycles + 1);
    unsigned mask = 0;
    if (cpu.pc == pc && cpu.regs[4] == addr + 4 && ReadWord(addr) == 0 &&
        ReadWord(addr + 4) == 0x55555555 && ReadWord(addr + 252) == 0x55555555)
        mask |= 1;
    const uint32_t initial[] = {0, 0x10000001, 8};
    for (unsigned i = 0; i < 3; ++i) {
        cpu.pc = pc + 0x100;
        cpu.regs[6] = initial[i];
        run_jit_chain(global_cycles + 1);
        if (cpu.pc == pc + 0x100 && cpu.regs[6] == initial[i] - 1)
            mask |= 2u << i;
    }
    /* The first load can touch a stateful device. The increment in the
     * jump delay slot is visible at the next interrupt. */
    const uint32_t stateful_pc = pc + 0x200;
    uint32_t stateful[] = {0x4a08001b, MK_I(0x23, 4, 2, 0), MK_J(2, stateful_pc >> 2), MK_I(9, 3, 3, 1)};
    memcpy(psx_ram + 0x59200, stateful, sizeof stateful);
    cpu.pc = stateful_pc;
    cpu.regs[4] = 0x1f801070;
    cpu.regs[3] = 0;
    cpu.cop0[PSX_COP0_SR] = (1u << 30) | 0x401;
    cpu.i_stat = cpu.i_mask = cpu.irq_pending = cpu.irq_pending_fast = 1;
    uint64_t before = global_cycles;
    run_jit_chain(before + 1024);
    BlockEntry *entry = lookup_block(stateful_pc);
    if (entry && !entry->is_idle) mask |= 16;
    if (global_cycles - before < 1024 && cpu.pc == stateful_pc && cpu.regs[3] == 1)
        mask |= 32;
    cpu.irq_pending_fast = 0;
    printf("EE loop event boundary: %X delta=%llu iterations=%lu\n", mask,
           (unsigned long long)(global_cycles - before), (unsigned long)cpu.regs[3]);
    return mask == 63;
}

extern uint32_t jit_register_branch_condition;

static int check_branch_condition_register(void)
{
    static const struct {
        unsigned op, rt;
        int input, increment;
        unsigned taken;
    } cases[] = {
        {4, 0, 0, 1, 1}, {4, 0, 1, -1, 0},  /* BEQ */
        {5, 0, 1, -1, 1}, {5, 0, 0, 1, 0},  /* BNE */
        {6, 0, 0, 1, 1}, {6, 0, 1, -1, 0},  /* BLEZ */
        {7, 0, 1, -1, 1}, {7, 0, 0, 1, 0},  /* BGTZ */
        {1, 0, -1, 1, 1}, {1, 0, 0, -1, 0}, /* BLTZ */
        {1, 1, 0, -1, 1}, {1, 1, -1, 1, 0}, /* BGEZ */
        {1, 16, -1, 1, 1}, {1, 17, -1, 1, 0}, /* Link variants. */
    };
    for (unsigned mode = 0; mode < 2; ++mode) {
        jit_register_branch_condition = mode;
        for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
            uint32_t pc = 0x80064c00 + (mode * 16 + i) * 64;
            uint32_t stop = pc + 48;
            uint32_t words[] = {
                MK_I(cases[i].op, 28, cases[i].rt, 3), MK_I(9, 28, 28, cases[i].increment),
                MK_J(2, stop >> 2), MK_I(9, 0, 3, 1),
                MK_J(2, stop >> 2), MK_I(9, 0, 3, 2),
            };
            memcpy(psx_ram + (pc & 0x1fffff), words, sizeof words);
            memset(&cpu, 0, sizeof cpu);
            cpu.pc = pc;
            cpu.regs[28] = (uint32_t)cases[i].input;
            replay_stop_pc = stop;
            Sched_Init();
            interpreter_reset_state();
            uint32_t *entry = dynarec_ensure_block(pc, NULL);
            unsigned register_branch = 0;
            for (uint32_t *word = entry; word && word < code_ptr; ++word)
                if ((*word >> 16) == (MK_I(5, EE_A2, EE_ZERO, 0) >> 16))
                    register_branch = 1;
            if (!entry || register_branch != mode) return 0;
            for (unsigned n = 0; n < 8 && cpu.pc != stop; ++n)
                run_jit_chain(global_cycles + 1024);
            if (cpu.pc != stop || cpu.regs[3] != 1 + cases[i].taken ||
                cpu.regs[28] != (uint32_t)(cases[i].input + cases[i].increment) ||
                cpu.regs[31] != (cases[i].rt >= 16 ? pc + 8 : 0))
                return 0;
        }
    }
    replay_stop_pc = 0;
    return 1;
}

static unsigned check_block_load_delay(void)
{
    enum { OLD_VALUE = 0x12743565, NEW_VALUE = 0x26463234, SECOND_VALUE = 0x28164532 };
    const uint32_t entry = 0x80052000, data = 0x80053000, end = 0x80054000;
    const uint32_t words[] = {NEW_VALUE, SECOND_VALUE};
    unsigned passed = 0;
    for (unsigned i = 0; i < 7; ++i) {
        const uint32_t pc = entry + (i << 9), target = pc + 0x140;
        uint32_t code[128] = {0};
        unsigned next = i == 2 ? 2 : (target - pc) / 4;
        if (!i || i >= 5) {
            code[0] = MK_J(2, target >> 2);
        } else if (i <= 2) {
            code[0] = MK_I(4, 5, 0, (target - pc - 4) / 4);
        } else if (i == 3) {
            code[0] = MK_R(0, 9, 0, 0, 0, 8);
        } else {
            next = 64;
        }
        code[i == 4 ? 63 : 1] = MK_I(0x23, 4, 6, 0);
        code[next] = MK_R(0, 6, 0, 7, 0, 0x21);
        code[next + 1] = MK_R(0, 6, 0, 8, 0, 0x21);
        code[next + 2] = MK_J(2, end >> 2);
        if (i == 5) {
            code[next] = MK_I(0x09, 6, 6, 1);
        } else if (i == 6) {
            code[next] = MK_I(0x23, 4, 6, 4);
            code[next + 1] = MK_R(0, 6, 0, 7, 0, 0x21);
            code[next + 2] = MK_R(0, 6, 0, 8, 0, 0x21);
            code[next + 3] = MK_J(2, end >> 2);
        }
        memcpy(psx_ram + (pc & 0x1fffffff), code, sizeof code);
        memcpy(psx_ram + (data & 0x1fffffff), words, sizeof words);
        memset(&cpu, 0, sizeof cpu);
        cpu.pc = pc;
        cpu.regs[4] = data;
        cpu.regs[5] = i == 2;
        cpu.regs[6] = OLD_VALUE;
        cpu.regs[9] = target;
        Sched_Init();
        interpreter_reset_state();
        replay_stop_pc = end;
        for (unsigned dispatch = 0; cpu.pc != end && dispatch < 12; ++dispatch)
            run_jit_chain(global_cycles + 1024);
        replay_stop_pc = 0;
        const uint32_t observer = i == 5 ? 0 : OLD_VALUE;
        const uint32_t result = i == 5 ? OLD_VALUE + 1 : i == 6 ? SECOND_VALUE : NEW_VALUE;
        if (cpu.pc == end && cpu.regs[7] == observer && cpu.regs[8] == result &&
            cpu.regs[6] == result)
            passed |= 1u << i;
    }

    const uint32_t irq_pc = entry + (7 << 9), irq_target = irq_pc + 8;
    const uint32_t interrupted[] = {MK_J(2, irq_target >> 2), MK_I(0x23, 4, 6, 0)};
    const uint32_t handler[] = {MK_R(0, 6, 0, 7, 0, 0x21), MK_J(2, end >> 2), 0};
    uint32_t previous[sizeof handler / sizeof *handler];
    memcpy(previous, psx_ram + 0x80, sizeof previous);
    memcpy(psx_ram + 0x80, handler, sizeof handler);
    memcpy(psx_ram + (irq_pc & 0x1fffffff), interrupted, sizeof interrupted);
    memset(&cpu, 0, sizeof cpu);
    cpu.pc = irq_pc;
    cpu.regs[4] = data;
    cpu.regs[6] = OLD_VALUE;
    cpu.cop0[PSX_COP0_SR] = 0x401;
    Sched_Init();
    interpreter_reset_state();
    run_jit_chain(global_cycles + 1);
    if (cpu.pc == irq_target && cpu.regs[6] == OLD_VALUE) {
        cpu.i_stat = cpu.i_mask = 1;
        sync_hardware_and_interrupts();
        if (cpu.pc == 0x80000080 && cpu.cop0[PSX_COP0_EPC] == irq_target) {
            replay_stop_pc = end;
            run_jit_chain(global_cycles + 1024);
            replay_stop_pc = 0;
            if (cpu.pc == end && cpu.regs[6] == NEW_VALUE && cpu.regs[7] == NEW_VALUE &&
                !cpu.load_delay_reg && !cpu.load_commit_reg)
                passed |= 1u << 7;
        }
    }
    memcpy(psx_ram + 0x80, previous, sizeof previous);
    return passed;
}

/* A hot, independent target should retire in the same native chain. After
 * rewriting just its first word, it must observe the old GPR again. */
static int check_load_chain_entry(void)
{
    const uint32_t pc = 0x80079000, end = pc + 0x200;
    const uint32_t old = 0x12345678, value = 0x78901234;
    const unsigned regs[] = {6, 28};
    for (unsigned i = 0; i < 8; ++i) {
        unsigned reg = regs[i & 1], kind = i / 2;
        uint32_t target = kind == 3 ? pc + 8 : pc + 0x100;
        uint32_t producer[] = {MK_R(0, 9, 0, 0, 0, 8), MK_I(0x23, 4, reg, 0)};
        if (kind == 1) producer[0] = MK_J(2, target >> 2);
        if (kind == 2 || kind == 3) producer[0] = MK_I(4, 10, 11, 63);
        uint32_t consumer[] = {MK_I(9, 0, 7, 5), MK_R(0, reg, 0, 8, 0, 0x21),
                               MK_J(2, end >> 2), 0};
        jit_invalidate_ram_range(pc & 0x1fffff, 0x200);
        memcpy(psx_ram + (pc & 0x1fffff), producer, sizeof producer);
        memcpy(psx_ram + (target & 0x1fffff), consumer, sizeof consumer);
        memcpy(psx_ram + 0x79800, &value, sizeof value);
        Sched_Init();
        interpreter_reset_state();
        memset(&cpu, 0, sizeof cpu);
        cpu.regs[4] = 0x80079800;
        cpu.regs[9] = target;
        cpu.regs[10] = kind == 3;
        if (!dynarec_ensure_block(pc, NULL) || !dynarec_ensure_block(target, NULL)) return 0;

        /* A live target may still need to return to the scheduler or debugger. */
        for (unsigned stop = 0; stop < 3; ++stop) {
            cpu.pc = pc;
            cpu.regs[reg] = old;
            cpu.load_delay_reg = 0;
            cpu.load_delay_val = 0;
            cpu.irq_pending_fast = stop == 1;
            replay_stop_pc = stop == 2 ? target : 0;
            run_jit_chain(global_cycles + (stop == 0 ? 1 : 1024));
            cpu.irq_pending_fast = 0;
            replay_stop_pc = 0;
            if (cpu.pc != target || cpu.regs[reg] != old ||
                cpu.load_delay_reg != reg || cpu.load_delay_val != value)
                return 0;
        }

        cpu.pc = pc;
        cpu.load_delay_reg = 0;
        run_jit_chain(global_cycles + 1024);
        if (cpu.pc != end || cpu.regs[7] != 5 || cpu.regs[8] != value ||
            cpu.regs[reg] != value || cpu.load_delay_reg)
            return 0;

        /* A replacement block may depend on a different register set. */
        WriteWord(target, MK_R(0, reg, 0, 7, 0, 0x21));
        cpu.pc = pc;
        cpu.regs[reg] = old;
        cpu.load_delay_val = 0;
        run_jit_chain(global_cycles + 1024);
        if (cpu.pc != target || cpu.regs[reg] != old ||
            cpu.load_delay_reg != reg || cpu.load_delay_val != value) return 0;
        if (!dynarec_ensure_block(target, NULL)) return 0;
        cpu.load_delay_reg = 0;
        cpu.pc = pc;
        cpu.regs[reg] = old;
        run_jit_chain(global_cycles + 1024);
        if (cpu.pc != target || cpu.regs[reg] != old || cpu.load_delay_reg != reg)
            return 0;
        run_jit_chain(global_cycles + 1);
        if (cpu.regs[7] != old || cpu.regs[reg] != value) return 0;
    }
    return 1;
}

/* Change a pinned guest operand in the producer. Check signed arithmetic and exception
 * retirement in a single native call across a warmed jump target. */
static int check_native_signed_load(void)
{
    const uint32_t pc = 0x80071000, target = pc + 0x100, end = pc + 0x200;
    const uint32_t data = 0x80071300, value = 0x12345678;
    for (unsigned op = 0; op < 3; ++op) {
        for (unsigned mode = 0; mode < 4; ++mode) {
            unsigned source = mode == 3 ? 6 : 28;
            int rhs = mode & 1 ? -1 : 1;
            int subtract = op == 2;
            uint32_t limit = (subtract == (rhs > 0)) ? 0x80000000u : 0x7fffffffu;
            uint32_t producer[] = {MK_R(0, 5, 0, 28, 0, 0x21), MK_R(0, 9, 0, 0, 0, 8),
                                   MK_I(0x23, 4, 6, 0)};
            uint32_t observer[] = {
                op == 1 ? MK_I(8, source, 7, rhs) : MK_R(0, source, 10, 7, 0, subtract ? 0x22 : 0x20),
                MK_R(0, 6, 0, 8, 0, 0x21), MK_J(2, end >> 2), 0,
            };
            jit_invalidate_ram_range(pc & 0x1fffff, 0x200);
            memcpy(psx_ram + (pc & 0x1fffff), producer, sizeof producer);
            memcpy(psx_ram + (target & 0x1fffff), observer, sizeof observer);
            memcpy(psx_ram + (data & 0x1fffff), &value, sizeof value);
            memset(&cpu, 0, sizeof cpu);
            Sched_Init();
            interpreter_reset_state();
            cpu.pc = pc;
            cpu.regs[4] = data;
            cpu.regs[5] = (mode == 1 || mode == 2) ? limit : 10;
            cpu.regs[6] = 20;
            cpu.regs[9] = target;
            cpu.regs[10] = rhs;
            cpu.regs[28] = mode == 0 ? limit : 10;
            if (!dynarec_ensure_block(target, NULL)) return 0;
            replay_stop_pc = end;
            run_jit_chain(global_cycles + 128);
            replay_stop_pc = 0;
            if (mode == 0) {
                if (cpu.pc != end || cpu.regs[7] != (subtract ? 9u : 11u) ||
                    cpu.regs[8] != value || cpu.load_delay_reg) return 0;
            } else if (mode == 3) {
                if (cpu.pc != target || cpu.load_delay_reg != 6 || cpu.regs[6] != 20) return 0;
                run_jit_chain(global_cycles + 1);
                if (cpu.regs[7] != (subtract ? 21u : 19u) || cpu.regs[6] != value) return 0;
            } else if (cpu.pc != 0x80000080 || cpu.cop0[PSX_COP0_EPC] != target ||
                       ((cpu.cop0[PSX_COP0_CAUSE] >> 2) & 31u) != 12 ||
                       cpu.regs[6] != value || cpu.load_delay_reg) {
                return 0;
            }
        }
    }
    return 1;
}

/* A jump's delay slot and the target can live in different compiled blocks. */
static unsigned check_jump_coprocessor_delay(void)
{
    const uint32_t end = 0x8005e000;
    const uint32_t old_value = 0x32846311, new_value = 0x36172143;
    const uint32_t reads[] = {
        MK_I(0x10, 0, 6, PSX_COP0_BADVADDR << 11),
        MK_I(0x12, 0, 6, 14 << 11),
        MK_I(0x12, 2, 6, 1 << 11),
    };
    unsigned passed = 0;
    for (unsigned i = 0; i < sizeof reads / sizeof *reads; ++i) {
        const uint32_t pc = 0x80059000 + 0x100 * i, target = pc + 0x40;
        const uint32_t source[] = {MK_J(2, target >> 2), reads[i]};
        const uint32_t observer[] = {
            MK_R(0, 6, 0, 7, 0, 0x21), MK_R(0, 6, 0, 8, 0, 0x21),
            MK_J(2, end >> 2), 0,
        };
        memcpy(psx_ram + (pc & 0x1fffffff), source, sizeof source);
        memcpy(psx_ram + (target & 0x1fffffff), observer, sizeof observer);
        memset(&cpu, 0, sizeof cpu);
        cpu.pc = pc;
        cpu.regs[6] = old_value;
        cpu.cop0[PSX_COP0_SR] = 1u << 30;
        cpu.cop0[PSX_COP0_BADVADDR] = cpu.cp2_data[14] = cpu.cp2_ctrl[1] = new_value;
        Sched_Init();
        interpreter_reset_state();
        replay_stop_pc = end;
        for (unsigned dispatch = 0; cpu.pc != end && dispatch < 12; ++dispatch)
            run_jit_chain(global_cycles + 1024);
        replay_stop_pc = 0;
        if (cpu.pc == end && cpu.regs[7] == old_value && cpu.regs[8] == new_value)
            passed |= 1u << i;
    }
    return passed;
}

/* A shortcut for a BIOS call must allow a guest load to retire in order. */
static unsigned check_bios_vector_load_delay(void)
{
    const uint32_t end = 0x8005e000, new_function = 0x19;
    const uint32_t observer[] = {
        MK_R(0, 9, 0, 7, 0, 0x21), MK_R(0, 9, 0, 8, 0, 0x21),
        MK_J(2, end >> 2), 0,
    };
    unsigned passed = 0;
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t pc = 0x80059a00 + 32 * i;
        const uint32_t vector = 0xa0 + 16 * i, old_function = i ? 0x3b : 0x3c;
        const uint32_t jump[] = {MK_J(2, vector >> 2), MK_I(0x12, 0, 9, 14 << 11)};
        uint32_t saved[sizeof observer / sizeof *observer];
        memcpy(saved, psx_ram + vector, sizeof saved);
        memcpy(psx_ram + vector, observer, sizeof observer);
        memcpy(psx_ram + (pc & 0x1fffffff), jump, sizeof jump);
        memset(&cpu, 0, sizeof cpu);
        cpu.pc = pc;
        cpu.regs[9] = old_function;
        cpu.regs[4] = 'X';
        cpu.regs[31] = end;
        cpu.cop0[PSX_COP0_SR] = 1u << 30;
        cpu.cp2_data[14] = new_function;
        Sched_Init();
        interpreter_reset_state();
        replay_stop_pc = end;
        for (unsigned dispatch = 0; cpu.pc != end && dispatch < 12; ++dispatch)
            run_jit_chain(global_cycles + 1024);
        replay_stop_pc = 0;
        if (cpu.pc == end && cpu.regs[7] == old_function &&
            cpu.regs[8] == new_function && cpu.regs[9] == new_function)
            passed |= 1u << i;
        memcpy(psx_ram + vector, saved, sizeof saved);
    }
    return passed;
}

static int check_interpreter_load_delay(void)
{
    enum { OLD_VALUE = 0x72652349, DATA_VALUE = 0x21789432,
           CTRL_VALUE = 0x98752343, RAM_VALUE = 0x23675491 };
    const uint32_t entry = 0x8004c000;
    const uint32_t code[] = {
        MK_I(0x12, 0, 6, 14 << 11),
        MK_R(0, 6, 0, 7, 0, 0x21), MK_R(0, 6, 0, 8, 0, 0x21),
        MK_I(0x12, 2, 9, 1 << 11),
        MK_R(0, 9, 0, 10, 0, 0x21), MK_R(0, 9, 0, 11, 0, 0x21),
        MK_I(0x12, 2, 6, 1 << 11), MK_I(0x23, 4, 6, 0),
        MK_R(0, 6, 0, 12, 0, 0x21), MK_R(0, 6, 0, 13, 0, 0x21),
    };
    memcpy(psx_ram + (entry & 0x1fffffff), code, sizeof code);
    memcpy(psx_ram + 0x4b000, &(uint32_t){RAM_VALUE}, sizeof(uint32_t));
    memset(&cpu, 0, sizeof cpu);
    cpu.pc = entry;
    cpu.cop0[PSX_COP0_SR] = 1u << 30;
    cpu.cp2_data[14] = DATA_VALUE;
    cpu.cp2_ctrl[1] = CTRL_VALUE;
    cpu.regs[4] = 0x8004b000;
    cpu.regs[6] = cpu.regs[9] = OLD_VALUE;
    Sched_Init();
    interpreter_reset_state();
    for (unsigned i = 0; i < sizeof code / sizeof *code; ++i)
        run_interpreter_chain(global_cycles + 1);
    return cpu.pc == entry + sizeof code &&
           cpu.regs[7] == OLD_VALUE && cpu.regs[8] == DATA_VALUE &&
           cpu.regs[10] == OLD_VALUE && cpu.regs[11] == CTRL_VALUE &&
           cpu.regs[12] == DATA_VALUE && cpu.regs[13] == RAM_VALUE;
}

static int check_guarded_read(void)
{
    const uint32_t entry = 0x80018200, end = 0x80019000;
    const uint32_t code[] = {MK_I(0x23, 6, 2, 0), 0, MK_J(2, end >> 2), 0};
    const uint32_t ram = 0x8123cafe, rom = 0x1234abcd;
    memcpy(psx_ram, &ram, 4);
    memcpy(psx_ram + PSX_RAM_SIZE - 4, &(uint32_t){0x9175babe}, 4);
    memcpy(scratchpad_buf, &ram, 4);
    memcpy(psx_bios, &rom, 4);
    memcpy(psx_ram + (entry & 0x1fffffff), code, sizeof code);
    uint32_t *native = dynarec_ensure_block(entry, NULL);
    if (!native) return 0;
    jit_sync_code();
    /* Keep the same native site while changing the guest address. */
    static const struct {
        uint32_t address, value;
    } accesses[] = {
        {0x80000000, 0x8123cafe},
        {0x1f801070, 0x123},
        {0x80000000, 0x8123cafe},
        {0xa0200000, 0x8123cafe},
        {0xa0400000, 0x8123cafe},
        {0x807ffffc, 0x9175babe},
        {0x00800000, 0},
        {0x9f800000, 0x8123cafe},
        {0xbfc00000, 0x1234abcd},
        {0x9fc00000, 0x1234abcd},
        {0x9f801070, 0x123},
        {0x02000000, 0},
    };
    const uint32_t faults = jit_load_window_faults;
    for (unsigned i = 0; i < sizeof accesses / sizeof *accesses; ++i) {
        memset(&cpu, 0, sizeof cpu);
        cpu.pc = entry;
        cpu.regs[6] = accesses[i].address;
        cpu.i_stat = 0x123;
        psx_block_exception = 1;
        jit_call_block(native, &cpu, psx_ram, psx_bios, 1024);
        psx_block_exception = 0;
        if (cpu.block_aborted || cpu.pc != end || cpu.regs[2] != accesses[i].value ||
            jit_load_window_faults - faults != (i != 0))
            return 0;
    }
    return 1;
}

static unsigned check_read_boundaries(void)
{
    static const struct {
        uint8_t opcode, base, misses, address_error;
        uint32_t address, value;
    } checks[] = {
        {0x23,  6, 0, 0, 0x801ffffc, 0x8123cafe},
        {0x23,  6, 0, 0, 0x80200000, 0x8123cafe},
        {0x23,  6, 0, 0, 0xa0400000, 0x8123cafe},
        {0x23,  6, 0, 0, 0xa0600000, 0x8123cafe},
        {0x23,  6, 0, 0, 0x9f8003fc, 0x8123cafe},
        {0x23,  6, 0, 0, 0x9f800400, 0},
        {0x23,  6, 0, 0, 0xbf800ffc, 0},
        {0x23,  6, 1, 0, 0x1f801070, 0x123},
        {0x23,  6, 0, 0, 0x1fc00000, 0x1234abcd},
        {0x23,  6, 0, 0, 0xbfc7fffc, 0x1234abcd},
        {0x23,  6, 1, 0, 0xbfc80000, 0},
        {0x23,  6, 1, 0, 0x02000000, 0},
        {0x23,  6, 1, 0, 0x08000000, 0},
        {0x23,  6, 1, 0, 0xfffe0130, 0x200},
        {0x23,  6, 0, 1, 0x801ffffd, 0},
        {0x21,  6, 0, 0, 0x9f8003fe, 0xffff8123},
        {0x25,  6, 0, 0, 0x9f8003fe, 0x8123},
        {0x20,  6, 0, 0, 0x9f8003ff, 0xffffff81},
        {0x24,  6, 0, 0, 0x9f8003ff, 0x81},
        {0x21,  6, 0, 1, 0x1fc00001, 0},
        {0x25,  6, 1, 0, 0x1f801070, 0x123},
        {0x23, 28, 0, 1, 0x801ffffd, 0},
        {0x23, 29, 0, 1, 0x801ffffd, 0},
        {0x25, 30, 0, 1, 0x9f8003ff, 0},
        {0x21, 31, 0, 1, 0xbfc00001, 0},
    };
    const uint32_t ram_word = 0x8123cafe, bios_word = 0x1234abcd;
    memcpy(psx_ram, &ram_word, 4);
    memcpy(psx_ram + PSX_RAM_SIZE - 4, &ram_word, 4);
    memcpy(scratchpad_buf + SPAD_BYTES - 4, &ram_word, 4);
    memcpy(psx_bios, &bios_word, 4);
    memcpy(psx_bios + PSX_BIOS_SIZE - 4, &bios_word, 4);
    WriteWord(0xfffe0130, 0x200);

    const uint32_t entry = 0x80018000, end = 0x80019000;
    unsigned passed = 0;
    for (unsigned i = 0; i < sizeof checks / sizeof *checks; ++i) {
        uint32_t pc = entry + i * 16;
        uint32_t code[] = {MK_I(checks[i].opcode, checks[i].base, 2, 0), 0,
                           MK_J(2, end >> 2), 0};
        memcpy(psx_ram + (pc & 0x1fffffff), code, sizeof code);
        uint32_t *native = dynarec_ensure_block(pc, NULL);
        if (!native)
            break;
        jit_sync_code();
        memset(&cpu, 0, sizeof cpu);
        cpu.pc = pc;
        cpu.regs[2] = 0x3579abcd;
        cpu.regs[checks[i].base] = checks[i].address;
        cpu.i_stat = 0x123;
        uint32_t faults = jit_load_window_faults;
        psx_block_exception = 1;
        jit_call_block(native, &cpu, psx_ram, psx_bios, 1024);
        psx_block_exception = 0;
        int correct = checks[i].address_error ?
            (cpu.block_aborted && cpu.cop0[PSX_COP0_BADVADDR] == checks[i].address &&
             cpu.cop0[PSX_COP0_EPC] == pc && ((cpu.cop0[PSX_COP0_CAUSE] >> 2) & 31) == 4 &&
             cpu.regs[2] == 0x3579abcd) :
            (!cpu.block_aborted && cpu.pc == end && cpu.regs[2] == checks[i].value);
        unsigned misses = checks[i].misses;
        uint32_t phys = checks[i].address & 0x1fffffffu;
        if (!jit_load_window_bios_mapped && !checks[i].address_error &&
            phys - 0x1fc00000u < PSX_BIOS_SIZE)
            misses = 1;
        if (correct && jit_load_window_faults - faults == misses)
            passed |= 1u << i;
    }
    return passed;
}

int main(void)
{
    init_scr();
    draw_report("EE2START");
    puts("EE2START");
#ifdef EMOTION_CHECK_RUNTIME
    extern unsigned ee_check_runtime(void);
    unsigned runtime_errors = ee_check_runtime();
    printf("EE2RUNTIME %X\n", runtime_errors);
    if (runtime_errors) goto failed;
#endif
    const struct fixture *fixture = (const void *)replay_fixture;
    const struct page *pages = (const void *)(fixture + 1);
    if (memcmp(fixture->magic, "EERPL001", 8) || fixture->pages > 512 ||
        fixture->instructions > 1000000 ||
        sizeof(*fixture) + fixture->pages * sizeof(*pages) !=
            (unsigned)(replay_fixture_end - replay_fixture))
        goto failed;
    for (unsigned i = 0; i < fixture->pages; ++i)
        if (pages[i].offset >= GUEST_RAM_BYTES || pages[i].offset % PAGE_BYTES) goto failed;
    Init_Memory();
    Init_Dynarec();
    if (!psx_ram || !psx_bios || !mem_lut || !code_buffer || !block_node_pool) goto failed;
    replay_stop_pc = fixture->end.pc;
    draw_report("EE2READY");
    puts("EE2READY");

    const struct measurement isolated = measure(fixture, 0);
    if (!reset_dynarec()) goto failed;
    const struct measurement chained = measure(fixture, 4096);
    jit_inline_scratchpad = 1;
    if (!reset_dynarec()) goto failed;
    const struct measurement scratch = measure(fixture, 4096);
    jit_inline_scratchpad = 0;
    char progress[96];
    snprintf(progress, sizeof progress, "EE2SW %X %X %X %X %X %X %X %X %X",
             isolated.mismatch, isolated.warm, chained.mismatch, chained.warm, REPEATS,
             scratch.mismatch, scratch.dispatches, scratch.cold, scratch.warm);
    draw_report(progress);
    puts(progress);
    usleep(650000);
    struct measurement tlb = {.mismatch = 256};
    unsigned tlb_store = 0;
    if (fastmem_install(psx_ram, scratchpad_buf, psx_bios) >= 0) {
        replay_stop_pc = 0;
        if (reset_dynarec()) tlb_store = check_linked_code_replacement(0x80035ffc, WRITE_MIRROR);
        replay_stop_pc = fixture->end.pc;
        fastmem_remove();
    }
    jit_force_full_publication = 1;
    if (!reset_dynarec()) goto failed;
    const struct measurement whole_cache = measure(fixture, 4096);
    jit_force_full_publication = 0;
    replay_stop_pc = 0;
    if (!reset_dynarec()) goto failed;
    unsigned zero_interpreter = check_zero_register_reads(0);
    unsigned zero_jit = check_zero_register_reads(1);
    snprintf(progress, sizeof progress, "EE2ZEROIO %02X %02X", zero_interpreter, zero_jit);
    puts(progress);
    if (zero_interpreter != 0x7f || zero_jit != 0x7f) {
        draw_report(progress);
        usleep(2000000);
        goto failed;
    }
    if (!reset_dynarec()) goto failed;
    unsigned abi = check_ee_saved_registers(0);
    unsigned syscall_abi = check_ee_saved_registers(1);
    snprintf(progress, sizeof progress, "EE2ABI %03X %03X", abi, syscall_abi);
    puts(progress);
    if (abi != 0x1ff || syscall_abi != 0x1ff) {
        draw_report(progress);
        usleep(2000000);
        goto failed;
    }
    if (!reset_dynarec()) goto failed;
    if (!check_native_buffer_reuse() || !reset_dynarec()) goto failed;
    unsigned exact_clip = check_nclip_overflow();
    snprintf(progress, sizeof progress, "EE2CLIP %X %X", exact_clip, exact_clip);
    draw_report(progress); puts(progress); usleep(1000000);
    if (exact_clip != 127 || !reset_dynarec()) goto failed;
#if BENCH_GTE_VECTORS
    if (!check_intpl_boundaries() || !reset_dynarec()) goto failed;
    puts("INTPL matched 8192 seeded cases across all four modes");
    if (!check_rtpt_boundaries() || !reset_dynarec()) goto failed;
    puts("RTPT matched 8192 seeded cases across both SF1 modes");
    if (!check_rtps_boundaries() || !reset_dynarec()) goto failed;
    puts("RTPS matched 8192 seeded cases across both SF1 modes");
    if (!check_avsz_boundaries() || !reset_dynarec()) goto failed;
    puts("AVSZ3/4 matched 8192 seeded and overflow cases");
    if (!check_mvmva_boundaries() || !reset_dynarec()) goto failed;
    puts("MVMVA matched 9216 seeded cases across all 72 SF1 modes");
    if (!check_gpf_boundaries() || !reset_dynarec()) goto failed;
    puts("GPF matched 4096 seeded and boundary cases across both SF1 modes");
    if (!check_nc_boundaries() || !reset_dynarec()) goto failed;
    puts("NCS/NCT/NCCS/NCCT/NCDS/NCDT matched 12288 seeded and boundary cases");
    unsigned gte_passes = check_gte_vectors();
    snprintf(progress, sizeof progress, "EE2GTE %X %X", gte_passes, (unsigned)TEST_COUNT);
    puts(progress);
    draw_report(progress);
    usleep(2000000);
    if (gte_passes != TEST_COUNT || !reset_dynarec()) goto failed;
#endif
    unsigned otc = check_otc_dma();
    snprintf(progress, sizeof progress, "EE2OTC %X", otc);
    draw_report(progress);
    puts(progress);
    usleep(1800000);
    if (otc != 15 || !reset_dynarec()) goto failed;
    unsigned cop2_order = check_cop2_exception_order();
    printf("EE COP2 exception ordering: %X\n", cop2_order);
    if (cop2_order != 31 || !reset_dynarec()) goto failed;
    unsigned wrap = check_wrapped_delay_slot();
    printf("EE wrapped RAM delay slot: %X\n", wrap);
    if (wrap != 15 || !reset_dynarec()) goto failed;
    unsigned mirrors = check_ram_fetch_mirrors();
    printf("EE instruction RAM mirrors: %02X\n", mirrors);
    if (mirrors != 0xff || !reset_dynarec()) goto failed;
    unsigned aliases = check_virtual_pc_aliases();
    printf("EE virtual PC aliases: %03X\n", aliases);
    if (aliases != 0x1ff || !reset_dynarec()) goto failed;
    unsigned interp_retire = check_load_overflow_retirement(0);
    unsigned jit_retire = check_load_overflow_retirement(1);
    snprintf(progress, sizeof progress, "EE2LDOV %06X %06X", interp_retire, jit_retire);
    puts(progress);
    draw_report(progress);
    usleep(1800000);
    if (interp_retire != 0xffffff || jit_retire != 0xffffff || !reset_dynarec()) goto failed;
    if (!check_signed_boundaries() || !reset_dynarec()) goto failed;
    puts("EE signed arithmetic boundaries passed");
    unsigned overflow_checks = check_overflow_liveness();
    printf("EE precise arithmetic overflow: %02X\n", overflow_checks);
    if (overflow_checks != 0x3f || !reset_dynarec()) goto failed;
    unsigned alignment_checks = check_software_alignment();
    printf("EE software address checks: %07X\n", alignment_checks);
    if (alignment_checks != 0x0fffffffu) goto failed;
    unsigned coprocessor_checks = check_coprocessor_load_delay();
    printf("EE coprocessor load delay checks: %03X\n", coprocessor_checks);
    if (coprocessor_checks != 0x7ffu) goto failed;
    const int interpreter_delay = check_interpreter_load_delay();
    printf("EE interpreter load delay: %u\n", (unsigned)interpreter_delay);
    if (!interpreter_delay) goto failed;
    unsigned gte_irq = check_gte_irq();
    printf("EE GTE interrupt issue: %X\n", gte_irq);
    if (gte_irq != 15) goto failed;
    if (!reset_dynarec() || !check_jump_fetch_exceptions() || !check_zero_fetch() || !check_loop_event_boundary()) goto failed;
    unsigned vector_checks = check_irq_vector_entry();
    printf("EE IRQ vectors beginning with NOP: %X\n", vector_checks);
    if (vector_checks != 3 || !reset_dynarec()) goto failed;
    if (!check_load_chain_entry()) goto failed;
    puts("EE warm load-target checks passed");
    if (!check_native_signed_load()) goto failed;
    puts("EE warm signed retirement passed");
    unsigned jump_cop = check_jump_coprocessor_delay();
    printf("EE jump coprocessor delay checks: %X\n", jump_cop);
    if (jump_cop != 7) goto failed;
    unsigned bios_delay = check_bios_vector_load_delay();
    printf("EE BIOS vector load delay checks: %X\n", bios_delay);
    if (bios_delay != 3) goto failed;
    unsigned block_delay = check_block_load_delay();
    printf("EE block load delay: %02X\n", block_delay);
    if (block_delay != 0xffu) goto failed;
    if (!check_branch_condition_register()) goto failed;
    puts("EE arithmetic delay-slot branch decisions passed");
    jit_inline_scratchpad = 1;
    unsigned stack_checks = reset_dynarec() ? check_stack_regions() : 0;
    unsigned entry_checks = stack_checks == 15 ? check_entry_registers() : 0;
    unsigned replacement_checks = check_replacements(tlb_store);
    if (jit_store_window_open(1) == 0) {
        replay_stop_pc = fixture->end.pc;
        struct measurement window = {.mismatch = 256};
        if (reset_dynarec()) window = measure(fixture, 4096);
        tlb = window;
        replay_stop_pc = 0;
        unsigned window_stack = reset_dynarec() ? check_stack_regions() : 0;
        unsigned window_replacements = check_replacements(tlb_store);
        unsigned boundaries = check_store_boundaries(0x2b);
        unsigned gte_boundaries = check_store_boundaries(0x3a);
        printf("GTE store boundaries %03X\n", gte_boundaries);
        boundaries &= gte_boundaries;
        snprintf(progress, sizeof progress, "EE2WIN %X %X %X %X %X %lX %lX %X",
                 window.mismatch, window.cold, window.warm, window_stack, window_replacements,
                 (unsigned long)store_window_refills, (unsigned long)jit_store_window_faults, boundaries);
        draw_report(progress);
        puts(progress);
        usleep(1200000);
        unsigned read_checks = jit_load_window_active && reset_dynarec() && check_guarded_read()
                             ? check_read_boundaries() : 0;
        snprintf(progress, sizeof progress, "EE2RD %X %X %lX", jit_load_window_active, read_checks,
                 (unsigned long)jit_load_window_faults);
        draw_report(progress);
        puts(progress);
        usleep(1200000);
        jit_store_window_close();
    }
    char result[190];
    snprintf(result, sizeof result, "EE2RESULT %X %lX %X %X %X %X %X %X %X %X %X %X %X %X %X %X %X %X %X %X %X",
             REPEATS, (unsigned long)fixture->end.pc,
             isolated.mismatch, isolated.dispatches, isolated.cold, isolated.warm,
             chained.mismatch, chained.dispatches, chained.cold, chained.warm,
             tlb.mismatch, tlb.dispatches, tlb.cold, tlb.warm, stack_checks,
             whole_cache.mismatch, whole_cache.dispatches, whole_cache.cold, whole_cache.warm, entry_checks,
             replacement_checks);
    draw_report(result);
    puts(result);
    SleepThread();
    return 0;
failed:
    draw_report("EE2FAIL");
    puts("EE2FAIL");
    SleepThread();
    return 1;
}
