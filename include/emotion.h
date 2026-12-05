#ifndef EMOTION_H
#define EMOTION_H

#include <inttypes.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include "scheduler.h"

/* Optional per-module debug logging */
#ifdef ENABLE_DEBUG_LOG
#define DLOG(fmt, ...) printf("[" LOG_TAG "] " fmt, ##__VA_ARGS__)
#define DLOG_RAW(fmt, ...) printf(fmt, ##__VA_ARGS__)
#else
#define DLOG(...) do {} while (0)
#define DLOG_RAW(...) do {} while (0)
#endif

/* R3000A CPU state.
 * Hot JIT dispatch fields live in cache line 0 (offsets 0x00..0x3F).
 * JIT emitters and assembly stubs address fields through CPU_* offsets. */
typedef struct {
    /* Cache line 0 (0x00..0x3F) */
    uint32_t cycles_left;
    uint32_t block_aborted;
    uint32_t irq_pending;
    uint32_t irq_pending_fast;
    uint32_t i_stat;
    uint32_t i_mask;
    uint32_t pc;
    uint32_t current_pc;
    uint32_t hi;
    uint32_t lo;
    uint32_t branch_cond;
    uint32_t initial_cycles_left;
    int32_t  cycles_left_correction;
    uint32_t load_delay_reg;
    uint32_t load_delay_val;
    uint32_t load_commit_reg;
    /* Cache line 1+ */
    uint32_t load_commit_val;
    uint32_t _pad_cl0;
    uint32_t regs[32];
    uint32_t cop0[32];
    uint32_t cp2_data[32];
    uint32_t cp2_ctrl[32];
} R3000CPU;

#define CPU_CYCLES_LEFT         0x00
#define CPU_BLOCK_ABORTED       0x04
#define CPU_IRQ_PENDING         0x08
#define CPU_IRQ_PENDING_FAST    0x0C
#define CPU_I_STAT              0x10
#define CPU_I_MASK              0x14
#define CPU_PC                  0x18
#define CPU_CURRENT_PC          0x1C
#define CPU_HI                  0x20
#define CPU_LO                  0x24
#define CPU_BRANCH_COND         0x28
#define CPU_INITIAL_CYCLES_LEFT 0x2C
#define CPU_LOAD_DELAY_REG      0x34
#define CPU_LOAD_DELAY_VAL      0x38
#define CPU_LOAD_COMMIT_REG     0x3C
#define CPU_LOAD_COMMIT_VAL     0x40
#define CPU_REG(n)              (0x48 + (n) * 4)
#define CPU_COP0(n)             (0xC8 + (n) * 4)
#define CPU_CP2_DATA(n)         (0x148 + (n) * 4)
#define CPU_CP2_CTRL(n)         (0x1C8 + (n) * 4)

#define PSX_COP0_BADVADDR 8
#define PSX_COP0_SR       12
#define PSX_COP0_CAUSE    13
#define PSX_COP0_EPC      14
#define PSX_COP0_PRID     15

extern R3000CPU cpu;

/* Guest memory map */
#define PSX_RAM_SIZE        0x200000u
#define PSX_BIOS_SIZE       0x080000u
#define PSX_SCRATCHPAD_SIZE 1024u
#define MEM_LUT_SIZE        65536u

static inline uint32_t psx_backing_address(uint32_t addr)
{
    uint32_t phys = addr & 0x1FFFFFFFu;
    return phys < 4u * PSX_RAM_SIZE ? (phys & (PSX_RAM_SIZE - 1u)) : phys;
}

static inline int psx_fetch_bus_error(uint32_t pc)
{
    return (pc >= 0x20000000u && pc < 0x80000000u) ||
           ((pc & 0x1FFFFFFFu) - 0x1F800000u < PSX_SCRATCHPAD_SIZE);
}

extern uint8_t  *psx_ram;
extern uint8_t  *psx_bios;
extern uint8_t   scratchpad_buf[];
extern uint8_t **mem_lut;

void Init_Memory(void);
void Init_MemoryLUT(void);
int  Load_BIOS(const char *filename);
uint8_t  ReadByte(uint32_t addr);
uint16_t ReadHalf(uint32_t addr);
uint32_t ReadWord(uint32_t addr);
void WriteByte(uint32_t addr, uint32_t source);
void WriteHalf(uint32_t addr, uint16_t data);
void WriteWord(uint32_t addr, uint32_t data);

/* Hardware I/O bus and interrupt controller */
void ResetMemoryControl(void);
uint32_t ReadHardwareSized(uint32_t phys, unsigned size);
uint32_t ReadTimer1CounterHardware(void);
uint16_t ReadTimer2HalfHardware(uint32_t phys);
static inline uint32_t ReadHardware(uint32_t phys) { return ReadHardwareSized(phys, 4); }
void WriteHardware(uint32_t phys, uint32_t data, int size);
void SignalInterrupt(uint32_t irq);
void Init_Interrupts(void);
static inline int CheckInterrupts(void)
{
    return (int)(cpu.i_stat & cpu.i_mask & 0x7FFu);
}

/* Execution engine and GTE */
void Init_Dynarec(void);
void Shutdown_Dynarec(void);
extern volatile int emu_exit_requested;
void Run_CPU(void);
void dynarec_print_stats(void);

void GTE_Execute(uint32_t opcode, R3000CPU *cpu);
extern int gte_widescreen;
void GTE_SetWidescreen(int enable);
uint32_t GTE_ReadData(R3000CPU *cpu, int reg);
void GTE_WriteData(R3000CPU *cpu, int reg, uint32_t val);
uint32_t GTE_ReadCtrl(R3000CPU *cpu, int reg);
void GTE_WriteCtrl(R3000CPU *cpu, int reg, uint32_t val);

extern const uint8_t gte_unr_table[0x101];
void GTE_Inline_RTPS(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_NCLIP(R3000CPU *cpu);
void GTE_Inline_OP(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_DPCS(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_INTPL(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_MVMVA(R3000CPU *cpu, uint32_t packed);
void GTE_Inline_NCDS(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_CDP(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_NCDT(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_NCCS(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_CC(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_NCS(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_NCT(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_SQR(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_DCPL(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_DPCT(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_AVSZ3(R3000CPU *cpu);
void GTE_Inline_AVSZ4(R3000CPU *cpu);
void GTE_Inline_RTPT(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_GPF(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_GPL(R3000CPU *cpu, int sf, int lm);
void GTE_Inline_NCCT(R3000CPU *cpu, int sf, int lm);

/* CPU / JIT arithmetic and unaligned-access helpers */
uint32_t Helper_LWL(uint32_t addr, uint32_t cur_rt);
uint32_t Helper_LWR(uint32_t addr, uint32_t cur_rt);
void Helper_SWL(uint32_t addr, uint32_t rt_val);
void Helper_SWR(uint32_t addr, uint32_t rt_val);
void Helper_DIV(int32_t rs, int32_t rt, uint32_t *lo_out, uint32_t *hi_out);
void Helper_DIVU(uint32_t rs, uint32_t rt, uint32_t *lo_out, uint32_t *hi_out);
void Helper_ADD(uint32_t rs_val, uint32_t rt_val, uint32_t rd, uint32_t pc);
void Helper_SUB(uint32_t rs_val, uint32_t rt_val, uint32_t rd, uint32_t pc);
void Helper_ADDI(uint32_t rs_val, uint32_t imm_sext, uint32_t rt, uint32_t pc);
void Helper_Syscall_Exception(uint32_t pc);
void Helper_Break_Exception(uint32_t pc);
void Helper_CU_Exception(uint32_t pc, uint32_t cop_num);
void Helper_Overflow_Exception(void *unused);

/* CPU core state & mid-block exception abort */
void Init_CPU(void);
void PSX_Exception(uint32_t cause_code);
extern jmp_buf psx_block_jmp;
extern volatile int psx_block_exception;
extern volatile uint32_t psx_abort_pc;

static inline uint64_t guest_current_cycle(void)
{
    if (!psx_block_exception)
        return global_cycles;
    uint32_t elapsed = cpu.initial_cycles_left - cpu.cycles_left -
                       (uint32_t)cpu.cycles_left_correction;
    return global_cycles + elapsed + partial_block_cycles;
}

/* CD-ROM controller */
void CDROM_Init(void);
void CDROM_InsertDisc(void);
void CDROM_EjectDisc(void);
void CDROM_CloseShell(void);
void CDROM_SetInterruptMask(uint8_t mask);
uint32_t CDROM_Read(uint32_t addr);
void CDROM_Write(uint32_t addr, uint32_t data);
void CDROM_ScheduleEvent(void);
uint32_t CDROM_ReadDataFIFO(uint8_t *dst, uint32_t count);
void CDROM_MixXA(int32_t *left, int32_t *right, unsigned frames,
                 int left_gain, int right_gain);

/* Timers & Graphics */
void Timer_ScheduleAll(void);
void GPU_WriteGP0(uint32_t data);
void GPU_WriteGP1(uint32_t data);
uint32_t GPU_Read(void);
uint32_t GPU_ReadStatus(void);
void GPU_VBlank(void);
int GPU_DMA2(uint32_t madr, uint32_t bcr, uint32_t chcr);

/* Top-level startup and launch configuration */
void Emotion_Init(void);
void PSX_SetArgs(const char **args, int argLen);

#define BOOT_MODE_EXE 0
#define BOOT_MODE_ISO 1
extern const char *psx_exe_filename;
extern int psx_boot_mode;

#endif /* EMOTION_H */
