#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "ee-counter-wait.h"
#include "scheduler.h"
#include "emotion.h"

enum { CODE = 0x1320, STACK = 0x2000, COUNTER = 0x2310, SP_SLOT = STACK + 16 };
static uint32_t ram[PSX_RAM_SIZE / sizeof(uint32_t)];
uint8_t *psx_ram = (uint8_t *)ram;
uint8_t jit_ram_code_words[PSX_RAM_SIZE / sizeof(uint32_t)];
R3000CPU cpu;
uint64_t global_cycles, sched_cached_earliest;
uint32_t partial_block_cycles;
static int dma_pending;
static unsigned smc_writes;

uint8_t scratchpad_buf[PSX_SCRATCHPAD_SIZE];
static uint32_t mock_gpu_status = 0x1c002000u;
uint32_t GPU_ReadStatus(void) { return mock_gpu_status; }
int DMA_IsPending(void) { return dma_pending; }

void jit_smc_handler(uint32_t physical)
{
    assert(physical == SP_SLOT);
    ++smc_writes;
}


enum { VSYNC_CODE = 0x80003400, VSYNC_FUNCTION = 0x80004800,
       VSYNC_STACK = 0x80006000, VSYNC_DATA = 0x07000 };
static uint32_t mock_timer_value;
static uint64_t mock_timer_edge;

int Timer1_WaitWindow(uint64_t now, uint32_t base, uint32_t limit, uint64_t *deadline)
{
    if (now >= mock_timer_edge || ((mock_timer_value - base) & 0xffff) >= limit)
        return 0;
    *deadline = mock_timer_edge;
    return 1;
}

static uint32_t mock_timer_step;

int Timer_PeekCounter(int t, uint64_t now, uint32_t *out_val, uint64_t *out_next_change)
{
    if (t != 1)
        return 0;
    if (mock_timer_step != 0u) {
        if (now < 100u)
            return 0;
        uint32_t d = (uint32_t)((now - 100u) / mock_timer_step);
        *out_val = mock_timer_value + d;
        *out_next_change = 100u + (uint64_t)(d + 1u) * mock_timer_step;
        return 1;
    }
    if (now >= mock_timer_edge)
        return 0;
    *out_val = mock_timer_value;
    *out_next_change = mock_timer_edge;
    return 1;
}

int Timer_PeekHorizon(int t, uint64_t now, uint64_t deadline,
                      uint32_t *out_base_val, uint32_t *out_max_ticks)
{
    if (t != 1 || deadline <= now)
        return 0;
    if (mock_timer_step != 0u) {
        if (now < 100u)
            return 0;
        uint32_t d0 = (uint32_t)((now - 100u) / mock_timer_step);
        uint32_t d1 = (uint32_t)((deadline - 1u - 100u) / mock_timer_step);
        *out_base_val = mock_timer_value + d0;
        *out_max_ticks = (d1 > d0) ? (d1 - d0) : 0u;
        return 1;
    }
    if (now >= mock_timer_edge)
        return 0;
    *out_base_val = mock_timer_value;
    *out_max_ticks = 0u;
    return 1;
}

uint64_t Timer_TickDeadline(int t, uint64_t now, uint32_t ticks)
{
    if (t != 1 || ticks == 0u)
        return UINT64_MAX;
    if (mock_timer_step != 0u) {
        uint32_t d0 = (uint32_t)((now - 100u) / mock_timer_step);
        return 100u + (uint64_t)(d0 + ticks) * mock_timer_step;
    }
    return mock_timer_edge;
}

static void setup_vsync(void)
{
    static const uint32_t caller[] = {
        0x0c001200, 0x34040001, 0x3c048000, 0x94847000, 0,
        0x00041900, 0x00641823, 0x00031900, 0x04610002, 0,
        0x246300ff, 0x00031a03, 0x0043102a, 0x1440fff2, 0,
    };
    static const uint32_t callee[] = {
        0x3c028000, 0x8c427004, 0x3c038000, 0x8c637008, 0x27bdffe0,
        0xafbf0018, 0xafb10014, 0xafb00010, 0x8c500000, 0x8c620000,
        0x3c038000, 0x8c63700c, 0, 0x00431023, 0x04810005, 0x3051ffff,
        0, 0, 0, 0, 0x34020001, 0x10820002, 0x02201021, 0,
        0x8fbf0018, 0x8fb10014, 0x8fb00010, 0x27bd0020, 0x03e00008, 0,
    };
    memset(ram, 0, sizeof ram);
    memset(&cpu, 0, sizeof cpu);
    memset(jit_ram_code_words, 0, sizeof jit_ram_code_words);
    global_cycles = 100;
    sched_cached_earliest = 1000;
    dma_pending = 0;
    memcpy(ram + (VSYNC_CODE & 0xffff) / 4, caller, sizeof caller);
    memcpy(ram + (VSYNC_FUNCTION & 0xffff) / 4, callee, sizeof callee);
    cpu.pc = VSYNC_CODE;
    cpu.regs[29] = VSYNC_STACK;
    cpu.regs[31] = VSYNC_CODE + 8;
    cpu.regs[2] = 1;
    cpu.regs[3] = 240;
    cpu.regs[4] = 256;
    ram[VSYNC_DATA / 4] = 256;
    ram[VSYNC_DATA / 4 + 1] = 0x1f801814;
    ram[VSYNC_DATA / 4 + 2] = 0xbf801110;
    ram[VSYNC_DATA / 4 + 3] = 15;
    ram[(VSYNC_STACK & 0xffff) / 4 - 4] = cpu.regs[16];
    ram[(VSYNC_STACK & 0xffff) / 4 - 3] = cpu.regs[17];
    ram[(VSYNC_STACK & 0xffff) / 4 - 2] = cpu.regs[31];
    sched_cached_earliest = 1000;
    mock_timer_value = 20;
    mock_timer_edge = 300;
}

static void check_pure_idle(void)
{
    /* Exact 3-block read-only fixed-point cycle (13 cycles/iter):
     * 8000E520: lui v0, 0x800a; lw v0, 0x64d8(v0); nop; beq v0, zero, -2; nop; jal 8000F05C; nop
     * 8000F05C: jr ra; addiu v0, zero, -1
     * 8000E53C: addu s0, v0, zero; bltz s0, -9; nop
     */
    const uint32_t b1 = 0x8000E520u, b2 = 0x8000F05Cu, b3 = 0x8000E53Cu;
    const uint32_t flag_addr = 0x000A64D8u;
    const uint32_t code1[7] = {
        0x3C02800Au, 0x8C4264D8u, 0x00000000u, 0x1040FFFEu,
        0x00000000u, 0x0C003C17u, 0x00000000u
    };
    const uint32_t code2[2] = { 0x03E00008u, 0x2402FFFFu };
    const uint32_t code3[3] = { 0x00408021u, 0x0600FFF7u, 0x00000000u };

    memset(ram, 0, sizeof ram);
    memcpy(ram + (b1 & 0x1fffffu) / 4, code1, sizeof code1);
    memcpy(ram + (b2 & 0x1fffffu) / 4, code2, sizeof code2);
    memcpy(ram + (b3 & 0x1fffffu) / 4, code3, sizeof code3);
    ram[flag_addr / 4] = 1;

    assert(ee_pure_idle_candidate(b1, code1, 7));
    assert(ee_pure_idle_candidate(b2, code2, 2));
    assert(ee_pure_idle_candidate(b3, code3, 3));

    /* Entry from b1 with fixed-point registers (v0=-1, s0=-1, ra=b3). */
    memset(&cpu, 0, sizeof cpu);
    cpu.pc = b1;
    cpu.regs[2] = 0xFFFFFFFFu;
    cpu.regs[16] = 0xFFFFFFFFu;
    cpu.regs[31] = b3;
    dma_pending = partial_block_cycles = 0;
    ee_pure_idle_batches = 0;
    ee_pure_idle_cycles = 0;
    global_cycles = 100;
    sched_cached_earliest = 2247; /* rem = 2147 => (2146/13)=165 iters => +2145 => 2245 */
    assert(ee_batch_pure_idle_cycle(2247, NULL));
    assert(global_cycles == 2245 && ee_pure_idle_batches == 1 && ee_pure_idle_cycles == 2145);
    assert(cpu.pc == b1 && cpu.regs[2] == 0xFFFFFFFFu && cpu.regs[16] == 0xFFFFFFFFu);

    /* Entry from b2 with fixed-point registers (v0=1, s0=-1, ra=b3). */
    cpu.pc = b2;
    cpu.regs[2] = 1u;
    cpu.regs[16] = 0xFFFFFFFFu;
    cpu.regs[31] = b3;
    global_cycles = 100;
    sched_cached_earliest = 200; /* rem = 100 => (99/13)=7 iters => +91 => 191 */
    assert(ee_batch_pure_idle_cycle(200, NULL));
    assert(global_cycles == 191);

    /* Entry from b3 with fixed-point registers (v0=-1, s0=-1, ra=b3). */
    cpu.pc = b3;
    cpu.regs[2] = 0xFFFFFFFFu;
    cpu.regs[16] = 0xFFFFFFFFu;
    cpu.regs[31] = b3;
    global_cycles = 100;
    sched_cached_earliest = 114; /* rem = 14 => (13/13)=1 iter => +13 => 113 */
    assert(ee_batch_pure_idle_cycle(114, NULL));
    assert(global_cycles == 113);

    /* Boundary: rem == 13 => (12/13)=0 => no batch (leave final iteration to JIT). */
    global_cycles = 100;
    sched_cached_earliest = 113;
    assert(!ee_batch_pure_idle_cycle(113, NULL) && global_cycles == 100);

    /* Non-fixed-point: ra not yet set to b3 => rejected! */
    cpu.pc = b1;
    cpu.regs[2] = 0xFFFFFFFFu;
    cpu.regs[16] = 0xFFFFFFFFu;
    cpu.regs[31] = 0x80001000u;
    global_cycles = 100;
    sched_cached_earliest = 500;
    assert(!ee_batch_pure_idle_cycle(500, NULL) && global_cycles == 100);

    /* Unknown hardware I/O read (0x1F801C00 SPU) => rejected! */
    ram[(b1 & 0x1fffffu) / 4] = 0x3C021F80u;
    ram[(b1 & 0x1fffffu) / 4 + 1] = 0x8C421C00u;
    cpu.regs[31] = b3;
    assert(!ee_batch_pure_idle_cycle(500, NULL) && global_cycles == 100);
    ram[(b1 & 0x1fffffu) / 4] = 0x3C02800Au;
    ram[(b1 & 0x1fffffu) / 4 + 1] = 0x8C420000u;

    /* Store instruction: allowed in candidate, rejected at runtime when mutating or code-page! */
    const uint32_t store_block[2] = { 0xAC420000u, 0x03E00008u };
    assert(ee_pure_idle_candidate(b2, store_block, 2));
    ram[(b1 & 0x1fffffu) / 4 + 2] = 0xAC420000u;
    assert(!ee_batch_pure_idle_cycle(500, NULL) && global_cycles == 100);
    const uint32_t bad_op[2] = { 0x0000000Cu, 0x03E00008u };
    assert(!ee_pure_idle_candidate(b2, bad_op, 2));
    ram[(b1 & 0x1fffffu) / 4 + 2] = 0x00000000u;

    /* Load delay slot semantics: observed value is OLD v0 before lw commits. */
    const uint32_t ld_pc = 0x80004000u;
    const uint32_t ld_code[4] = {
        0x8C820000u, /* lw v0, 0(a0)  (loads 0x1234) */
        0x00401821u, /* move v1, v0   (observes OLD v0!) */
        0x1000FFFDu, /* b ld_pc */
        0x00000000u  /* nop */
    };
    memcpy(ram + (ld_pc & 0x1fffffu) / 4, ld_code, sizeof ld_code);
    ram[0x5000 / 4] = 0x1234u;
    memset(&cpu, 0, sizeof cpu);
    cpu.pc = ld_pc;
    cpu.regs[4] = 0x80005000u;
    cpu.regs[2] = 0x1234u;
    cpu.regs[3] = 0x9999u; /* NOT fixed point: after 1 iter v1 becomes 0x1234 != 0x9999 */
    global_cycles = 100;
    sched_cached_earliest = 500;
    assert(!ee_batch_pure_idle_cycle(500, NULL) && global_cycles == 100);
    cpu.regs[3] = 0x1234u; /* NOW fixed point: 5 cycles/iter */
    assert(ee_batch_pure_idle_cycle(500, NULL) && global_cycles == 495);

    /* Guards: DMA pending, IRQ pending, load delay pending => rejected. */
    global_cycles = 100;
    dma_pending = 1;
    assert(!ee_batch_pure_idle_cycle(500, NULL) && global_cycles == 100);
    dma_pending = 0;
    cpu.irq_pending_fast = 1;
    assert(!ee_batch_pure_idle_cycle(500, NULL) && global_cycles == 100);
    cpu.irq_pending_fast = 0;
    cpu.load_delay_reg = 2;
    assert(!ee_batch_pure_idle_cycle(500, NULL) && global_cycles == 100);
    cpu.load_delay_reg = 0;

    /* Generalized hardware-poll + idempotent stack-store test (exact VSync(1) loop without GAME_VSYNC_WAIT):
     * 14 caller + 25 callee insns, 9 loads (+9), 2 dynamic MMIO reads (+2) = 50 cycles/iter! */
    setup_vsync();
    mock_timer_value = 100;
    mock_timer_edge = 2273; /* 2173 cycles from global_cycles=100 => (2172/50)=43 iters => +2150 => 2250 */
    sched_cached_earliest = 500000;
    ee_pure_idle_batches = 0;
    ee_pure_idle_cycles = 0;
    uint64_t cap = 500000;
    assert(ee_pure_idle_candidate(VSYNC_CODE, ram + (VSYNC_CODE & 0x1fffffu) / 4, 15));
    assert(ee_batch_pure_idle_cycle(500000, &cap));
    assert(global_cycles == 2250 && cap == 2323 && ee_pure_idle_batches == 1 && ee_pure_idle_cycles == 2150);

    /* Boundary iteration: rem = 23 <= 50 => returns 0 but STILL caps chain_cap to 2273! */
    cap = 500000;
    assert(!ee_batch_pure_idle_cycle(500000, &cap) && global_cycles == 2250 && cap == 2323);

    /* Mutating stack slot breaks idempotence => rejected! */
    ram[((VSYNC_STACK - 16) & 0x1fffffu) / 4] ^= 1u;
    cap = 500000;
    assert(!ee_batch_pure_idle_cycle(500000, &cap) && cap == 500000);
    ram[((VSYNC_STACK - 16) & 0x1fffffu) / 4] ^= 1u;

    /* Watched JIT code word on stack slot => rejected (SMC guard)! */
    jit_ram_code_words[((VSYNC_STACK - 16) & 0x1fffffu) >> 2] = 1;
    assert(!ee_batch_pure_idle_cycle(500000, &cap));
    jit_ram_code_words[((VSYNC_STACK - 16) & 0x1fffffu) >> 2] = 0;

    /* Multi-tick compacted slice horizon test: VSync(1) waiting 155 scanlines
     * (T1 starts at 100, exits when T1 - 15 >= 240 i.e. T1 == 255 => 155 ticks
     * of 2147 cycles = edge at 100 + 155*2147 = 332885). Must jump in ONE call! */
    setup_vsync();
    mock_timer_value = 100;
    mock_timer_step = 2147;
    sched_cached_earliest = 500000;
    ee_pure_idle_batches = 0;
    ee_pure_idle_cycles = 0;
    cap = 500000;
    assert(ee_batch_pure_idle_cycle(500000, &cap));
    /* rem = 332885 - 100 = 332785 => (332784 / 50) = 6655 iters => +332750 => 332850 */
    assert(global_cycles == 332850 && cap == 332935 && ee_pure_idle_batches == 1);
    mock_timer_step = 0;
}

int main(void)
{
    check_pure_idle();
    puts("check-counter-wait: ok");
    return 0;
}
