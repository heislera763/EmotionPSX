#include <assert.h>
#include <stdint.h>
#include "config.h"
#include "psx_sio.h"
#include "psx_dma.h"
#include "scheduler.h"
#include "emotion.h"

R3000CPU cpu;
PSXConfig psx_config;
volatile int psx_block_exception;
static uint32_t dma_words[PSX_RAM_SIZE / 4];
#define dma_buffer ((uint8_t *)dma_words)
uint8_t *psx_ram = dma_buffer;
static uint32_t invalidated_address, invalidated_bytes;
#define UNEXPECTED() assert(!"Unexpected device access")

static unsigned cd_count, cd_step, cd_write, cd_beat;
static uint32_t cd_start;
uint32_t CDROM_Read(uint32_t a)
{
    assert(!cd_write && cd_count < 4 && a == cd_start + cd_count * cd_beat * cd_step);
    return 0x10u + cd_count++;
}
void CDROM_Write(uint32_t a, uint32_t v)
{
    assert(cd_write && cd_count < 4 && a == cd_start + cd_count * cd_beat * cd_step);
    assert(v == 0x10u + cd_beat * cd_count++);
}
static int cd_fifo_mode;
static unsigned cd_fifo_calls;
static uint32_t cd_fifo_bytes;
static uint32_t cd_fifo_word_seq;
uint32_t CDROM_ReadDataFIFO(uint8_t *d, uint32_t n)
{
    ++cd_fifo_calls;
    cd_fifo_bytes += n;
    if (cd_fifo_mode == 0) {
        assert(d == dma_buffer + 64 && n == 16);
        return 12;
    }
    for (uint32_t off = 0; off + 4u <= n; off += 4u) {
        uint32_t v = 0xA5000000u | cd_fifo_word_seq++;
        d[off + 0] = (uint8_t)(v & 0xFFu);
        d[off + 1] = (uint8_t)((v >> 8) & 0xFFu);
        d[off + 2] = (uint8_t)((v >> 16) & 0xFFu);
        d[off + 3] = (uint8_t)((v >> 24) & 0xFFu);
    }
    return n;
}
void jit_invalidate_ram_range(unsigned start, unsigned bytes)
{
    invalidated_address = start;
    invalidated_bytes = bytes;
}
void GPU_WriteGP0(uint32_t a) { UNEXPECTED(); }
void GPU_WriteGP1(uint32_t a) { UNEXPECTED(); }
uint32_t GPU_Read(void) { UNEXPECTED(); return 0; }
uint32_t GPU_ReadStatus(void) { UNEXPECTED(); return 0; }
int GPU_DMA2(uint32_t a, uint32_t b, uint32_t c) { return 0; }
void MDEC_WriteControl(uint32_t v) { UNEXPECTED(); }
void MDEC_WriteCommand(uint32_t v) { UNEXPECTED(); }
uint32_t MDEC_ReadStatus(void) { UNEXPECTED(); return 0; }
uint32_t MDEC_ReadData(void) { UNEXPECTED(); return 0; }
void MDEC_DMA0(uint32_t a, uint32_t b, uint32_t c) { UNEXPECTED(); }
void MDEC_DMA1(uint32_t a, uint32_t b, uint32_t c) { }
int Joystick_HasMultitap(int port) { return 0; }
int Joystick_IsConnected(int port, int slot) { return port == 0 && slot == 0; }
void Joystick_GetPSXDigitalResponse(int port, int slot, uint8_t response[3])
{
    assert(Joystick_IsConnected(port, slot));
    response[0] = 0x41;
    response[1] = 0xf7;
    response[2] = 0xff;
}
void Joystick_GetPSXPadState(int port, int slot, struct psx_pad_state *out)
{
    assert(Joystick_IsConnected(port, slot));
    out->buttons = 0xfff7;
    out->rx = out->ry = out->lx = out->ly = 0x80;
}
void Joystick_SetRumble(int port, int slot, uint8_t s, uint8_t l)
{
    (void)port; (void)slot; (void)s; (void)l;
}
void Joystick_SilenceRumble(void) {}
void MCD_Reset(int slot) { UNEXPECTED(); }
uint8_t MCD_Tick(int slot, uint8_t tx) { UNEXPECTED(); return 0xff; }
int MCD_IsIdle(int slot) { UNEXPECTED(); return 1; }
/* Track strobes as well as values: some SPU reads advance device state. */
static unsigned spu_count;
static uint16_t spu_regs[2];
uint16_t SPU_ReadReg(uint32_t reg)
{
    assert(reg < 2);
    ++spu_count;
    return spu_regs[reg];
}
void SPU_WriteReg(uint32_t reg, uint16_t value)
{
    assert(reg < 2);
    ++spu_count;
    spu_regs[reg] = value;
}
void SPU_DMA4(uint32_t a, uint32_t b, uint32_t c)
{
    assert(a == 0 && b == 1 && c == 0x01000201);
}
void Timer_RefreshDividerCache(void) { UNEXPECTED(); }
static unsigned timer_read_budget;
uint32_t Timers_Read(uint32_t addr)
{
    assert(addr == 0x1f801110 || addr == 0x1f801120 || addr == 0x1f801124);
    assert(cpu.cycles_left == timer_read_budget);
    return 0xcdef9876;
}
uint32_t Timer1_ReadCounter(void) { return Timers_Read(0x1f801110); }
uint32_t Timer2_ReadHalf(uint32_t addr) { return Timers_Read(addr); }
void Timers_Write(uint32_t a, uint32_t v) { UNEXPECTED(); }

static void check_spu_bus(void)
{
    const unsigned base = 0x1f801c00, control = 0x1f801014, normal = 0x200931e1;
    ResetMemoryControl();
    assert(ReadHardware(control) == normal);
    WriteHardware(base, 0x87651234, 4);
    assert(spu_count == 2 && spu_regs[0] == 0x1234 && spu_regs[1] == 0x8765);
    spu_count = 0;
    assert(ReadHardwareSized(base, 1) == 0x34 && spu_count == 1);
    assert(ReadHardwareSized(base + 1, 1) == 0x12 && spu_count == 2);
    assert(ReadHardwareSized(base + 2, 2) == 0x8765 && spu_count == 3);
    assert(ReadHardware(base) == 0x87651234 && spu_count == 5);
    WriteHardware(base + 1, 0x76543210, 1);
    assert(spu_count == 5 && spu_regs[0] == 0x1234);
    WriteHardware(base, 0x76543210, 1);
    assert(spu_count == 6 && spu_regs[0] == 0x3210);
    WriteHardware(base, 0x5678, 4);
    assert(spu_count == 8 && spu_regs[0] == 0x5678 && spu_regs[1] == 0);
    WriteHardware(control, normal & ~(1u << 13), 4);
    WriteHardware(base, 0x76543210, 4);
    assert(spu_count == 10 && spu_regs[0] == 0x7654 && spu_regs[1] == 0);
    assert(ReadHardware(base) == 0x76547654 && spu_count == 12);
    WriteHardware(control, normal & ~(1u << 12), 4);
    WriteHardware(base, 0x12345678, 4);
    assert(spu_count == 16 && spu_regs[0] == 0xff56 && spu_regs[1] == 0xff12);
    assert(ReadHardware(base) == 0x12125656 && spu_count == 20);
    WriteHardware(control, normal & ~(3u << 12), 4);
    WriteHardware(base, 0x87654321, 4);
    assert(spu_count == 24 && spu_regs[0] == 0xff87 && spu_regs[1] == 0xff12);
    assert(ReadHardware(base) == 0x87878787 && spu_count == 28);
    ResetMemoryControl();
    assert(ReadHardware(control) == normal);
}

static void check_cd_bus(void)
{
    static const unsigned expected[2][3] = {
        {0x10, 0x1110, 0x13121110}, {0x10, 0xff10, 0xff11ff10},
    };
    for (cd_beat = 1; cd_beat <= 2; ++cd_beat) {
        for (cd_step = 0; cd_step <= 1; ++cd_step) {
            WriteHardware(0x1f801018, 0x20843 | ((cd_beat - 1) << 12) | (cd_step << 13), 4);
            for (unsigned i = 0; i < 3; ++i) {
                unsigned width = 1u << i;
                unsigned strobes = (width + cd_beat - 1) / cd_beat;
                cd_start = width == 4 ? 0x1f801800 : 0x1f801802;
                cd_write = cd_count = 0;
                assert(ReadHardwareSized(cd_start, width) == expected[cd_beat - 1][i]);
                assert(cd_count == strobes);
                cd_write = 1;
                cd_count = 0;
                WriteHardware(cd_start, 0x13121110u, width);
                assert(cd_count == strobes);
            }
        }
    }
    WriteHardware(0x1f801018, 0x20843, 4);
}

static void check_joy_configuration(void)
{
    const uint32_t mode = 0x1f801048, ctrl = mode + 2, baud = mode + 6;
    WriteHardware(ctrl, 0x40, 2);
    WriteHardware(mode, 0xffff, 2);
    assert(ReadHardware(mode) == 0x013f);
    WriteHardware(ctrl, 0xdfaf, 2);
    assert(ReadHardware(ctrl) == 0x1f2f);
    WriteHardware(mode, 0x2003010d, 4);
    assert(ReadHardware(mode) == 0x2003010d);
    assert((uint8_t)ReadHardware(ctrl + 1) == 0x20);
    WriteHardware(baud, 0x1235, 2);
    assert(ReadHardware(mode + 4) == 0x12350000);
    WriteHardware(baud, 0x44, 1);
    assert(ReadHardware(baud) == 0x44);
    WriteHardware(baud + 1, 0x01, 1);
    assert(ReadHardware(baud) == 0x0100);

    WriteHardware(ctrl, 0x1003, 2);
    WriteHardware(mode - 8, 1, 1);
    Sched_Tick(global_cycles = sched_deadline[SCHED_EVENT_SIO_IRQ]);
    assert(ReadHardware(mode - 4) & 0x200);
    WriteHardware(ctrl, 0x40, 2);
    assert(ReadHardware(mode) == 0 && ReadHardware(baud) == 0);
    assert(ReadHardware(mode - 4) == 5);
    WriteHardware(0x1f801070, ~0x80u, 4);
}

/* Between compiled blocks the last EE downcount still exists. Inside a
 * block an earlier device may have reduced its budget. Neither counts as
 * elapsed DMA time. Both CHCR polling and the IRQ scheduler see one end. */
static void check_spu_dma_clock(void)
{
    const uint32_t chcr = 0x1f8010c8, dicr = 0x1f8010f4;
    DMA_Write(0x1f8010f0, 1u << 19);
    DMA_Write(0x1f8010c4, 1);
    static const struct {
        unsigned running, remaining, elapsed, expected_remaining;
    } cases[] = {
        {0, 2048, 0, 2048},       /* Between chains, ignore stale state. */
        {1, 2048, 1031, 39},      /* Shorten budget to the new deadline. */
        {1, 16, 3063, 16}         /* An earlier deadline already limits it. */
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
        for (unsigned poll = 0; poll <= 1; ++poll) {
            Sched_Init();
            global_cycles = 10000;
            psx_block_exception = cases[i].running;
            cpu.initial_cycles_left = 4096;
            cpu.cycles_left = cases[i].remaining;
            cpu.cycles_left_correction = 1024;
            partial_block_cycles = 7;
            cpu.i_mask = 0;
            WriteHardware(0x1f801070, ~8u, 4);
            DMA_Write(dicr, 0x10900000); /* ACK and enable DMA4 + master. */
            DMA_Write(chcr, 0x01000201);
            uint64_t end = global_cycles + cases[i].elapsed + 32;
            assert(sched_deadline[SCHED_EVENT_DMA] == end);
            assert(cpu.cycles_left == cases[i].expected_remaining);
            assert(guest_current_cycle() == end - 32);
            psx_block_exception = 0;
            Sched_Tick(global_cycles = end - 1);
            assert(DMA_Read(chcr) & 0x01000000);
            assert(!(cpu.i_stat & 8));
            ++global_cycles;
            if (!poll) Sched_Tick(global_cycles);
            assert(!(DMA_Read(chcr) & 0x01000000));
            assert((cpu.i_stat & 8) && (DMA_Read(dicr) & 0x10000000));
            assert(!sched_active[SCHED_EVENT_DMA]);
            WriteHardware(0x1f801070, ~8u, 4);
            Sched_Tick(++global_cycles);
            assert(!(cpu.i_stat & 8));
        }
    }
}

static void check_timer_bus_charge(void)
{
    int saved_interpreter = psx_config.interpreter;
    for (unsigned interpreter = 0; interpreter < 2; ++interpreter) {
        psx_config.interpreter = interpreter;
        timer_read_budget = 20;
        cpu.cycles_left = timer_read_budget;
        assert((uint16_t)ReadHardwareSized(0x1f801120, 2) == 0x9876);
        assert(cpu.cycles_left == 19 + interpreter);
        cpu.cycles_left = timer_read_budget;
        assert(ReadTimer2HalfHardware(0x1f801120) == 0x9876);
        assert(cpu.cycles_left == 19 + interpreter);
        cpu.cycles_left = timer_read_budget;
        assert(ReadHardware(0x1f801110) == 0xcdef9876);
        assert(cpu.cycles_left == 19 + interpreter);
        cpu.cycles_left = timer_read_budget;
        assert(ReadTimer1CounterHardware() == 0xcdef9876);
        assert(cpu.cycles_left == 19 + interpreter);
    }
    psx_config.interpreter = saved_interpreter;
}

int main(void)
{
    check_timer_bus_charge();
    const unsigned dpcr = 0x1f8010f0, dicr = dpcr + 4;
    Sched_Init();
    check_spu_bus();
    check_cd_bus();
    check_joy_configuration();
    WriteHardware(dpcr, 0x3b3bbb33, 4);
    WriteHardware(dpcr, 0xbbbb, 2);
    assert(ReadHardware(dpcr) == 0x3b3bbbbb);
    WriteHardware(dicr, 0x00840000, 4);
    WriteHardware(0x1f8010a8, 0x01000201, 4);
    assert(ReadHardware(dicr) == 0x84840000 && (cpu.i_stat & 8));
    unsigned enables = ReadHardware(dicr + 2) & 0xff;
    assert(enables == 0x84);
    WriteHardware(dicr + 2, enables | 2, 1);
    assert(ReadHardware(dicr) == 0x84860000);
    WriteHardware(0x1f801098, 0x01000200, 4);
    assert((ReadHardware(dicr + 3) & 0xff) == 0x86);
    WriteHardware(dicr + 3, 4, 1);
    assert(ReadHardware(dicr) == 0x82860000);
    WriteHardware(dicr + 3, 2, 1);
    assert(ReadHardware(dicr) == 0x00860000);

    /* SCPH-5501 dmatime: counting down past zero leaves the top of RAM
     * untouched. DMA links stay 24-bit, even while the CPU isolates cache. */
    WriteHardware(dpcr, ReadHardware(dpcr) | (1u << 27), 4);
    cpu.cop0[PSX_COP0_SR] |= 0x10000;
    dma_words[PSX_RAM_SIZE / 4 - 1] = 0x22222222;
    dma_words[1] = dma_words[0] = 0x11111111;
    WriteHardware(0x1f8010e0, 4, 4);
    WriteHardware(0x1f8010e4, 3, 4);
    WriteHardware(0x1f8010e8, 0x11000002, 4);
    assert(dma_words[1] == 0 && dma_words[0] == 0xfffffc);
    assert(dma_words[PSX_RAM_SIZE / 4 - 1] == 0x22222222);
    assert(invalidated_address == 0 && invalidated_bytes == 8);
    assert(ReadHardware(0x1f8010e0) == 4 && ReadHardware(0x1f8010e8) == 2);
    WriteHardware(0x1f8010e0, 0x200004, 4);
    WriteHardware(0x1f8010e4, 0x12340003, 4);
    WriteHardware(0x1f8010e8, 0x11000002, 4);
    assert(dma_words[1] == 0x200000 && dma_words[0] == 0x1ffffc);
    assert(dma_words[PSX_RAM_SIZE / 4 - 1] == 0xffffff);
    assert(invalidated_address == PSX_RAM_SIZE - 4 && invalidated_bytes == 4);
    /* Manual-sync BC=0 means 65536 words, irrespective of BCR's high half. */
    dma_words[0x10000] = 0x12345678;
    WriteHardware(0x1f8010e0, 0x3fffc, 4);
    WriteHardware(0x1f8010e4, 0x10000, 4);
    WriteHardware(0x1f8010e8, 0x11000002, 4);
    assert(dma_words[0xffff] == 0x3fff8 && dma_words[1] == 0);
    assert(dma_words[0] == 0xffffff && dma_words[0x10000] == 0x12345678);
    assert(invalidated_address == 0 && invalidated_bytes == 0x40000);
    cpu.cop0[PSX_COP0_SR] &= ~0x10000u;

    const unsigned dma_irq = 1u << 3;
    WriteHardware(0x1f801070, ~dma_irq, 4);
    WriteHardware(dicr, 0x00040000, 4);
    WriteHardware(0x1f8010a8, 0x01000201, 4);
    assert(ReadHardware(dicr) == 0x00040000 && !(cpu.i_stat & dma_irq));
    WriteHardware(dicr, 0x00840000, 4);
    assert(ReadHardware(dicr) == 0x00840000 && !(cpu.i_stat & dma_irq));

    WriteHardware(0x1f8010a8, 0x01000201, 4);
    assert(ReadHardware(dicr) == 0x84840000 && (cpu.i_stat & dma_irq));
    WriteHardware(0x1f801070, ~dma_irq, 4);
    WriteHardware(dicr + 2, 0x82, 1);
    assert(ReadHardware(dicr) == 0x84820000 && !(cpu.i_stat & dma_irq));
    WriteHardware(0x1f801098, 0x01000200, 4);
    assert(ReadHardware(dicr) == 0x86820000 && !(cpu.i_stat & dma_irq));
    WriteHardware(dicr + 3, 6, 1);
    assert(ReadHardware(dicr) == 0x00820000);
    WriteHardware(0x1f801098, 0x01000200, 4);
    assert(ReadHardware(dicr) == 0x82820000 && (cpu.i_stat & dma_irq));
    WriteHardware(dicr + 3, 2, 1);
    WriteHardware(0x1f801070, ~dma_irq, 4);

    WriteHardware(0x1f8010b0, 64, 4);
    WriteHardware(0x1f8010b4, 4, 4);
    WriteHardware(0x1f8010b8, 0x11000000, 4);
    assert(invalidated_address == 64 && invalidated_bytes == 12);
    const unsigned data = 0x1f801040, stat = data + 4, ctrl = data + 10, i_stat = 0x1f801070;
    const unsigned irq = 1u << 7, ack = 1u << 7, latched = 1u << 9;
    const uint8_t tx[] = {1, 0x42, 0, 0};
    const uint8_t rx[] = {0xff, 0x41, 0x5a, 0xf7};
    SIO_Write(ctrl, 0x1003, 2);
    for (unsigned i = 0; i < sizeof tx; ++i) {
        SIO_Write(data, tx[i], 1);
        const uint64_t deadline = sched_deadline[SCHED_EVENT_SIO_IRQ];
        assert(deadline > global_cycles && sched_active[SCHED_EVENT_SIO_IRQ]);
        Sched_Tick(global_cycles = deadline - 1);
        WriteHardware(i_stat, ~irq, 4);
        SIO_Write(ctrl, 0x1013, 2);
        assert(!(SIO_Read(stat) & (ack | latched)) && sched_active[SCHED_EVENT_SIO_IRQ]);
        Sched_Tick(global_cycles = deadline);
        assert((cpu.i_stat & irq) && (SIO_Read(stat) & (ack | latched)) == (ack | latched));
        assert(SIO_Read(stat) & ack); /* Sampling STAT leaves the line low. */
        WriteHardware(i_stat, ~irq, 4);
        SIO_Write(ctrl, 0x1013, 2);
        assert(!(cpu.i_stat & irq) && (SIO_Read(stat) & latched));
        Sched_Tick(global_cycles = deadline + 99);
        assert(SIO_Read(stat) & ack);
        Sched_Tick(global_cycles = deadline + 100);
        assert(!(SIO_Read(stat) & ack));
        SIO_Write(ctrl, 0x1013, 2);
        assert(!(SIO_Read(stat) & latched));
        assert(SIO_Read(data) == rx[i]);
    }
    SIO_Write(data, 0, 1);
    assert(SIO_Read(data) == 0xff);
    assert(!sched_active[SCHED_EVENT_SIO_IRQ] && !(SIO_Read(stat) & (ack | latched)));

    SIO_Write(ctrl, 0, 2);
    SIO_Write(ctrl, 3, 2); /* Select a pad with ACK interrupts disabled. */
    SIO_Write(data, 1, 1);
    Sched_Tick(global_cycles = sched_deadline[SCHED_EVENT_SIO_IRQ]);
    assert(!(cpu.i_stat & irq) && !(SIO_Read(stat) & latched) && (SIO_Read(stat) & ack));

    SIO_Write(ctrl, 0, 2);
    SIO_Write(ctrl, 0x1003, 2);
    SIO_Write(data, 1, 1);
    Sched_Tick(global_cycles = sched_deadline[SCHED_EVENT_SIO_IRQ]);
    assert(SIO_Read(data) == 0xff);
    global_cycles += 100;
    WriteHardware(i_stat, ~irq, 4);
    SIO_SetPadProfile(0, PSX_PAD_DIGITAL);
    SIO_Write(ctrl, 0x1013, 2);
    SIO_Write(data, 0x43, 1); /* DualShock configuration probe on a digital pad. */
    assert(SIO_Read(data) == 0x41);
    assert(!sched_active[SCHED_EVENT_SIO_IRQ] && !(SIO_Read(stat) & (ack | latched)));
    SIO_Write(data, 0, 1);
    assert(SIO_Read(data) == 0xff && !sched_active[SCHED_EVENT_SIO_IRQ]);

    /* Compare a pad byte issued after dispatch with the same byte issued
     * inside a chain whose original budget a previous device shortened. */
    SIO_Write(ctrl, 0, 2);
    SIO_Write(ctrl, 0x1003, 2);
    partial_block_cycles = 7;
    SIO_Write(data, 1, 1);
    const uint64_t direct_deadline = sched_deadline[SCHED_EVENT_SIO_IRQ];
    assert(direct_deadline == global_cycles + 500);

    SIO_Write(ctrl, 0, 2);
    SIO_Write(ctrl, 0x1003, 2);
    psx_block_exception = 1;
    cpu.initial_cycles_left = 4096;
    cpu.cycles_left = 2048;
    cpu.cycles_left_correction = 1024;
    SIO_Write(data, 1, 1);
    assert(sched_deadline[SCHED_EVENT_SIO_IRQ] == direct_deadline + 1031);
    cpu.cycles_left -= 499;
    assert(!(SIO_Read(stat) & ack));
    --cpu.cycles_left;
    assert(SIO_Read(stat) & ack);
    cpu.cycles_left -= 99;
    assert(SIO_Read(stat) & ack);
    --cpu.cycles_left;
    assert(!(SIO_Read(stat) & ack));
    SIO_SetPadProfile(0, PSX_PAD_DUALSHOCK);
    check_spu_dma_clock();

    /* DMA3 SyncMode 0 ignores stale upper 16 bits of BCR, SyncMode 1 uses BS*BC,
     * BS=0 means 0x10000 words, and transfers wrap at the 2 MiB RAM boundary. */
    WriteHardware(dpcr, ReadHardware(dpcr) | (1u << 15), 4);
    cd_fifo_mode = 1;
    cd_fifo_calls = 0; cd_fifo_bytes = 0; cd_fifo_word_seq = 1;
    dma_words[20] = 0xDEADBEEFu;
    WriteHardware(0x1f8010b0, 64, 4);
    WriteHardware(0x1f8010b4, 0x00FF0004u, 4); /* Stale high half must be ignored in SyncMode 0 */
    WriteHardware(0x1f8010b8, 0x11000000u, 4);
    assert(cd_fifo_calls == 1 && cd_fifo_bytes == 16);
    assert(dma_words[16] == 0xA5000001u && dma_words[19] == 0xA5000004u);
    assert(dma_words[20] == 0xDEADBEEFu);
    assert(invalidated_address == 64 && invalidated_bytes == 16);

    /* SyncMode 0 BS=0 -> 65536 words (256 KiB), ignoring stale high half */
    cd_fifo_calls = 0; cd_fifo_bytes = 0; cd_fifo_word_seq = 0;
    WriteHardware(0x1f8010b0, 0, 4);
    WriteHardware(0x1f8010b4, 0x00020000u, 4);
    WriteHardware(0x1f8010b8, 0x11000000u, 4);
    assert(cd_fifo_calls == 1 && cd_fifo_bytes == 0x40000u);
    assert(invalidated_address == 0 && invalidated_bytes == 0x40000u);

    /* SyncMode 1 uses BS * BC */
    cd_fifo_calls = 0; cd_fifo_bytes = 0; cd_fifo_word_seq = 10;
    WriteHardware(0x1f8010b0, 128, 4);
    WriteHardware(0x1f8010b4, 0x00030004u, 4);
    WriteHardware(0x1f8010b8, 0x01000200u, 4);
    assert(cd_fifo_calls == 1 && cd_fifo_bytes == 48);
    assert(dma_words[32] == 0xA500000Au && dma_words[43] == 0xA5000015u);

    /* 2 MiB wrap split (8 bytes at end of RAM + 8 bytes at 0) */
    cd_fifo_calls = 0; cd_fifo_bytes = 0; cd_fifo_word_seq = 100;
    WriteHardware(0x1f8010b0, PSX_RAM_SIZE - 8u, 4);
    WriteHardware(0x1f8010b4, 0x00010004u, 4);
    WriteHardware(0x1f8010b8, 0x11000000u, 4);
    assert(cd_fifo_calls == 2 && cd_fifo_bytes == 16);
    assert(dma_words[PSX_RAM_SIZE / 4 - 2] == 0xA5000064u);
    assert(dma_words[PSX_RAM_SIZE / 4 - 1] == 0xA5000065u);
    assert(dma_words[0] == 0xA5000066u && dma_words[1] == 0xA5000067u);
    assert(invalidated_address == 0 && invalidated_bytes == 8);

    /* Backward step wraps across 0 to top of RAM */
    cd_fifo_calls = 0; cd_fifo_bytes = 0; cd_fifo_word_seq = 200;
    WriteHardware(0x1f8010b0, 4u, 4);
    WriteHardware(0x1f8010b4, 3u, 4);
    WriteHardware(0x1f8010b8, 0x11000002u, 4);
    assert(cd_fifo_calls == 3 && cd_fifo_bytes == 12);
    assert(dma_words[1] == 0xA50000C8u);
    assert(dma_words[0] == 0xA50000C9u);
    assert(dma_words[PSX_RAM_SIZE / 4 - 1] == 0xA50000CAu);
    return 0;
}
