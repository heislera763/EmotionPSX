/*
 * jit-r5900.h - Clean-room Emotion Engine (R5900) instruction encoder and JIT ABI
 *
 * Targets the PlayStation 2 EE R5900 core directly.
 */
#ifndef EMOTION_JIT_R5900_H
#define EMOTION_JIT_R5900_H

#include <stdint.h>

/* ================================================================
 *  R5900 GPR numbers
 * ================================================================ */
enum {
    EE_ZERO = 0,
    EE_AT   = 1,
    EE_V0   = 2,  EE_V1 = 3,
    EE_A0   = 4,  EE_A1 = 5,  EE_A2 = 6,  EE_A3 = 7,
    EE_T0   = 8,  EE_T1 = 9,  EE_T2 = 10, EE_T3 = 11,
    EE_T4   = 12, EE_T5 = 13, EE_T6 = 14, EE_T7 = 15,
    EE_S0   = 16, EE_S1 = 17, EE_S2 = 18, EE_S3 = 19,
    EE_S4   = 20, EE_S5 = 21, EE_S6 = 22, EE_S7 = 23,
    EE_T8   = 24, EE_T9 = 25,
    EE_K0   = 26, EE_K1 = 27,
    EE_GP   = 28, EE_SP = 29, EE_FP = 30, EE_RA = 31
};

/* ================================================================
 *  EmotionPSX Global JIT Register ABI
 *
 *  Engine state (4 regs):
 *    $s0 = &cpu (0x70000000 EE scratchpad on PS2)
 *    $s1 = psx_ram
 *    $s2 = cycles_left (signed int32)
 *    $s3 = 0x1FFFFFFF (physical address mask)
 *
 *  14 globally pinned PS1 GPRs (zero-prologue across linked blocks):
 *    Callee-saved (6): $s4=$sp, $s5=$ra, $s6=$gp, $s7=$s0, $fp=$s1, $gp=$s2
 *    Trampoline-saved (8): $t0=$v0, $t1=$v1, $t2=$a0, $t3=$a1,
 *                          $t4=$a2, $t5=$a3, $t6=$t0, $t7=$t1
 *    NOTE: All 14 survive clean-room GTE ASM leaves (gte-*.S) untouched!
 *
 *  Scratch / call-arg registers (9):
 *    $at, $v0, $v1, $a0, $a1, $a2, $a3, $t8, $t9
 *
 *  Within hot loops and multi-instruction regions, any of the 14 pinned
 *  EE registers whose guest register is unused in the region may be
 *  temporarily borrowed (spilled once at entry, restored at exits/cold paths)
 *  to hold hot unpinned guest GPRs ($t2-$t9, $s3-$s7) or hoisted host
 *  RAM/store-window base pointers!
 * ================================================================ */
enum {
    JIT_REG_CPU  = EE_S0,
    JIT_REG_RAM  = EE_S1,
    JIT_REG_CYC  = EE_S2,
    JIT_REG_MASK = EE_S3,

    JIT_PINNED_COUNT = 14,

    /* Entry frame: low 96 bytes hold call args & lite-trampoline spill slots;
     * upper 80 bytes preserve full 64-bit EE $s0-$s7, $fp, $gp (16-byte aligned). */
    JIT_SAVED_BASE  = 96,
    JIT_FRAME_BYTES = 176
};

typedef struct {
    uint8_t psx;
    uint8_t ee;
} JitPinPair;

extern const uint8_t jit_pinned_ee[32];      /* psx_reg -> EE reg (0 = unpinned) */
extern const JitPinPair jit_pinned_list[JIT_PINNED_COUNT];

/* ================================================================
 *  MIPS / R5900 Instruction Format Builders
 * ================================================================ */
#define MK_R(op, rs, rt, rd, sa, fn) \
    (((uint32_t)(op) << 26) | ((uint32_t)(rs) << 21) | ((uint32_t)(rt) << 16) | \
     ((uint32_t)(rd) << 11) | ((uint32_t)(sa) << 6) | ((uint32_t)(fn) & 0x3Fu))

#define MK_I(op, rs, rt, imm) \
    (((uint32_t)(op) << 26) | ((uint32_t)(rs) << 21) | ((uint32_t)(rt) << 16) | \
     ((uint32_t)(imm) & 0xFFFFu))

#define MK_J(op, target26) \
    (((uint32_t)(op) << 26) | ((uint32_t)(target26) & 0x03FFFFFFu))

/* Clean inline R5900 encoders */
static inline uint32_t ee_nop(void) { return 0; }
static inline uint32_t ee_lw(int rt, int16_t off, int base)  { return MK_I(0x23, base, rt, off); }
static inline uint32_t ee_sw(int rt, int16_t off, int base)  { return MK_I(0x2B, base, rt, off); }
static inline uint32_t ee_lh(int rt, int16_t off, int base)  { return MK_I(0x21, base, rt, off); }
static inline uint32_t ee_lhu(int rt, int16_t off, int base) { return MK_I(0x25, base, rt, off); }
static inline uint32_t ee_lb(int rt, int16_t off, int base)  { return MK_I(0x20, base, rt, off); }
static inline uint32_t ee_lbu(int rt, int16_t off, int base) { return MK_I(0x24, base, rt, off); }
static inline uint32_t ee_sh(int rt, int16_t off, int base)  { return MK_I(0x29, base, rt, off); }
static inline uint32_t ee_sb(int rt, int16_t off, int base)  { return MK_I(0x28, base, rt, off); }
static inline uint32_t ee_lwl(int rt, int16_t off, int base) { return MK_I(0x22, base, rt, off); }
static inline uint32_t ee_lwr(int rt, int16_t off, int base) { return MK_I(0x26, base, rt, off); }
static inline uint32_t ee_swl(int rt, int16_t off, int base) { return MK_I(0x2A, base, rt, off); }
static inline uint32_t ee_swr(int rt, int16_t off, int base) { return MK_I(0x2E, base, rt, off); }
static inline uint32_t ee_ld(int rt, int16_t off, int base)  { return MK_I(0x37, base, rt, off); }
static inline uint32_t ee_sd(int rt, int16_t off, int base)  { return MK_I(0x3F, base, rt, off); }

static inline uint32_t ee_addiu(int rt, int rs, int16_t imm)  { return MK_I(0x09, rs, rt, imm); }
static inline uint32_t ee_daddiu(int rt, int rs, int16_t imm) { return MK_I(0x19, rs, rt, imm); }
static inline uint32_t ee_slti(int rt, int rs, int16_t imm)   { return MK_I(0x0A, rs, rt, imm); }
static inline uint32_t ee_sltiu(int rt, int rs, int16_t imm)  { return MK_I(0x0B, rs, rt, imm); }
static inline uint32_t ee_andi(int rt, int rs, uint16_t imm)  { return MK_I(0x0C, rs, rt, imm); }
static inline uint32_t ee_ori(int rt, int rs, uint16_t imm)   { return MK_I(0x0D, rs, rt, imm); }
static inline uint32_t ee_xori(int rt, int rs, uint16_t imm)  { return MK_I(0x0E, rs, rt, imm); }
static inline uint32_t ee_lui(int rt, uint16_t imm)           { return MK_I(0x0F, 0, rt, imm); }

static inline uint32_t ee_sll(int rd, int rt, int sa)  { return MK_R(0, 0, rt, rd, sa, 0x00); }
static inline uint32_t ee_srl(int rd, int rt, int sa)  { return MK_R(0, 0, rt, rd, sa, 0x02); }
static inline uint32_t ee_sra(int rd, int rt, int sa)  { return MK_R(0, 0, rt, rd, sa, 0x03); }
static inline uint32_t ee_sllv(int rd, int rt, int rs) { return MK_R(0, rs, rt, rd, 0, 0x04); }
static inline uint32_t ee_srlv(int rd, int rt, int rs) { return MK_R(0, rs, rt, rd, 0, 0x06); }
static inline uint32_t ee_srav(int rd, int rt, int rs) { return MK_R(0, rs, rt, rd, 0, 0x07); }

static inline uint32_t ee_addu(int rd, int rs, int rt)  { return MK_R(0, rs, rt, rd, 0, 0x21); }
static inline uint32_t ee_subu(int rd, int rs, int rt)  { return MK_R(0, rs, rt, rd, 0, 0x23); }
static inline uint32_t ee_daddu(int rd, int rs, int rt) { return MK_R(0, rs, rt, rd, 0, 0x2D); }
static inline uint32_t ee_dsubu(int rd, int rs, int rt) { return MK_R(0, rs, rt, rd, 0, 0x2F); }
static inline uint32_t ee_and(int rd, int rs, int rt)   { return MK_R(0, rs, rt, rd, 0, 0x24); }
static inline uint32_t ee_or(int rd, int rs, int rt)    { return MK_R(0, rs, rt, rd, 0, 0x25); }
static inline uint32_t ee_xor(int rd, int rs, int rt)   { return MK_R(0, rs, rt, rd, 0, 0x26); }
static inline uint32_t ee_nor(int rd, int rs, int rt)   { return MK_R(0, rs, rt, rd, 0, 0x27); }
static inline uint32_t ee_slt(int rd, int rs, int rt)   { return MK_R(0, rs, rt, rd, 0, 0x2A); }
static inline uint32_t ee_sltu(int rd, int rs, int rt)  { return MK_R(0, rs, rt, rd, 0, 0x2B); }
static inline uint32_t ee_move(int rd, int rs)          { return ee_addu(rd, rs, EE_ZERO); }

static inline uint32_t ee_movz(int rd, int rs, int rt)  { return MK_R(0, rs, rt, rd, 0, 0x0A); }
static inline uint32_t ee_movn(int rd, int rs, int rt)  { return MK_R(0, rs, rt, rd, 0, 0x0B); }
static inline uint32_t ee_plzcw(int rd, int rs)         { return 0x70000004u | ((uint32_t)rs << 21) | ((uint32_t)rd << 11); }

static inline uint32_t ee_mult(int rs, int rt)  { return MK_R(0, rs, rt, 0, 0, 0x18); }
static inline uint32_t ee_multu(int rs, int rt) { return MK_R(0, rs, rt, 0, 0, 0x19); }
static inline uint32_t ee_div(int rs, int rt)   { return MK_R(0, rs, rt, 0, 0, 0x1A); }
static inline uint32_t ee_divu(int rs, int rt)  { return MK_R(0, rs, rt, 0, 0, 0x1B); }
static inline uint32_t ee_mfhi(int rd)          { return MK_R(0, 0, 0, rd, 0, 0x10); }
static inline uint32_t ee_mthi(int rs)          { return MK_R(0, rs, 0, 0, 0, 0x11); }
static inline uint32_t ee_mflo(int rd)          { return MK_R(0, 0, 0, rd, 0, 0x12); }
static inline uint32_t ee_mtlo(int rs)          { return MK_R(0, rs, 0, 0, 0, 0x13); }

static inline uint32_t ee_beq(int rs, int rt, int16_t off)  { return MK_I(0x04, rs, rt, off); }
static inline uint32_t ee_bne(int rs, int rt, int16_t off)  { return MK_I(0x05, rs, rt, off); }
static inline uint32_t ee_blez(int rs, int16_t off)         { return MK_I(0x06, rs, 0, off); }
static inline uint32_t ee_bgtz(int rs, int16_t off)         { return MK_I(0x07, rs, 0, off); }
static inline uint32_t ee_bltz(int rs, int16_t off)         { return MK_I(0x01, rs, 0, off); }
static inline uint32_t ee_bgez(int rs, int16_t off)         { return MK_I(0x01, rs, 1, off); }

static inline uint32_t ee_j(uintptr_t addr)   { return MK_J(0x02, ((uint32_t)addr) >> 2); }
static inline uint32_t ee_jal(uintptr_t addr) { return MK_J(0x03, ((uint32_t)addr) >> 2); }
static inline uint32_t ee_jr(int rs)          { return MK_R(0, rs, 0, 0, 0, 0x08); }
static inline uint32_t ee_jalr(int rs)        { return MK_R(0, rs, 0, EE_RA, 0, 0x09); }

static inline void ee_patch_branch(uint32_t *br, const uint32_t *target)
{
    int32_t off = (int32_t)(target - br - 1);
    *br = (*br & 0xFFFF0000u) | ((uint32_t)off & 0xFFFFu);
}

static inline uint32_t *ee_emit_saved_regs(uint32_t *out, int is_load)
{
    unsigned op = is_load ? 0x37u : 0x3Fu; /* ld / sd */
    for (unsigned i = 0; i < 8; ++i)
        *out++ = MK_I(op, EE_SP, EE_S0 + i, JIT_SAVED_BASE + 8 * i);
    *out++ = MK_I(op, EE_SP, EE_FP, JIT_SAVED_BASE + 64);
    *out++ = MK_I(op, EE_SP, EE_GP, JIT_SAVED_BASE + 72);
    return out;
}

#endif /* EMOTION_JIT_R5900_H */
